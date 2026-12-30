package net.siraj.fastcontrol.session

import android.content.ClipData
import android.content.ClipboardManager
import android.content.Context
import android.graphics.Bitmap
import android.graphics.BitmapFactory
import android.net.Uri
import android.net.wifi.WifiManager
import android.os.Build
import android.os.Handler
import android.os.HandlerThread
import android.os.Looper
import android.util.Log
import android.view.KeyEvent
import android.view.MotionEvent
import android.view.PixelCopy
import android.view.Surface
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.cancel
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.update
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch
import net.siraj.fastcontrol.HttpClients
import net.siraj.fastcontrol.NetworkEvent
import net.siraj.fastcontrol.RelayDiscovery
import net.siraj.fastcontrol.RelayTLS
import net.siraj.fastcontrol.Server
import net.siraj.fastcontrol.Store
import net.siraj.fastcontrol.UiState
import net.siraj.fastcontrol.bridge.MdConstants
import net.siraj.fastcontrol.bridge.NativeAgentSession
import net.siraj.fastcontrol.bridge.NativeSessionListener
import net.siraj.fastcontrol.bridge.NativeTelemetry
import net.siraj.fastcontrol.bridge.NativeWindowInfo
import net.siraj.fastcontrol.bridge.ScreenNative
import net.siraj.fastcontrol.input.LoupeIndicator
import net.siraj.fastcontrol.input.MacKeyMap
import net.siraj.fastcontrol.input.TouchInputCallbacks
import net.siraj.fastcontrol.input.TrackpadTouchEngine
import net.siraj.fastcontrol.input.ViewportTransform
import net.siraj.fastcontrol.input.isSoftwareKeyEvent
import net.siraj.fastcontrol.video.LowLatencyDecoder
import net.siraj.fastcontrol.voice.DictationToggleAction
import net.siraj.fastcontrol.voice.MacDictationController
import net.siraj.fastcontrol.voice.VoiceCallManager
import net.siraj.fastcontrol.voice.nextDictationActionOnToggle
import okhttp3.HttpUrl.Companion.toHttpUrlOrNull
import okhttp3.MediaType.Companion.toMediaType
import okhttp3.Request
import okhttp3.RequestBody.Companion.asRequestBody
import okhttp3.RequestBody.Companion.toRequestBody
import org.json.JSONArray
import org.json.JSONObject
import java.io.ByteArrayOutputStream
import java.io.File
import java.nio.ByteBuffer
import java.util.concurrent.ConcurrentHashMap
import java.util.concurrent.CountDownLatch
import java.util.concurrent.ExecutorService
import java.util.concurrent.Executors
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicLong
import kotlin.math.roundToInt

/**
 * Strictly on-demand Live Mac Screen + unified Voice Call / Mac Dictation / Clipboard controller.
 *
 * Lifecycle guarantees:
 * - Zero MediaCodec, HandlerThread, ADPF session, CoroutineScope, or UDP sockets exist until openScreen().
 * - Closing Live Screen or stopping the Activity tears down Surface, MediaCodec, ADPF, native transport,
 *   and host ScreenCaptureKit (via DELETE /api/screen/session) deterministically.
 * - Dormant actions (Share Sheet clipboard, Control Panel Voice Call, Mac Dictation, Host Settings)
 *   operate over authenticated FastControl HTTP endpoints without ever waking ScreenCaptureKit.
 */
class ScreenSessionController(
    context: Context,
    private val identityStore: ScreenIdentityStore,
    private val onEmitWebScreenState: (JSONObject) -> Unit,
    private val onEmitWebVoiceState: (JSONObject) -> Unit,
    private val onEmitWebPrefs: (JSONObject) -> Unit,
    private val onKeepScreenOnChanged: (reason: String, keepOn: Boolean) -> Unit,
    private val onDisplayRefreshRateChanged: (highRefresh: Boolean) -> Unit,
    private val onRequestRotate: () -> Unit,
    private val onRequestImagePicker: () -> Unit,
    private val onRequestMicPermission: (onGranted: () -> Unit) -> Unit,
    private val onHaptic: () -> Unit,
) : ScreenOverlayCallbacks {

    private val appContext = context.applicationContext
    private val mainHandler = Handler(Looper.getMainLooper())
    private val attemptTracker = SessionAttemptTracker()
    private val inputRelease = InputReleaseDispatcher()
    private val stateRouter = SessionStateCallbackRouter()

    private val initialPrefs = identityStore.loadClientPrefs()
    private val _state = MutableStateFlow(
        ScreenOverlayState(
            mouseMode = initialPrefs.mouseMode,
            cursorHighlight = initialPrefs.cursorHighlight,
            streamAudio = initialPrefs.streamAudio,
            dictationEngine = initialPrefs.dictationEngine,
        ),
    )
    val state: StateFlow<ScreenOverlayState> = _state.asStateFlow()

    // Dedicated draw-phase flows so 120Hz mouse movement and pinch/pan never recompose the HUD.
    private val _cursorPacked = MutableStateFlow(-1L)
    val cursorPacked: StateFlow<Long> = _cursorPacked.asStateFlow()

    private val _viewportTransform = MutableStateFlow(ViewportTransform())
    val viewportTransform: StateFlow<ViewportTransform> = _viewportTransform.asStateFlow()

    private val _cursorClickSeq = MutableStateFlow(0L)
    val cursorClickSeq: StateFlow<Long> = _cursorClickSeq.asStateFlow()

    @Volatile private var autoSyncClipboard: Boolean = initialPrefs.autoSyncClipboard
    @Volatile private var streamAudio: Boolean = initialPrefs.streamAudio
    private val audioPlayer = ScreenAudioPlayer()
    @Volatile private var preferredDictationEngine: DictationEngine = initialPrefs.dictationEngine
    @Volatile private var nativeHandle: Long = 0L
    @Volatile private var activeBaseUrl: String = ""
    @Volatile private var activeServer: Server? = null
    @Volatile private var activeHostMeta: ScreenHostMeta? = null
    @Volatile private var voiceTargetServerId: String = ""
    @Volatile private var attachedSurface: Surface? = null
    @Volatile private var decoder: LowLatencyDecoder? = null
    @Volatile private var sessionScope: CoroutineScope? = null
    @Volatile private var nativeExecutor: ExecutorService? = null
    @Volatile private var telemetryJob: Job? = null
    @Volatile private var reconnectJob: Job? = null
    @Volatile private var dialInProgress: Boolean = false
    @Volatile private var suspendedForBackground: Boolean = false
    @Volatile private var cursorPredX: Float = -1f
    @Volatile private var cursorPredY: Float = -1f
    @Volatile private var cursorDispW: Float = 0f
    @Volatile private var cursorDispH: Float = 0f
    @Volatile private var lastOpenParams: OpenParams? = null
    @Volatile private var lastClipboardFromMac: String = ""
    @Volatile private var lastWebStateEmitMs: Long = 0L
    @Volatile private var openStartedMs: Long = 0L
    @Volatile private var wifiLock: WifiManager.WifiLock? = null

    private val lifecycleLock = Any()
    private val hostCapsMemory = ConcurrentHashMap<String, HostCapabilities>()
    private val hostCapsPrefs by lazy {
        appContext.getSharedPreferences(HOST_CAPS_PREFS_FILE, Context.MODE_PRIVATE)
    }
    private val voiceCallStartSeq = AtomicLong(0L)

    private data class OpenParams(
        val serverId: String,
        val preferredBaseUrl: String?,
        val origin: ScreenOrigin,
        val qualityPreset: Int,
        val targetFps: Int,
        val codec: String,
    )

    private val clearPosterRunnable = Runnable {
        _state.update { if (!it.visible && it.posterBitmap != null) it.copy(posterBitmap = null) else it }
    }

    private val clearShareNoticeRunnable = Runnable {
        _state.update { it.copy(shareNotice = null) }
    }

    private val touchEngine = TrackpadTouchEngine(
        density = appContext.resources.displayMetrics.density,
        callbacks = object : TouchInputCallbacks {
            override fun onMouseEvent(
                action: Int,
                button: Int,
                clickCount: Int,
                modifiers: Int,
                x: Int,
                y: Int,
            ) {
                inputRelease.recordMouseEvent(action, button)
                if (action == MdConstants.MOUSE_DOWN || action == MdConstants.MOUSE_DOWN_AT_CURSOR) {
                    _cursorClickSeq.value = _cursorClickSeq.value + 1L
                }
                val h = nativeHandle
                if (h == 0L) return
                val isMove = action == MdConstants.MOUSE_MOVE_ABS || action == MdConstants.MOUSE_MOVE_REL
                if (isMove) {
                    // Instant 0 ms local cursor highlight prediction matching macOS md_input_macos.mm
                    // exactly; md_transport.c suppresses stale pre-move host echoes via ack_mouse_seq.
                    if (action == MdConstants.MOUSE_MOVE_ABS) {
                        val cx = x.coerceIn(0, 65535)
                        val cy = y.coerceIn(0, 65535)
                        cursorPredX = cx / 65535f
                        cursorPredY = cy / 65535f
                        _cursorPacked.value = (cx.toLong() shl 16) or cy.toLong()
                    } else if (cursorPredX >= 0f && cursorPredY >= 0f) {
                        val curState = _state.value
                        val dw = if (cursorDispW > 1f) cursorDispW else (curState.videoWidth.coerceAtLeast(1024) / 1.35f)
                        val dh = if (cursorDispH > 1f) cursorDispH else (curState.videoHeight.coerceAtLeast(640) / 1.35f)
                        val nx = (cursorPredX + (x / 16f) / (dw - 1f)).coerceIn(0f, 1f)
                        val ny = (cursorPredY + (y / 16f) / (dh - 1f)).coerceIn(0f, 1f)
                        cursorPredX = nx
                        cursorPredY = ny
                        val cx = (nx * 65535f + 0.5f).toInt().coerceIn(0, 65535)
                        val cy = (ny * 65535f + 0.5f).toInt().coerceIn(0, 65535)
                        _cursorPacked.value = (cx.toLong() shl 16) or cy.toLong()
                    }
                    ScreenNative.nativeClientSendMouseFast(h, action, button, clickCount, modifiers, x, y)
                } else {
                    submitNative {
                        val cur = nativeHandle
                        if (cur != 0L) {
                            ScreenNative.nativeClientSendMouse(cur, action, button, clickCount, modifiers, x, y)
                        }
                    }
                }
            }

            override fun onScrollEvent(dxPx: Int, dyPx: Int, modifiers: Int, phase: Int) {
                submitNative {
                    val cur = nativeHandle
                    if (cur != 0L) {
                        ScreenNative.nativeClientSendScroll(cur, dxPx, dyPx, modifiers, phase)
                    }
                }
            }

            override fun onMacro(macroKind: Int) {
                submitNative {
                    val cur = nativeHandle
                    if (cur != 0L) {
                        ScreenNative.nativeClientSendMacro(cur, macroKind)
                    }
                }
            }

            override fun onViewportTransformChanged(transform: ViewportTransform) {
                _viewportTransform.value = transform
                val zoomed = transform.isZoomed
                if (_state.value.isZoomed != zoomed) {
                    _state.update { it.copy(isZoomed = zoomed) }
                }
            }

            override fun onDirectLoupeChanged(loupe: LoupeIndicator) = Unit

            override fun onHapticFeedback() {
                onHaptic()
            }
        },
    ).apply {
        mouseMode = initialPrefs.mouseMode
    }

    private val voiceCallManager = VoiceCallManager(
        context = appContext,
        onSendClause = { clause -> dispatchVoiceTask(clause) },
        onStopAction = { dispatchVoiceStop() },
    )

    private val dictationController = MacDictationController(
        context = appContext,
        onSendText = { text ->
            if (nativeHandle != 0L && _state.value.visible && _state.value.phase == ScreenPhase.LIVE) {
                onSendText(text)
            } else {
                val targetId = voiceTargetServerId.ifBlank { activeServer?.id }
                sendClipboardText(targetId, text, paste = true) { ok, msg ->
                    if (!ok) showShareNotice(msg)
                }
            }
        },
        onSendUdpAudio = { payload ->
            val h = nativeHandle
            if (h != 0L) ScreenNative.nativeClientSendVoiceAudio(h, payload) else -1
        },
        onUploadHttpDictate = { wavFile, engine -> uploadHttpDictate(wavFile, engine) },
        isUdpLive = {
            nativeHandle != 0L && _state.value.visible && _state.value.phase == ScreenPhase.LIVE
        },
        onStatusError = { msg -> showShareNotice(msg) },
    )

    private val voiceObserverScope = CoroutineScope(SupervisorJob() + Dispatchers.Main.immediate)
    private val clipboardPasteExecutor: ExecutorService = Executors.newSingleThreadExecutor { r ->
        Thread(r, "FastControl-PasteClip").apply { isDaemon = true }
    }

    init {
        voiceObserverScope.launch {
            var lastDispatchedClause = ""
            voiceCallManager.state.collect { vs ->
                val clauseChanged = vs.lastSentClause.isNotBlank() && vs.lastSentClause != lastDispatchedClause
                if (clauseChanged) {
                    lastDispatchedClause = vs.lastSentClause
                }
                if (!vs.isActive) {
                    lastDispatchedClause = ""
                }
                _state.update {
                    val nextText = when {
                        !vs.isActive -> ""
                        vs.liveTranscript.isNotBlank() -> vs.liveTranscript
                        clauseChanged -> vs.lastSentClause
                        it.voiceCallText.isNotBlank() -> it.voiceCallText
                        else -> vs.lastSentClause
                    }
                    it.copy(
                        voiceCallActive = vs.isActive,
                        voiceCallListening = vs.isListening,
                        voiceCallRunning = if (vs.isActive) it.voiceCallRunning else false,
                        voiceCallText = nextText,
                    )
                }
                onKeepScreenOnChanged("voice_call", vs.isActive)
                emitVoiceStateToWeb()
            }
        }
        voiceObserverScope.launch {
            dictationController.state.collect { ds ->
                val phase = ds.phase
                _state.update {
                    it.copy(
                        dictating = phase != DictationPhase.IDLE,
                        dictationPhase = phase,
                        dictationEngine = ds.engine,
                    )
                }
                onKeepScreenOnChanged("mac_dictation", phase == DictationPhase.RECORDING)
            }
        }
    }

    private val nativeListener = object : NativeSessionListener {
        override fun onVideoFrame(
            frameData: ByteBuffer,
            frameId: Int,
            ptsUs: Long,
            codec: Int,
            width: Int,
            height: Int,
            flags: Int,
        ) {
            val dec = decoder ?: return
            dec.submitFrame(frameData, ptsUs, codec, width, height, flags, frameId)
        }

        override fun onWindowList(
            activeWindowId: Int,
            displayWidth: Int,
            displayHeight: Int,
            items: Array<NativeWindowInfo>,
        ) {
            val mapped = items.map {
                RemoteWindowUi(
                    id = it.windowId.toLong() and 0xFFFFFFFFL,
                    appName = it.appName,
                    title = it.title,
                    focused = it.isFocused,
                )
            }
            _state.update {
                it.copy(
                    windows = mapped,
                    activeWindowId = activeWindowId.toLong() and 0xFFFFFFFFL,
                )
            }
        }

        override fun onAgentList(sampledAtUnix: Long, items: Array<NativeAgentSession>) = Unit

        override fun onClipboardText(utf8Bytes: ByteArray) {
            if (!autoSyncClipboard || utf8Bytes.isEmpty()) return
            val text = String(utf8Bytes, Charsets.UTF_8)
            if (text.isEmpty() || text == lastClipboardFromMac) return
            lastClipboardFromMac = text
            mainHandler.post {
                runCatching {
                    val cm = appContext.getSystemService(ClipboardManager::class.java)
                    cm?.setPrimaryClip(ClipData.newPlainText("fastcontrol", text))
                }
            }
        }

        override fun onClipboardImage(imageBytes: ByteArray) = Unit

        override fun onFreefallEvent(utf8Bytes: ByteArray) {
            val raw = runCatching { String(utf8Bytes, Charsets.UTF_8) }.getOrNull()?.trim() ?: return
            if (raw.isEmpty()) return
            var status = ""
            var text = ""
            if (raw.startsWith("{")) {
                val obj = runCatching { JSONObject(raw) }.getOrNull() ?: return
                status = obj.optString("status", obj.optString("state", "")).lowercase()
                text = obj.optString("text", obj.optString("detail", obj.optString("summary", ""))).trim()
            } else {
                val pipe = raw.indexOf('|')
                if (pipe > 0) {
                    status = raw.substring(0, pipe).trim().lowercase()
                    text = raw.substring(pipe + 1).trim()
                } else {
                    text = raw
                }
            }
            if (status == "unavailable" || status == "unsupported") {
                val sid = activeServer?.id ?: _state.value.serverId
                markFreefallUnavailable(sid)
                rejectUnsupportedVoiceCall(sid)
                return
            }
            val running = status in setOf("running", "started", "thinking", "acting", "step")
            _state.update {
                it.copy(
                    voiceCallRunning = running,
                    voiceCallText = text.ifBlank { it.voiceCallText },
                )
            }
            emitVoiceStateToWeb()
        }

        override fun onSessionState(state: Int, telemetry: NativeTelemetry) {
            val cur = _state.value
            if (!cur.visible) return
            // Ignore transient DISCONNECTED callbacks emitted while discarding a failed fast-path
            // UDP handle during openScreen(); the active dial loop handles bootstrap fallback.
            if (dialInProgress && state == MdConstants.STATE_DISCONNECTED) {
                return
            }
            val action = stateRouter.route(state, telemetry, cur.firstFrameRendered)
            if (action.releaseHeldInputs) {
                releaseHeldInputsOnNative()
            }
            if (action.resetDecoder) {
                decoder?.resetForResume()
            }
            val fps = ((telemetry.fpsX10 + 5) / 10).coerceAtLeast(0)
            val latencyMs = ((telemetry.rttUs + telemetry.captureEncodeUs + telemetry.decodeUs) / 1000)
                .coerceAtLeast(0)
            _state.update {
                it.copy(
                    phase = action.phase,
                    fps = if (action.phase == ScreenPhase.LIVE) fps else 0,
                    latencyMs = if (action.phase == ScreenPhase.LIVE) latencyMs else 0,
                    videoWidth = if (telemetry.videoWidth > 0) telemetry.videoWidth else it.videoWidth,
                    videoHeight = if (telemetry.videoHeight > 0) telemetry.videoHeight else it.videoHeight,
                )
            }
            if (action.requestIdr) {
                submitNative {
                    val h = nativeHandle
                    if (h != 0L) ScreenNative.nativeClientRequestIdr(h)
                }
            }
            emitScreenStateToWeb(force = true)
            if (state == MdConstants.STATE_CONNECTED) {
                reconnectJob?.cancel()
                reconnectJob = null
            } else if (state == MdConstants.STATE_DISCONNECTED && _state.value.visible) {
                scheduleAutoReconnect()
            }
        }

        override fun onDevicePaired(
            x25519Pk: ByteArray,
            ed25519Pk: ByteArray,
            deviceName: String,
            handshakeSeq: Long,
        ) {
            val sid = activeServer?.id ?: return
            runCatching { identityStore.advanceHandshakeSeq(sid, handshakeSeq) }
        }

        override fun onCursorPos(normX: Int, normY: Int, dispW: Int, dispH: Int) {
            val cx = normX.coerceIn(0, 65535)
            val cy = normY.coerceIn(0, 65535)
            if (dispW > 1) cursorDispW = dispW.toFloat()
            if (dispH > 1) cursorDispH = dispH.toFloat()
            cursorPredX = cx / 65535f
            cursorPredY = cy / 65535f
            _cursorPacked.value = (cx.toLong() shl 16) or cy.toLong()
            if (_viewportTransform.value.isZoomed) {
                mainHandler.post {
                    touchEngine.followCursorIfZoomed(cx / 65535f, cy / 65535f)
                }
            }
        }

        override fun onAudioFrame(pcmBytes: ByteArray, sampleRate: Int, channels: Int, format: Int) {
            if (!streamAudio || format != 1 || pcmBytes.isEmpty()) return
            audioPlayer.enqueue(pcmBytes, sampleRate)
        }
    }

    // ---- Public Control API (Bridge + MainActivity) ----

    fun isScreenVisible(): Boolean = _state.value.visible

    fun isScreenSessionActive(): Boolean {
        val s = _state.value
        return s.visible && s.phase in setOf(
            ScreenPhase.OPENING,
            ScreenPhase.LIVE,
            ScreenPhase.RECONNECTING,
        )
    }

    fun activeScreenServerId(): String? =
        if (isScreenSessionActive()) {
            activeServer?.id ?: lastOpenParams?.serverId ?: _state.value.serverId.ifBlank { null }
        } else {
            null
        }

    fun activeScreenServerIdForRestore(): String? =
        if (_state.value.visible) (lastOpenParams?.serverId ?: activeServer?.id) else null

    fun copyTextToPhoneClipboard(text: String) {
        if (text.isEmpty()) return
        lastClipboardFromMac = text
        runCatching {
            val cm = appContext.getSystemService(ClipboardManager::class.java)
            cm?.setPrimaryClip(ClipData.newPlainText("fastcontrol", text))
        }
    }

    fun openScreen(
        serverId: String?,
        origin: ScreenOrigin = ScreenOrigin(),
        preferredBaseUrl: String? = null,
        qualityPreset: Int? = null,
        targetFps: Int? = null,
        codec: String? = null,
        preservePoster: Boolean = false,
    ) {
        suspendedForBackground = false
        val server = resolveServer(serverId)
        if (server == null) {
            _state.update {
                it.copy(
                    visible = true,
                    origin = origin,
                    phase = ScreenPhase.FAILED,
                    errorCode = "not_paired",
                    errorMessage = "Pair A Computer First To Open Live Screen",
                )
            }
            emitScreenStateToWeb(force = true)
            return
        }

        val savedMeta = runCatching { identityStore.findHostMeta(server.id) }.getOrNull()
        val chosenPreset = (qualityPreset ?: savedMeta?.preferredPreset ?: MdConstants.QUALITY_BALANCED).coerceIn(0, 2)
        val chosenFps = (targetFps ?: savedMeta?.preferredFps ?: 60).coerceIn(15, 120)
        val chosenCodec = (codec ?: savedMeta?.preferredCodec ?: "hevc").lowercase().ifBlank { "hevc" }
        val normalizedBase = preferredBaseUrl?.trim()?.trimEnd('/')?.takeIf { base ->
            base.isNotEmpty() && server.urls.any { it.trimEnd('/') == base }
        }
        val params = OpenParams(
            serverId = server.id,
            preferredBaseUrl = normalizedBase,
            origin = origin,
            qualityPreset = chosenPreset,
            targetFps = chosenFps,
            codec = chosenCodec,
        )
        lastOpenParams = params

        val retainedPoster = if (preservePoster) {
            _state.value.posterBitmap?.takeIf { !it.isRecycled }
        } else {
            null
        }
        // Cleanly release any prior active session before creating the fresh on-demand pipeline.
        teardownActiveTransport(
            capturePoster = false,
            notifyHostStop = false,
            keepVisible = preservePoster && _state.value.visible,
        )
        mainHandler.removeCallbacks(clearPosterRunnable)
        if (normalizedBase != null) {
            activeBaseUrl = normalizedBase
        }

        val attemptId = attemptTracker.begin()
        openStartedMs = android.os.SystemClock.elapsedRealtime()
        Log.i(TAG, "openScreen start server=${server.id} preset=$chosenPreset fps=$chosenFps codec=$chosenCodec")
        val scope = CoroutineScope(SupervisorJob() + Dispatchers.IO)
        val exec = Executors.newSingleThreadExecutor { r ->
            Thread(r, "FastControl-ScreenNative").apply { isDaemon = true }
        }
        val dec = LowLatencyDecoder(
            onDecodeLatencyUs = { decodeUs ->
                val h = nativeHandle
                if (h != 0L) ScreenNative.nativeClientUpdateDecodeUs(h, decodeUs)
            },
            onVideoDimensionsChanged = { w, h ->
                touchEngine.updateVideoSize(w, h)
                _state.update { it.copy(videoWidth = w, videoHeight = h) }
            },
            onRequestKeyframe = {
                submitNative {
                    val h = nativeHandle
                    if (h != 0L) ScreenNative.nativeClientRequestIdr(h)
                }
            },
            onFirstFrameRendered = {
                if (!attemptTracker.isCurrent(attemptId)) return@LowLatencyDecoder
                if (!_state.value.firstFrameRendered) {
                    val firstMs = (android.os.SystemClock.elapsedRealtime() - openStartedMs).coerceAtLeast(0L)
                    Log.i(TAG, "First frame rendered in ${firstMs}ms")
                }
                _state.update { cur ->
                    if (!cur.visible) cur
                    else cur.copy(
                        firstFrameRendered = true,
                        phase = ScreenPhase.LIVE,
                        posterBitmap = null,
                        errorCode = "",
                        errorMessage = "",
                    )
                }
                emitScreenStateToWeb(force = true)
            },
            context = appContext,
        )

        synchronized(lifecycleLock) {
            activeServer = server
            voiceTargetServerId = server.id
            sessionScope = scope
            nativeExecutor = exec
            decoder = dec
        }

        val currentSurface = attachedSurface
        if (currentSurface != null && currentSurface.isValid) {
            dec.attachSurface(currentSurface)
        }

        val initialCaps = resolveInitialCapabilities(server.id)
        val effectiveDictation = HostCapabilities.resolveDictationEngine(
            preferred = preferredDictationEngine,
            hostPlatform = initialCaps.platform,
            hostSpeechAvailable = initialCaps.speechAvailable,
        )
        cursorPredX = -1f
        cursorPredY = -1f
        cursorDispW = 0f
        cursorDispH = 0f
        _cursorPacked.value = -1L
        _viewportTransform.value = ViewportTransform()
        _state.update {
            it.copy(
                visible = true,
                serverId = server.id,
                hostName = server.name,
                hostPlatform = initialCaps.platform,
                freefallAvailable = initialCaps.freefallAvailable,
                hostSpeechAvailable = initialCaps.speechAvailable,
                origin = origin,
                phase = if (preservePoster) ScreenPhase.RECONNECTING else ScreenPhase.OPENING,
                firstFrameRendered = false,
                posterBitmap = retainedPoster,
                fps = 0,
                latencyMs = 0,
                pathKind = "",
                rttMs = 0,
                encodeMs = 0,
                decodeMs = 0,
                bitrateKbps = 0,
                packetLossPct = 0f,
                errorCode = "",
                errorMessage = "",
                isZoomed = false,
                qualityPreset = chosenPreset,
                targetFps = chosenFps,
                codec = chosenCodec,
                dictationEngine = if (it.dictating) it.dictationEngine else effectiveDictation,
            )
        }
        touchEngine.resetZoom()
        acquireLowLatencyWifiLock()
        onKeepScreenOnChanged("screen", true)
        onDisplayRefreshRateChanged(true)
        emitScreenStateToWeb(force = true)

        scope.launch {
            bootstrapAndConnect(attemptId, server, params)
        }
    }

    fun closeScreen(capturePoster: Boolean = true) {
        suspendedForBackground = false
        if (!_state.value.visible && nativeHandle == 0L && decoder == null) {
            return
        }
        teardownActiveTransport(capturePoster = capturePoster, notifyHostStop = true, keepVisible = false)
    }

    fun onHostStopped() {
        voiceCallManager.onHostPaused()
        dictationController.onHostPaused()
        val stayInScreen = _state.value.visible && lastOpenParams != null
        if (stayInScreen) {
            // Keep the Live Screen overlay mounted so returning from Recents or another app
            // stays right on the Mac screen and immediately reconnects, while cleanly stopping
            // Mac capture and Android MediaCodec for 0% background CPU/battery use.
            suspendedForBackground = true
            teardownActiveTransport(capturePoster = true, notifyHostStop = true, keepVisible = true)
        } else if (_state.value.visible || nativeHandle != 0L || decoder != null) {
            suspendedForBackground = false
            teardownActiveTransport(capturePoster = false, notifyHostStop = true, keepVisible = false)
        }
    }

    fun onHostResumed() {
        voiceCallManager.onHostResumed()
        if (suspendedForBackground && _state.value.visible) {
            val params = lastOpenParams
            suspendedForBackground = false
            if (params != null) {
                Log.i(TAG, "Resuming Live Screen after background for server=${params.serverId}")
                openScreen(
                    serverId = params.serverId,
                    origin = params.origin,
                    preferredBaseUrl = params.preferredBaseUrl,
                    qualityPreset = params.qualityPreset,
                    targetFps = params.targetFps,
                    codec = params.codec,
                    preservePoster = true,
                )
            }
        }
    }

    fun onFastNetworkChange(event: NetworkEvent) {
        if (!_state.value.visible || !event.online) return
        val h = nativeHandle
        val server = activeServer ?: return
        val meta = activeHostMeta ?: return
        if (h == 0L) return

        val endpoints = buildEndpointsForServer(server, emptyList(), meta.udpPort)
        if (endpoints.isEmpty()) return
        submitNative {
            val cur = nativeHandle
            if (cur == 0L) return@submitNative
            ScreenNative.nativeClientSetPaths(
                cur,
                endpoints.map { it.host }.toTypedArray(),
                endpoints.map { it.port }.toIntArray(),
                endpoints.map { it.pathKind }.toIntArray(),
            )
            decoder?.resetForResume()
            ScreenNative.nativeClientResume(cur, true)
            ScreenNative.nativeClientRequestIdr(cur)
        }
    }

    fun onHardwareKeyEvent(event: KeyEvent): Boolean {
        if (!_state.value.visible || nativeHandle == 0L) return false
        if (isSoftwareKeyEvent(event.deviceId, event.flags)) {
            return false
        }
        if (event.keyCode == KeyEvent.KEYCODE_BACK ||
            event.keyCode == KeyEvent.KEYCODE_VOLUME_UP ||
            event.keyCode == KeyEvent.KEYCODE_VOLUME_DOWN
        ) {
            return false
        }
        val macKey = MacKeyMap.androidKeyCodeToMac(event.keyCode) ?: return false
        val mods = MacKeyMap.androidMetaToModifiers(event.metaState)
        val isDown = event.action == KeyEvent.ACTION_DOWN
        if (event.action != KeyEvent.ACTION_DOWN && event.action != KeyEvent.ACTION_UP) {
            return false
        }
        inputRelease.recordKeyEvent(macKey, isDown)
        submitNative {
            val cur = nativeHandle
            if (cur != 0L) {
                ScreenNative.nativeClientSendKey(cur, macKey, isDown, mods)
            }
        }
        return true
    }

    fun getScreenStateJson(): String = buildScreenStateJson().toString()

    fun getScreenPrefsJson(): String = ScreenClientPrefs(
        mouseMode = _state.value.mouseMode,
        cursorHighlight = _state.value.cursorHighlight,
        dictationEngine = preferredDictationEngine,
        autoSyncClipboard = autoSyncClipboard,
        streamAudio = streamAudio,
    ).toJson().toString()

    fun setScreenPrefsJson(json: String) {
        val obj = runCatching { JSONObject(json) }.getOrNull() ?: return
        var nextMouse = _state.value.mouseMode
        var nextCursor = _state.value.cursorHighlight
        var nextEngine = preferredDictationEngine
        var nextAutoClip = autoSyncClipboard
        var nextStreamAudio = streamAudio

        if (obj.has("mouseMode")) {
            nextMouse = ScreenIdentityStore.parseMouseMode(obj.optString("mouseMode"))
        }
        if (obj.has("cursorHighlight")) {
            nextCursor = obj.optBoolean("cursorHighlight", nextCursor)
        } else if (obj.has("cursorHighlightGlow")) {
            nextCursor = obj.optBoolean("cursorHighlightGlow", nextCursor)
        }
        if (obj.has("dictationEngine")) {
            nextEngine = ScreenIdentityStore.parseDictationEngine(obj.optString("dictationEngine"))
        } else if (obj.has("sttProvider")) {
            nextEngine = ScreenIdentityStore.parseDictationEngine(obj.optString("sttProvider"))
        }
        if (obj.has("autoSyncClipboard")) {
            nextAutoClip = obj.optBoolean("autoSyncClipboard", nextAutoClip)
        }
        if (obj.has("streamAudio")) {
            nextStreamAudio = obj.optBoolean("streamAudio", nextStreamAudio)
        }

        val prefs = ScreenClientPrefs(
            mouseMode = nextMouse,
            cursorHighlight = nextCursor,
            dictationEngine = nextEngine,
            autoSyncClipboard = nextAutoClip,
            streamAudio = nextStreamAudio,
        )
        applyClientPrefs(prefs, pushToHost = false, explicitServerId = obj.optString("server").ifBlank { null }, extraHostObj = obj)
    }

    fun startVoiceCallForServer(serverId: String?) {
        val target = resolveServer(serverId)
        if (target == null) {
            rejectUnsupportedVoiceCall("", "Pair A Computer First")
            return
        }
        voiceTargetServerId = target.id
        val startToken = voiceCallStartSeq.incrementAndGet()

        val isActiveLiveTarget = _state.value.visible && activeServer?.id == target.id
        if (isActiveLiveTarget) {
            if (!_state.value.freefallAvailable) {
                rejectUnsupportedVoiceCall(target.id)
                return
            }
            onRequestMicPermission {
                if (voiceCallStartSeq.get() != startToken) return@onRequestMicPermission
                if (!_state.value.freefallAvailable) {
                    rejectUnsupportedVoiceCall(target.id)
                    return@onRequestMicPermission
                }
                voiceCallManager.startCall()
            }
            return
        }

        // Dormant call path: reject immediately if cached capabilities or saved platform rule out Freefall.
        val cached = loadCachedCapabilities(target.id)
        if (cached != null && !cached.freefallAvailable) {
            rejectUnsupportedVoiceCall(target.id)
            return
        }
        val storedPlatform = lookupStoredServerPlatform(target.id)
        if (cached == null && storedPlatform != null && storedPlatform != "darwin") {
            rejectUnsupportedVoiceCall(target.id)
            return
        }

        // Verify live capabilities via GET /api/control-panel before entering Calling / Listening.
        Thread({
            val probe = fetchControlPanelCapabilities(target)
            if (voiceCallStartSeq.get() != startToken) return@Thread
            when {
                probe.capabilities != null -> {
                    val caps = probe.capabilities
                    saveCachedCapabilities(target.id, caps)
                    applyHostCapabilitiesToState(target.id, caps)
                    if (!caps.freefallAvailable) {
                        rejectUnsupportedVoiceCall(target.id)
                        return@Thread
                    }
                    mainHandler.post {
                        if (voiceCallStartSeq.get() != startToken) return@post
                        onRequestMicPermission {
                            if (voiceCallStartSeq.get() != startToken) return@onRequestMicPermission
                            voiceCallManager.startCall()
                        }
                    }
                }
                probe.httpCode == 501 || probe.httpCode == 503 -> {
                    markFreefallUnavailable(target.id)
                    rejectUnsupportedVoiceCall(target.id)
                }
                probe.httpCode == 404 && (storedPlatform == null || storedPlatform == "darwin") -> {
                    mainHandler.post {
                        if (voiceCallStartSeq.get() != startToken) return@post
                        onRequestMicPermission {
                            if (voiceCallStartSeq.get() != startToken) return@onRequestMicPermission
                            voiceCallManager.startCall()
                        }
                    }
                }
                else -> {
                    rejectUnsupportedVoiceCall(target.id, "Could Not Reach ${target.name}")
                }
            }
        }, "FastControl-VoicePreflight").start()
    }

    fun endVoiceCall() {
        voiceCallStartSeq.incrementAndGet()
        voiceCallManager.stopCall()
        dispatchVoiceStop()
    }

    fun startMacDictationForServer(serverId: String?) {
        val target = resolveServer(serverId)
        if (target != null) {
            voiceTargetServerId = target.id
        }
        val engine = resolveDictationEngineForTarget(target)
        onRequestMicPermission {
            dictationController.startDictation(engine)
        }
    }

    fun finishMacDictation() {
        dictationController.finishDictation()
    }

    /** Dormant-safe clipboard text push (used by Android Share Sheet, Process Text, and Paste). */
    fun sendClipboardText(
        serverId: String?,
        text: String,
        paste: Boolean = false,
        showInOverlayNotice: Boolean = false,
        onComplete: (Boolean, String) -> Unit = { _, _ -> },
    ) {
        if (text.isEmpty()) {
            onComplete(false, "Nothing To Send")
            return
        }
        val bytes = text.toByteArray(Charsets.UTF_8)
        val server = resolveServer(serverId)
        if (server == null) {
            onComplete(false, "Pair A Computer First")
            return
        }
        lastClipboardFromMac = text

        fun deliverResult(ok: Boolean, msg: String) {
            mainHandler.post {
                if (showInOverlayNotice) {
                    showShareNotice(msg)
                }
                onComplete(ok, msg)
            }
        }

        if (paste) {
            val hostPlatform = _state.value.hostPlatform
            val pasteMod = pasteModifierForPlatform(hostPlatform)
            Thread({
                val ok = syncTextAndPasteOnWorker(
                    server = server,
                    bytes = bytes,
                    pasteKeyCode = MacKeyMap.KVK_ANSI_V,
                    pasteModifiers = pasteMod,
                    useAtomicHttpFirst = bytes.size <= MAX_HTTP_CLIPBOARD_TEXT_BYTES,
                    fallbackToRemoteKeyOnly = false,
                )
                val msg = if (ok) "Pasted On ${server.name}" else "Could Not Reach ${server.name}"
                deliverResult(ok, msg)
            }, "FastControl-ShareTextPaste").start()
            return
        }

        val liveHandle = nativeHandle
        if (liveHandle != 0L && _state.value.visible && _state.value.phase == ScreenPhase.LIVE &&
            activeServer?.id == server.id
        ) {
            submitNative {
                val cur = nativeHandle
                val ok = cur != 0L && ScreenNative.nativeClientSendClipboardText(cur, bytes) == 0
                deliverResult(
                    ok,
                    if (ok) "Clipboard Synced To ${server.name}" else "Could Not Send Clipboard",
                )
            }
            return
        }
        Thread({
            val ok = postDormantBytes(
                server = server,
                path = "/api/clipboard?paste=0",
                contentType = "text/plain; charset=utf-8",
                body = bytes,
            )
            deliverResult(
                ok,
                if (ok) "Clipboard Synced To ${server.name}" else "Could Not Reach ${server.name}",
            )
        }, "FastControl-ShareText").start()
    }

    /** Sends one or more shared image URIs sequentially without racing the remote clipboard. */
    fun sendClipboardImageUris(
        serverId: String?,
        uris: List<Uri>,
        paste: Boolean = true,
        onComplete: (Boolean, String) -> Unit = { _, _ -> },
    ) {
        val clean = uris.distinct()
        if (clean.isEmpty()) {
            onComplete(false, "Could Not Read Image")
            return
        }
        if (clean.size == 1) {
            sendClipboardImageUri(serverId, clean.first(), paste = paste, onComplete = onComplete)
            return
        }
        val server = resolveServer(serverId)
        if (server == null) {
            onComplete(false, "Pair A Computer First")
            return
        }
        Thread({
            var sentCount = 0
            for ((index, uri) in clean.withIndex()) {
                val ok = sendSingleImageBlocking(server, uri, paste)
                if (ok) sentCount++
                if (paste && index + 1 < clean.size) {
                    try {
                        Thread.sleep(160L)
                    } catch (_: InterruptedException) {
                        break
                    }
                }
            }
            val ok = sentCount > 0
            val msg = when {
                sentCount == clean.size ->
                    if (paste) "Pasted $sentCount Images On ${server.name}" else "Sent $sentCount Images To ${server.name}"
                sentCount > 0 ->
                    "Sent $sentCount Of ${clean.size} Images To ${server.name}"
                else -> "Could Not Send Images"
            }
            mainHandler.post {
                showShareNotice(msg)
                onComplete(ok, msg)
            }
        }, "FastControl-ShareImages").start()
    }

    /** Dormant-safe clipboard image push (bounded downscaling + strict Bitmap recycling). */
    fun sendClipboardImageUri(
        serverId: String?,
        uri: Uri,
        paste: Boolean = true,
        onComplete: (Boolean, String) -> Unit = { _, _ -> },
    ) {
        val server = resolveServer(serverId)
        if (server == null) {
            onComplete(false, "Pair A Computer First")
            return
        }
        Thread({
            val ok = sendSingleImageBlocking(server, uri, paste)
            mainHandler.post {
                val msg = if (ok) {
                    if (paste) "Pasted On ${server.name}" else "Sent Image To ${server.name}"
                } else {
                    "Could Not Send Image"
                }
                showShareNotice(msg)
                onComplete(ok, msg)
            }
        }, "FastControl-ShareImage").start()
    }

    private fun sendSingleImageBlocking(server: Server, uri: Uri, paste: Boolean): Boolean {
        val jpegBytes = decodeBoundedJpeg(uri) ?: return false
        val liveHandle = nativeHandle
        if (liveHandle != 0L && _state.value.visible && _state.value.phase == ScreenPhase.LIVE &&
            activeServer?.id == server.id
        ) {
            val latch = CountDownLatch(1)
            var rc = -1
            submitNative {
                try {
                    val cur = nativeHandle
                    rc = if (cur == 0L) -1 else if (paste) {
                        ScreenNative.nativeClientSendClipboardImageAndPaste(cur, jpegBytes)
                    } else {
                        ScreenNative.nativeClientSendClipboardImage(cur, jpegBytes)
                    }
                } finally {
                    latch.countDown()
                }
            }
            latch.await(3, TimeUnit.SECONDS)
            if (rc == 0) return true
        }
        return postDormantBytes(
            server = server,
            path = "/api/clipboard?paste=${if (paste) 1 else 0}",
            contentType = "image/jpeg",
            body = jpegBytes,
        )
    }

    /**
     * Atomically syncs UTF-8 text to the remote host clipboard and triggers remote paste.
     *
     * Prefers HTTP POST /api/clipboard?paste=1 because the host executes clipboard write and
     * Cmd+V/Ctrl+V synchronously in one handler, avoiding priority reordering in md_reliable.c
     * where high-priority INPUT_KEY/INPUT_MACRO can overtake low-priority CLIPBOARD_TEXT.
     * Falls back to UDP CLIPBOARD_TEXT + bounded flush wait + INPUT_KEY if HTTP is unreachable.
     */
    private fun syncTextAndPasteOnWorker(
        server: Server?,
        bytes: ByteArray,
        pasteKeyCode: Int,
        pasteModifiers: Int,
        useAtomicHttpFirst: Boolean,
        fallbackToRemoteKeyOnly: Boolean,
    ): Boolean {
        if (useAtomicHttpFirst && server != null) {
            val httpOk = postDormantBytes(
                server = server,
                path = "/api/clipboard?paste=1",
                contentType = "text/plain; charset=utf-8",
                body = bytes,
                connectTimeoutMs = 1_200L,
                readTimeoutMs = 2_500L,
            )
            if (httpOk) {
                return true
            }
        }
        val liveHandle = nativeHandle
        if (liveHandle != 0L && _state.value.visible) {
            val clipLatch = CountDownLatch(1)
            var clipRc = -1
            submitNative {
                try {
                    val cur = nativeHandle
                    if (cur != 0L) {
                        clipRc = ScreenNative.nativeClientSendClipboardText(cur, bytes)
                    }
                } finally {
                    clipLatch.countDown()
                }
            }
            clipLatch.await(1500, TimeUnit.MILLISECONDS)
            if (clipRc == 0) {
                val flushWaitMs = maxOf(60L, (_state.value.rttMs.toLong() * 2L).coerceIn(60L, 180L))
                try {
                    Thread.sleep(flushWaitMs)
                } catch (_: InterruptedException) {
                    return false
                }
                onSendKey(pasteKeyCode, pasteModifiers)
                return true
            }
        }
        if (fallbackToRemoteKeyOnly) {
            onSendKey(pasteKeyCode, pasteModifiers)
        }
        return false
    }

    private fun readPhoneClipboardSafe(): PhoneClipboardContent {
        return try {
            val cm = appContext.getSystemService(Context.CLIPBOARD_SERVICE) as? ClipboardManager
                ?: return PhoneClipboardContent.EmptyOrUnreadable
            val clip = cm.primaryClip
            if (clip == null || clip.itemCount <= 0) {
                return PhoneClipboardContent.EmptyOrUnreadable
            }
            val desc = clip.description
            val hasImageMime = desc != null && (0 until desc.mimeTypeCount).any { idx ->
                desc.getMimeType(idx)?.startsWith("image/", ignoreCase = true) == true
            }
            val item = clip.getItemAt(0)
            val uri = item.uri
            val uriIsImage = uri != null && runCatching {
                appContext.contentResolver.getType(uri)?.startsWith("image/", ignoreCase = true) == true
            }.getOrDefault(false)
            val coerced = if (item.text.isNullOrEmpty() && !(uri != null && (hasImageMime || uriIsImage))) {
                runCatching { item.coerceToText(appContext) }.getOrNull()
            } else {
                null
            }
            resolvePhoneClipboardContent(
                hasImageMime = hasImageMime,
                itemText = item.text,
                itemUriString = uri?.toString(),
                uriIsImage = uriIsImage,
                coercedText = coerced,
            )
        } catch (_: Throwable) {
            PhoneClipboardContent.EmptyOrUnreadable
        }
    }

    fun release() {
        mainHandler.removeCallbacks(clearPosterRunnable)
        mainHandler.removeCallbacks(clearShareNoticeRunnable)
        voiceObserverScope.cancel()
        voiceCallManager.stopCall()
        dictationController.release()
        clipboardPasteExecutor.shutdownNow()
        teardownActiveTransport(capturePoster = false, notifyHostStop = true)
    }

    // ---- ScreenOverlayCallbacks (Consumed By Opus LiveScreenOverlay) ----

    override fun onAttachSurface(surface: Surface) {
        attachedSurface = surface
        decoder?.attachSurface(surface)
        if (nativeHandle != 0L) {
            submitNative {
                val cur = nativeHandle
                if (cur != 0L) ScreenNative.nativeClientRequestIdr(cur)
            }
        }
    }

    override fun onDetachSurface() {
        attachedSurface = null
        decoder?.detachSurface()
    }

    override fun onBack() {
        closeScreen(capturePoster = true)
    }

    override fun onRetry() {
        val params = lastOpenParams ?: return
        openScreen(
            serverId = params.serverId,
            origin = params.origin,
            preferredBaseUrl = params.preferredBaseUrl,
            qualityPreset = params.qualityPreset,
            targetFps = params.targetFps,
            codec = params.codec,
        )
    }

    override fun onToggleRotate() {
        onRequestRotate()
    }

    override fun onToggleVoiceCall() {
        if (_state.value.voiceCallActive) {
            endVoiceCall()
        } else {
            val targetId = activeServer?.id ?: _state.value.serverId
            if (_state.value.visible && !_state.value.freefallAvailable) {
                rejectUnsupportedVoiceCall(targetId)
                return
            }
            startVoiceCallForServer(targetId)
        }
    }

    override fun onToggleDictation() {
        when (nextDictationActionOnToggle(_state.value.dictationPhase)) {
            DictationToggleAction.IGNORE -> Unit
            DictationToggleAction.STOP_TO_TRANSCRIBING -> {
                finishMacDictation()
                val synced = dictationController.state.value.phase
                _state.update {
                    it.copy(
                        dictating = synced != DictationPhase.IDLE,
                        dictationPhase = synced,
                    )
                }
            }
            DictationToggleAction.START -> {
                startMacDictationForServer(activeServer?.id ?: _state.value.serverId)
            }
        }
    }

    override fun onPasteImage() {
        onRequestImagePicker()
    }

    override fun onSendKey(macKeyCode: Int, modifiers: Int) {
        submitNative {
            val cur = nativeHandle
            if (cur != 0L) {
                ScreenNative.nativeClientSendKey(cur, macKeyCode, true, modifiers)
                ScreenNative.nativeClientSendKey(cur, macKeyCode, false, modifiers)
            }
        }
    }

    override fun onSendText(text: String) {
        if (text.isEmpty()) return
        val bytes = text.toByteArray(Charsets.UTF_8)
        submitNative {
            val cur = nativeHandle
            if (cur != 0L) {
                ScreenNative.nativeClientSendText(cur, bytes)
            }
        }
    }

    override fun onTouchMotion(event: MotionEvent, viewWidth: Int, viewHeight: Int): Boolean {
        touchEngine.updateViewSize(viewWidth, viewHeight)
        return touchEngine.onTouchEvent(event)
    }

    override fun onViewportSizeChanged(viewWidth: Int, viewHeight: Int) {
        if (viewWidth <= 0 || viewHeight <= 0) return
        touchEngine.updateViewSize(viewWidth, viewHeight)
        val cx = cursorPredX
        val cy = cursorPredY
        if (_viewportTransform.value.isZoomed && cx >= 0f && cy >= 0f) {
            touchEngine.followCursorIfZoomed(cx, cy)
        }
    }

    override fun onSetMouseMode(mode: MouseMode) {
        val prefs = ScreenClientPrefs(
            mouseMode = mode,
            cursorHighlight = _state.value.cursorHighlight,
            dictationEngine = preferredDictationEngine,
            autoSyncClipboard = autoSyncClipboard,
            streamAudio = streamAudio,
        )
        applyClientPrefs(prefs, pushToHost = true)
    }

    override fun onSetCursorHighlight(enabled: Boolean) {
        val prefs = ScreenClientPrefs(
            mouseMode = _state.value.mouseMode,
            cursorHighlight = enabled,
            dictationEngine = preferredDictationEngine,
            autoSyncClipboard = autoSyncClipboard,
            streamAudio = streamAudio,
        )
        applyClientPrefs(prefs, pushToHost = true)
    }

    override fun onSetStreamAudio(enabled: Boolean) {
        val prefs = ScreenClientPrefs(
            mouseMode = _state.value.mouseMode,
            cursorHighlight = _state.value.cursorHighlight,
            dictationEngine = preferredDictationEngine,
            autoSyncClipboard = autoSyncClipboard,
            streamAudio = enabled,
        )
        applyClientPrefs(prefs, pushToHost = false)
    }

    override fun onSetQuality(preset: Int, targetFps: Int, codec: String) {
        val safePreset = preset.coerceIn(0, 2)
        val safeFps = targetFps.coerceIn(15, 120)
        val safeCodec = codec.lowercase().ifBlank { "hevc" }
        val codecId = if (safeCodec == "h264" || safeCodec == "avc") {
            MdConstants.CODEC_H264
        } else {
            MdConstants.CODEC_HEVC
        }
        val (hwW, hwH) = decoderMaxSizeForCodec(codecId)
        val (w, h, bitrate) = streamProfileFor(safePreset, safeFps, hwW, hwH)
        _state.update {
            it.copy(
                qualityPreset = safePreset,
                targetFps = safeFps,
                codec = safeCodec,
            )
        }
        activeServer?.let { srv ->
            activeHostMeta?.let { meta ->
                val updated = meta.copy(
                    preferredPreset = safePreset,
                    preferredFps = safeFps,
                    preferredCodec = safeCodec,
                )
                activeHostMeta = updated
                runCatching { identityStore.upsertHostMeta(updated) }
            }
            lastOpenParams = lastOpenParams?.copy(
                qualityPreset = safePreset,
                targetFps = safeFps,
                codec = safeCodec,
            ) ?: OpenParams(srv.id, activeBaseUrl.ifBlank { null }, _state.value.origin, safePreset, safeFps, safeCodec)
        }
        submitNative {
            val cur = nativeHandle
            if (cur != 0L) {
                ScreenNative.nativeClientSetStreamConfig(
                    cur,
                    w,
                    h,
                    safeFps,
                    bitrate,
                    codecId,
                    safePreset,
                    _state.value.activeWindowId.toInt(),
                    false,
                    true,
                    streamAudio,
                )
                ScreenNative.nativeClientRequestIdr(cur)
            }
        }
    }

    override fun onFocusWindow(windowId: Long, crop: Boolean) {
        val wid = windowId.toInt()
        _state.update { it.copy(activeWindowId = windowId) }
        submitNative {
            val cur = nativeHandle
            if (cur != 0L) {
                ScreenNative.nativeClientSendFocusWindow(cur, wid, crop, true)
                ScreenNative.nativeClientRequestIdr(cur)
            }
        }
    }

    override fun onStopFreefall() {
        dispatchVoiceStop()
        _state.update { it.copy(voiceCallRunning = false) }
        emitVoiceStateToWeb()
    }

    override fun onWakeDisplay() {
        submitNative {
            val cur = nativeHandle
            if (cur != 0L) ScreenNative.nativeClientSendWakeDisplay(cur)
        }
        showShareNotice("Display Awakened")
    }

    override fun onRequestKeyframe() {
        submitNative {
            val cur = nativeHandle
            if (cur != 0L) ScreenNative.nativeClientRequestIdr(cur)
        }
    }

    override fun onSyncClipboard() {
        val cm = appContext.getSystemService(Context.CLIPBOARD_SERVICE) as? ClipboardManager
        val text = cm?.primaryClip?.takeIf { it.itemCount > 0 }?.getItemAt(0)?.coerceToText(appContext)?.toString()
        if (text.isNullOrEmpty()) {
            showShareNotice("Phone Clipboard Is Empty")
            return
        }
        lastClipboardFromMac = text
        val bytes = text.toByteArray(Charsets.UTF_8)
        submitNative {
            val cur = nativeHandle
            if (cur != 0L) ScreenNative.nativeClientSendClipboardText(cur, bytes)
        }
        val targetLabel = if (_state.value.hostPlatform == "windows") "Computer" else "Mac"
        showShareNotice("Clipboard Synced To $targetLabel")
    }

    override fun onPasteClipboard() {
        val content = readPhoneClipboardSafe()
        val server = resolveServer(activeServer?.id ?: _state.value.serverId)
        val plan = planClipboardPaste(
            content = content,
            hostPlatform = _state.value.hostPlatform,
            hasServer = server != null,
        )
        when (plan) {
            is ClipboardPastePlan.SyncTextAndPaste -> {
                lastClipboardFromMac = plan.text
                val bytes = plan.text.toByteArray(Charsets.UTF_8)
                runCatching {
                    clipboardPasteExecutor.execute {
                        syncTextAndPasteOnWorker(
                            server = server,
                            bytes = bytes,
                            pasteKeyCode = plan.pasteKeyCode,
                            pasteModifiers = plan.pasteModifiers,
                            useAtomicHttpFirst = plan.useAtomicHttpFirst,
                            fallbackToRemoteKeyOnly = true,
                        )
                    }
                }
            }
            is ClipboardPastePlan.SyncImageAndPaste -> {
                val parsed = runCatching { Uri.parse(plan.uriString) }.getOrNull()
                if (parsed != null) {
                    sendClipboardImageUri(server?.id, parsed, paste = true)
                } else {
                    onSendKey(MacKeyMap.KVK_ANSI_V, pasteModifierForPlatform(_state.value.hostPlatform))
                }
            }
            is ClipboardPastePlan.RemotePasteKeyOnly -> {
                onSendKey(plan.pasteKeyCode, plan.pasteModifiers)
            }
        }
    }

    override fun onResetZoom() {
        touchEngine.resetZoom()
    }

    // ---- Internal Bootstrap, Connect, Teardown, And HTTP Helpers ----

    private suspend fun bootstrapAndConnect(
        attemptId: Long,
        server: Server,
        params: OpenParams,
    ) {
        try {
            ScreenNative.ensureLoaded()
            val seeds = identityStore.loadOrCreateIdentitySeeds()
            val pubKeys = ScreenNative.nativeIdentityPublicKeys(seeds)
                ?: throw IllegalStateException("Could Not Derive Client Keys")
            if (pubKeys.size < 64) {
                throw IllegalStateException("Invalid Client Key Size")
            }
            val clientX25519B64 = ScreenIdentityStore.encodeKeyB64(pubKeys.copyOfRange(0, 32))
            val clientEd25519B64 = ScreenIdentityStore.encodeKeyB64(pubKeys.copyOfRange(32, 64))
            val codecId = if (params.codec == "h264" || params.codec == "avc") {
                MdConstants.CODEC_H264
            } else {
                MdConstants.CODEC_HEVC
            }
            val (hwW, hwH) = decoderMaxSizeForCodec(codecId)
            val (targetW, targetH, maxBitrate) = streamProfileFor(params.qualityPreset, params.targetFps, hwW, hwH)
            val deviceName = Build.MODEL?.ifBlank { "Android" } ?: "Android"

            // Fast Path: dial UDP immediately at t=0ms using cached host public key and known numeric
            // endpoints (zero HTTP bootstrap round-trip). Fall back to HTTP bootstrap only on first-ever
            // connect or if the fast UDP dial fails (for example after host IP/key rotation).
            val cachedMeta = runCatching { identityStore.findHostMeta(server.id) }.getOrNull()
            if (cachedMeta != null &&
                cachedMeta.hostX25519PkB64.isNotBlank() &&
                cachedMeta.udpPort in 1..65535
            ) {
                val fastBootstrapHints = params.preferredBaseUrl
                    ?.toHttpUrlOrNull()
                    ?.host
                    ?.takeIf { it.isNotBlank() }
                    ?.let { listOf(ScreenEndpoint(it, cachedMeta.udpPort, ScreenEndpointBuilder.classifyHost(it))) }
                    .orEmpty()
                val fastEndpoints = buildEndpointsForServer(server, fastBootstrapHints, cachedMeta.udpPort)
                if (fastEndpoints.isNotEmpty()) {
                    activeHostMeta = cachedMeta
                    val fastSeq = identityStore.reserveNextHandshakeSeq(server.id, cachedMeta.lastHandshakeSeq)
                    val fastRc = dialNativeTransport(
                        attemptId = attemptId,
                        server = server,
                        seeds = seeds,
                        hostPk = cachedMeta.hostX25519PkBytes(),
                        deviceName = deviceName,
                        endpoints = fastEndpoints,
                        targetW = targetW,
                        targetH = targetH,
                        targetFps = params.targetFps,
                        maxBitrate = maxBitrate,
                        codecId = codecId,
                        qualityPreset = params.qualityPreset,
                        seqFloor = (fastSeq - 1L).coerceAtLeast(0L),
                        timeoutSec = 2L,
                    )
                    if (!attemptTracker.isCurrent(attemptId)) return
                    if (fastRc == 0) {
                        val dt = (android.os.SystemClock.elapsedRealtime() - openStartedMs).coerceAtLeast(0L)
                        Log.i(TAG, "UDP connected (fastPath=true) in ${dt}ms via ${fastEndpoints.first().host}:${fastEndpoints.first().port}")
                        if (activeBaseUrl.isBlank()) {
                            activeBaseUrl = orderedHttpUrls(server).firstOrNull().orEmpty()
                        }
                        sessionScope?.launch {
                            refreshHostCapabilitiesFromControlPanel(attemptId, server)
                        }
                        startTelemetryLoop(attemptId)
                        return
                    }
                    Log.i(TAG, "Fast-path UDP dial failed (rc=$fastRc), falling back to HTTP bootstrap")
                    discardFailedNativeHandle()
                }
            }

            val bootstrap = callScreenBootstrap(server, clientX25519B64, clientEd25519B64)
            if (!attemptTracker.isCurrent(attemptId)) return

            if (!bootstrap.available) {
                val msg = when {
                    bootstrap.screenRecordingMissing ->
                        "Enable Screen Recording For FastControl On ${server.name}"
                    bootstrap.errorMessage.isNotBlank() -> bootstrap.errorMessage
                    else -> "Live Screen Is Unavailable On ${server.name}"
                }
                failSession(attemptId, "unavailable", msg)
                return
            }

            activeBaseUrl = bootstrap.baseUrl
            saveCachedCapabilities(server.id, bootstrap.capabilities)
            applyHostCapabilitiesToState(server.id, bootstrap.capabilities)
            val meta = identityStore.upsertHostMeta(
                ScreenHostMeta(
                    serverId = server.id,
                    hostX25519PkB64 = bootstrap.hostX25519PkB64,
                    hostEd25519PkB64 = bootstrap.hostEd25519PkB64,
                    udpPort = bootstrap.udpPort,
                    lastHandshakeSeq = bootstrap.handshakeSeqFloor,
                    preferredCodec = params.codec,
                    preferredPreset = params.qualityPreset,
                    preferredFps = params.targetFps,
                ),
            )
            activeHostMeta = meta

            val nextSeq = identityStore.reserveNextHandshakeSeq(server.id, bootstrap.handshakeSeqFloor)
            val endpoints = buildEndpointsForServer(server, bootstrap.endpoints, meta.udpPort)
            if (endpoints.isEmpty()) {
                failSession(attemptId, "no_endpoint", "No Network Address Available For ${server.name}")
                return
            }

            if (!attemptTracker.isCurrent(attemptId)) return

            val connectRc = dialNativeTransport(
                attemptId = attemptId,
                server = server,
                seeds = seeds,
                hostPk = meta.hostX25519PkBytes(),
                deviceName = deviceName,
                endpoints = endpoints,
                targetW = targetW,
                targetH = targetH,
                targetFps = params.targetFps,
                maxBitrate = maxBitrate,
                codecId = codecId,
                qualityPreset = params.qualityPreset,
                seqFloor = (nextSeq - 1L).coerceAtLeast(0L),
                timeoutSec = 6L,
            )
            if (!attemptTracker.isCurrent(attemptId)) return

            if (connectRc != 0) {
                failSession(
                    attemptId,
                    "connect_failed",
                    "Could Not Connect To Live Screen On ${server.name}",
                )
                return
            }

            val dt = (android.os.SystemClock.elapsedRealtime() - openStartedMs).coerceAtLeast(0L)
            Log.i(TAG, "UDP connected (fastPath=false) in ${dt}ms via ${endpoints.first().host}:${endpoints.first().port}")
            startTelemetryLoop(attemptId)
        } catch (ex: Throwable) {
            Log.w(TAG, "Live Screen open failed", ex)
            if (attemptTracker.isCurrent(attemptId)) {
                failSession(
                    attemptId,
                    "bootstrap_failed",
                    ex.message?.take(120)?.ifBlank { null } ?: "Could Not Open Live Screen",
                )
            }
        }
    }

    private fun dialNativeTransport(
        attemptId: Long,
        server: Server,
        seeds: ByteArray,
        hostPk: ByteArray,
        deviceName: String,
        endpoints: List<ScreenEndpoint>,
        targetW: Int,
        targetH: Int,
        targetFps: Int,
        maxBitrate: Int,
        codecId: Int,
        qualityPreset: Int,
        seqFloor: Long,
        timeoutSec: Long,
    ): Int {
        val createLatch = CountDownLatch(1)
        var connectRc = -1
        dialInProgress = true
        try {
            submitNative {
                try {
                    if (!attemptTracker.isCurrent(attemptId)) return@submitNative
                    val handle = ScreenNative.nativeClientCreate(
                        seeds,
                        hostPk,
                        deviceName,
                        endpoints.map { it.host }.toTypedArray(),
                        endpoints.map { it.port }.toIntArray(),
                        endpoints.map { it.pathKind }.toIntArray(),
                        targetW,
                        targetH,
                        targetFps,
                        maxBitrate,
                        codecId,
                        qualityPreset,
                        0,
                        false,
                        true,
                        streamAudio,
                        seqFloor,
                        nativeListener,
                    )
                    if (handle == 0L) {
                        connectRc = -1
                        return@submitNative
                    }
                    if (streamAudio) {
                        audioPlayer.start(48000)
                    }
                    synchronized(lifecycleLock) {
                        if (!attemptTracker.isCurrent(attemptId)) {
                            ScreenNative.nativeClientStop(handle)
                            ScreenNative.nativeClientDestroy(handle)
                            return@submitNative
                        }
                        nativeHandle = handle
                    }
                    connectRc = ScreenNative.nativeClientConnect(handle)
                    if (connectRc == 0 && attemptTracker.isCurrent(attemptId)) {
                        val advancedSeq = ScreenNative.nativeClientGetHandshakeSeq(handle)
                        runCatching { identityStore.advanceHandshakeSeq(server.id, advancedSeq) }
                        ScreenNative.nativeClientSendWakeDisplay(handle)
                        ScreenNative.nativeClientRequestWindowList(handle)
                        ScreenNative.nativeClientRequestIdr(handle)
                    }
                } finally {
                    createLatch.countDown()
                }
            }
            if (!createLatch.await(timeoutSec, TimeUnit.SECONDS)) {
                val h = nativeHandle
                if (h != 0L) ScreenNative.nativeClientStop(h)
                return -1
            }
            return connectRc
        } finally {
            dialInProgress = false
        }
    }

    private fun discardFailedNativeHandle() {
        reconnectJob?.cancel()
        reconnectJob = null
        val h: Long
        synchronized(lifecycleLock) {
            h = nativeHandle
            nativeHandle = 0L
        }
        if (h != 0L) {
            ScreenNative.nativeClientStop(h)
            submitNative {
                ScreenNative.nativeClientDisconnect(h)
                ScreenNative.nativeClientDestroy(h)
            }
        }
    }

    private fun startTelemetryLoop(attemptId: Long) {
        val scope = sessionScope ?: return
        telemetryJob?.cancel()
        telemetryJob = scope.launch {
            var lastStatsLogMs = 0L
            while (isActive && attemptTracker.isCurrent(attemptId)) {
                delay(TELEMETRY_POLL_MS)
                val h = nativeHandle
                if (h == 0L) break
                val t = ScreenNative.nativeClientGetTelemetry(h) ?: continue
                val fps = ((t.fpsX10 + 5) / 10).coerceAtLeast(0)
                val rttMs = (t.rttUs / 1000).coerceAtLeast(0)
                val encMs = (t.captureEncodeUs / 1000).coerceAtLeast(0)
                val decMs = (t.decodeUs / 1000).coerceAtLeast(0)
                val latencyMs = (rttMs + encMs + decMs).coerceAtLeast(0)
                val pathLabel = when (t.activePath) {
                    MdConstants.PATH_LAN -> "LAN"
                    MdConstants.PATH_TAILSCALE -> "Tailscale"
                    MdConstants.PATH_DIRECT -> "Direct"
                    else -> "Probing"
                }
                _state.update { cur ->
                    if (!cur.visible) cur
                    else cur.copy(
                        fps = if (cur.phase == ScreenPhase.LIVE) fps else 0,
                        latencyMs = if (cur.phase == ScreenPhase.LIVE) latencyMs else 0,
                        pathKind = pathLabel,
                        rttMs = rttMs,
                        encodeMs = encMs,
                        decodeMs = decMs,
                        bitrateKbps = t.bitrateKbps.coerceAtLeast(0),
                        packetLossPct = t.packetLossPermille / 10f,
                        videoWidth = if (t.videoWidth > 0) t.videoWidth else cur.videoWidth,
                        videoHeight = if (t.videoHeight > 0) t.videoHeight else cur.videoHeight,
                    )
                }
                val curState = _state.value
                if (curState.phase == ScreenPhase.LIVE) {
                    val nowMs = android.os.SystemClock.elapsedRealtime()
                    if (nowMs - lastStatsLogMs >= TELEMETRY_LOG_INTERVAL_MS) {
                        lastStatsLogMs = nowMs
                        val lossPct = String.format(java.util.Locale.US, "%.1f", t.packetLossPermille / 10f)
                        val resW = if (t.videoWidth > 0) t.videoWidth else curState.videoWidth
                        val resH = if (t.videoHeight > 0) t.videoHeight else curState.videoHeight
                        Log.i(
                            TAG,
                            "stream stats fps=$fps rtt=${rttMs}ms enc=${encMs}ms dec=${decMs}ms " +
                                "kbps=${t.bitrateKbps.coerceAtLeast(0)} loss=${lossPct}% " +
                                "res=${resW}x${resH} path=$pathLabel",
                        )
                    }
                }
                emitScreenStateToWeb(force = false)
            }
        }
    }

    private fun scheduleAutoReconnect() {
        val scope = sessionScope ?: return
        val attemptId = attemptTracker.current()
        if (reconnectJob?.isActive == true) return
        reconnectJob = scope.launch {
            var backoffMs = 500L
            for (i in 0 until 4) {
                delay(backoffMs)
                if (!attemptTracker.isCurrent(attemptId) || !_state.value.visible) return@launch
                if (_state.value.phase == ScreenPhase.LIVE) return@launch
                val h = nativeHandle
                if (h == 0L) return@launch
                val rcLatch = CountDownLatch(1)
                var rc = -1
                submitNative {
                    try {
                        val cur = nativeHandle
                        if (cur != 0L) {
                            // Never wipe decoder or re-resume an already-connected transport.
                            val tel = ScreenNative.nativeClientGetTelemetry(cur)
                            if (tel != null && tel.sessionState == MdConstants.STATE_CONNECTED) {
                                ScreenNative.nativeClientRequestIdr(cur)
                                rc = 0
                            } else {
                                decoder?.resetForResume()
                                rc = ScreenNative.nativeClientResume(cur, true)
                                if (rc == 0) {
                                    ScreenNative.nativeClientRequestIdr(cur)
                                }
                            }
                        }
                    } finally {
                        rcLatch.countDown()
                    }
                }
                rcLatch.await(4, TimeUnit.SECONDS)
                if (rc == 0) return@launch
                backoffMs = (backoffMs * 2L).coerceAtMost(4_000L)
            }
            if (attemptTracker.isCurrent(attemptId) && _state.value.visible && _state.value.phase != ScreenPhase.LIVE) {
                failSession(attemptId, "disconnected", "Live Screen Connection Lost")
            }
        }
    }

    private fun failSession(attemptId: Long, code: String, message: String) {
        if (!attemptTracker.isCurrent(attemptId)) return
        val handleToFree: Long
        val execToClose: ExecutorService?
        val decToRelease: LowLatencyDecoder?
        val scopeToCancel: CoroutineScope?
        synchronized(lifecycleLock) {
            handleToFree = nativeHandle
            nativeHandle = 0L
            execToClose = nativeExecutor
            nativeExecutor = null
            decToRelease = decoder
            decoder = null
            scopeToCancel = sessionScope
            sessionScope = null
        }
        telemetryJob?.cancel(); telemetryJob = null
        reconnectJob?.cancel(); reconnectJob = null
        scopeToCancel?.cancel()
        if (handleToFree != 0L) {
            ScreenNative.nativeClientStop(handleToFree)
        }
        decToRelease?.detachSurface()
        decToRelease?.release()
        audioPlayer.stop()
        if (handleToFree != 0L) {
            runAsyncCleanup(execToClose, handleToFree)
        } else {
            execToClose?.shutdown()
        }
        _state.update {
            it.copy(
                phase = ScreenPhase.FAILED,
                firstFrameRendered = false,
                fps = 0,
                latencyMs = 0,
                errorCode = code,
                errorMessage = message,
            )
        }
        emitScreenStateToWeb(force = true)
    }

    private fun teardownActiveTransport(
        capturePoster: Boolean,
        notifyHostStop: Boolean,
        keepVisible: Boolean = false,
    ) {
        attemptTracker.invalidate()
        touchEngine.cancelTimers()

        val poster = if (capturePoster && _state.value.visible && _state.value.firstFrameRendered) {
            capturePosterBitmap(attachedSurface, _state.value.videoWidth, _state.value.videoHeight)
        } else {
            null
        }

        val serverToNotify: Server?
        val baseToNotify: String
        val handleToClose: Long
        val decToRelease: LowLatencyDecoder?
        val execToClose: ExecutorService?
        val scopeToCancel: CoroutineScope?

        synchronized(lifecycleLock) {
            serverToNotify = activeServer
            baseToNotify = activeBaseUrl
            activeBaseUrl = ""
            handleToClose = nativeHandle
            nativeHandle = 0L
            decToRelease = decoder
            decoder = null
            execToClose = nativeExecutor
            nativeExecutor = null
            scopeToCancel = sessionScope
            sessionScope = null
        }

        telemetryJob?.cancel(); telemetryJob = null
        reconnectJob?.cancel(); reconnectJob = null
        scopeToCancel?.cancel()

        // Only stop immediately if a blocking connect/resume dial is in flight; otherwise let
        // runAsyncCleanup transmit priority UDP MD_CTRL_DISCONNECT before destroying the socket
        // so the Mac stops ScreenCaptureKit in < 15 ms instead of waiting on HTTP DELETE.
        if (handleToClose != 0L && dialInProgress) {
            ScreenNative.nativeClientStop(handleToClose)
        }

        // Synchronously detach surface and release MediaCodec + HandlerThread + ADPF.
        decToRelease?.detachSurface()
        decToRelease?.release()
        audioPlayer.stop()

        if (handleToClose != 0L) {
            runAsyncCleanup(execToClose, handleToClose)
        } else {
            execToClose?.shutdown()
        }

        if (notifyHostStop && serverToNotify != null && baseToNotify.isNotBlank()) {
            fireHostSessionDelete(serverToNotify, baseToNotify)
        }

        releaseLowLatencyWifiLock()
        onKeepScreenOnChanged("screen", false)
        onDisplayRefreshRateChanged(false)

        cursorPredX = -1f
        cursorPredY = -1f
        cursorDispW = 0f
        cursorDispH = 0f
        _cursorPacked.value = -1L
        _viewportTransform.value = ViewportTransform()
        _state.update {
            it.copy(
                visible = keepVisible,
                phase = if (keepVisible) ScreenPhase.RECONNECTING else ScreenPhase.IDLE,
                firstFrameRendered = false,
                posterBitmap = poster ?: if (keepVisible) it.posterBitmap?.takeIf { b -> !b.isRecycled } else null,
                fps = 0,
                latencyMs = 0,
                isZoomed = false,
                errorCode = "",
                errorMessage = "",
            )
        }
        emitScreenStateToWeb(force = true)

        if (poster != null && !keepVisible) {
            mainHandler.removeCallbacks(clearPosterRunnable)
            mainHandler.postDelayed(clearPosterRunnable, POSTER_CLEAR_DELAY_MS)
        }
    }

    private fun runAsyncCleanup(exec: ExecutorService?, handle: Long) {
        val cleanup = Runnable {
            try {
                inputRelease.releaseAll(
                    sendMouseUp = { btn ->
                        ScreenNative.nativeClientSendMouse(
                            handle,
                            MdConstants.MOUSE_UP_AT_CURSOR,
                            btn,
                            1,
                            0,
                            0,
                            0,
                        )
                    },
                    sendKeyUp = { key ->
                        ScreenNative.nativeClientSendKey(handle, key, false, 0)
                    },
                )
                ScreenNative.nativeClientDisconnect(handle)
                ScreenNative.nativeClientDestroy(handle)
            } finally {
                exec?.shutdown()
            }
        }
        val submitted = exec?.let { runCatching { it.execute(cleanup); true }.getOrDefault(false) } ?: false
        if (!submitted) {
            Thread(cleanup, "FastControl-ScreenCleanup").start()
        }
    }

    private fun releaseHeldInputsOnNative() {
        if (!inputRelease.hasHeldInputs()) return
        submitNative {
            val cur = nativeHandle
            if (cur == 0L) return@submitNative
            inputRelease.releaseAll(
                sendMouseUp = { btn ->
                    ScreenNative.nativeClientSendMouse(cur, MdConstants.MOUSE_UP_AT_CURSOR, btn, 1, 0, 0, 0)
                },
                sendKeyUp = { key ->
                    ScreenNative.nativeClientSendKey(cur, key, false, 0)
                },
            )
        }
    }

    private fun capturePosterBitmap(surface: Surface?, videoW: Int, videoH: Int): Bitmap? {
        if (surface == null || !surface.isValid) return null
        val srcW = if (videoW > 0) videoW else 1280
        val srcH = if (videoH > 0) videoH else 720
        val scale = minOf(1f, 720f / maxOf(srcW, srcH).toFloat())
        val dstW = (srcW * scale).roundToInt().coerceAtLeast(64)
        val dstH = (srcH * scale).roundToInt().coerceAtLeast(64)

        val bmp = runCatching { Bitmap.createBitmap(dstW, dstH, Bitmap.Config.ARGB_8888) }.getOrNull()
            ?: return null
        val thread = HandlerThread("FastControl-PosterCopy").apply { start() }
        val latch = CountDownLatch(1)
        var copyResult = PixelCopy.ERROR_UNKNOWN
        try {
            PixelCopy.request(
                surface,
                bmp,
                { res ->
                    copyResult = res
                    latch.countDown()
                },
                Handler(thread.looper),
            )
            val completed = latch.await(POSTER_COPY_TIMEOUT_MS, TimeUnit.MILLISECONDS)
            return if (completed && copyResult == PixelCopy.SUCCESS) {
                bmp
            } else {
                bmp.recycle()
                null
            }
        } catch (_: Throwable) {
            bmp.recycle()
            return null
        } finally {
            thread.quitSafely()
        }
    }

    private data class BootstrapResponse(
        val available: Boolean,
        val baseUrl: String,
        val udpPort: Int,
        val hostX25519PkB64: String,
        val hostEd25519PkB64: String,
        val endpoints: List<ScreenEndpoint>,
        val handshakeSeqFloor: Long,
        val screenRecordingMissing: Boolean,
        val errorMessage: String,
        val capabilities: HostCapabilities = HostCapabilities(),
    )

    private data class ControlPanelProbeResult(
        val capabilities: HostCapabilities?,
        val httpCode: Int,
    )

    private fun callScreenBootstrap(
        server: Server,
        clientX25519B64: String,
        clientEd25519B64: String,
    ): BootstrapResponse {
        val fallbackPlatform = lookupStoredServerPlatform(server.id) ?: "darwin"
        val payload = JSONObject()
            .put("clientX25519Pk", clientX25519B64)
            .put("clientEd25519Pk", clientEd25519B64)
            .put("deviceName", Build.MODEL?.ifBlank { "Android" } ?: "Android")
            .toString()

        val client = RelayTLS.client(server, HttpClients.shared)
            .newBuilder()
            .connectTimeout(1500, TimeUnit.MILLISECONDS)
            .readTimeout(2500, TimeUnit.MILLISECONDS)
            .build()

        var lastError = "Could Not Reach ${server.name}"
        for (base in orderedHttpUrls(server)) {
            val req = Request.Builder()
                .url("$base/api/screen/bootstrap")
                .header("Authorization", "Bearer ${server.token}")
                .post(payload.toRequestBody(JSON_MEDIA_TYPE))
                .build()
            try {
                client.newCall(req).execute().use { resp ->
                    val bodyStr = resp.body?.string().orEmpty()
                    val json = runCatching { JSONObject(bodyStr) }.getOrNull() ?: JSONObject()
                    if (!resp.isSuccessful) {
                        lastError = json.optString("error").ifBlank { "HTTP ${resp.code}" }
                        if (resp.code == 401 || resp.code == 403) {
                            return BootstrapResponse(
                                available = false,
                                baseUrl = base,
                                udpPort = MdConstants.DEFAULT_PORT,
                                hostX25519PkB64 = "",
                                hostEd25519PkB64 = "",
                                endpoints = emptyList(),
                                handshakeSeqFloor = 0L,
                                screenRecordingMissing = false,
                                errorMessage = "Reconnect To ${server.name} And Try Again",
                            )
                        }
                        return@use
                    }
                    val perms = json.optJSONObject("permissions")
                    val screenPerm = perms?.optBoolean("screenRecording", true) ?: true
                    val available = json.optBoolean("available", false)
                    val hostPk = json.optString("hostX25519Pk").trim()
                    if (!available || hostPk.isEmpty()) {
                        return BootstrapResponse(
                            available = false,
                            baseUrl = base,
                            udpPort = json.optInt("udpPort", MdConstants.DEFAULT_PORT),
                            hostX25519PkB64 = hostPk,
                            hostEd25519PkB64 = json.optString("hostEd25519Pk"),
                            endpoints = emptyList(),
                            handshakeSeqFloor = json.optLong("handshakeSeqFloor", 0L),
                            screenRecordingMissing = !screenPerm,
                            errorMessage = json.optString("error"),
                        )
                    }
                    val udpPort = json.optInt("udpPort", MdConstants.DEFAULT_PORT).coerceIn(1, 65535)
                    val eps = ArrayList<ScreenEndpoint>()
                    val arr = json.optJSONArray("endpoints")
                    if (arr != null) {
                        for (i in 0 until arr.length()) {
                            val item = arr.optJSONObject(i) ?: continue
                            val host = item.optString("host").trim()
                            if (host.isEmpty()) continue
                            val port = item.optInt("port", udpPort).coerceIn(1, 65535)
                            val kind = ScreenEndpointBuilder.parsePathKind(item.optString("kind"))
                            eps.add(ScreenEndpoint(host, port, kind))
                        }
                    }
                    val caps = HostCapabilities.fromBootstrapJson(json, fallbackPlatform = fallbackPlatform)
                    return BootstrapResponse(
                        available = true,
                        baseUrl = base,
                        udpPort = udpPort,
                        hostX25519PkB64 = hostPk,
                        hostEd25519PkB64 = json.optString("hostEd25519Pk"),
                        endpoints = eps,
                        handshakeSeqFloor = json.optLong("handshakeSeqFloor", 0L).coerceAtLeast(0L),
                        screenRecordingMissing = false,
                        errorMessage = "",
                        capabilities = caps,
                    )
                }
            } catch (ex: Exception) {
                lastError = ex.message ?: lastError
            }
        }
        throw IllegalStateException(lastError)
    }

    private fun fetchControlPanelCapabilities(server: Server): ControlPanelProbeResult {
        val fallbackPlatform = lookupStoredServerPlatform(server.id) ?: "darwin"
        val client = RelayTLS.client(server, HttpClients.shared)
            .newBuilder()
            .connectTimeout(1500, TimeUnit.MILLISECONDS)
            .readTimeout(2000, TimeUnit.MILLISECONDS)
            .build()
        var lastCode = -1
        for (base in orderedHttpUrls(server)) {
            val req = Request.Builder()
                .url("$base/api/control-panel")
                .header("Authorization", "Bearer ${server.token}")
                .get()
                .build()
            try {
                client.newCall(req).execute().use { resp ->
                    lastCode = resp.code
                    if (resp.isSuccessful) {
                        val bodyStr = resp.body?.string().orEmpty()
                        val json = runCatching { JSONObject(bodyStr) }.getOrNull() ?: return@use
                        val caps = HostCapabilities.fromControlPanelJson(json, fallbackPlatform = fallbackPlatform)
                        return ControlPanelProbeResult(capabilities = caps, httpCode = resp.code)
                    }
                    if (resp.code == 401 || resp.code == 403 || resp.code == 404 ||
                        resp.code == 501 || resp.code == 503
                    ) {
                        return ControlPanelProbeResult(capabilities = null, httpCode = resp.code)
                    }
                }
            } catch (_: Exception) {
            }
        }
        return ControlPanelProbeResult(capabilities = null, httpCode = lastCode)
    }

    private fun refreshHostCapabilitiesFromControlPanel(attemptId: Long, server: Server) {
        val probe = fetchControlPanelCapabilities(server)
        val caps = probe.capabilities ?: return
        saveCachedCapabilities(server.id, caps)
        if (!attemptTracker.isCurrent(attemptId)) return
        applyHostCapabilitiesToState(server.id, caps)
    }

    private fun lookupStoredServerPlatform(serverId: String): String? {
        val arr = runCatching { JSONArray(Store.serversJson(appContext)) }.getOrNull() ?: return null
        for (i in 0 until arr.length()) {
            val obj = arr.optJSONObject(i) ?: continue
            val url = obj.optString("url").trimEnd('/')
            val id = obj.optString("id").ifEmpty { url }
            if (id == serverId) {
                val p = obj.optString("platform", "").trim().lowercase()
                if (p.isNotEmpty()) return HostCapabilities.normalizePlatform(p)
                return null
            }
        }
        return null
    }

    private fun loadCachedCapabilities(serverId: String): HostCapabilities? {
        if (serverId.isBlank()) return null
        hostCapsMemory[serverId]?.let { return it }
        val raw = runCatching { hostCapsPrefs.getString(serverId, null) }.getOrNull() ?: return null
        val obj = runCatching { JSONObject(raw) }.getOrNull() ?: return null
        val parsed = HostCapabilities.fromCacheJson(obj) ?: return null
        hostCapsMemory[serverId] = parsed
        return parsed
    }

    private fun saveCachedCapabilities(serverId: String, caps: HostCapabilities) {
        if (serverId.isBlank()) return
        hostCapsMemory[serverId] = caps
        runCatching {
            hostCapsPrefs.edit().putString(serverId, caps.toJson().toString()).apply()
        }
    }

    private fun resolveInitialCapabilities(serverId: String): HostCapabilities {
        val storedPlatform = lookupStoredServerPlatform(serverId)
        val cached = loadCachedCapabilities(serverId)
        if (cached != null) {
            if (storedPlatform != null && storedPlatform != cached.platform) {
                return HostCapabilities(
                    platform = storedPlatform,
                    freefallAvailable = false,
                    speechAvailable = false,
                    voiceAvailable = false,
                    clipboardAvailable = storedPlatform == "darwin" || storedPlatform == "windows",
                )
            }
            return cached
        }
        val platform = storedPlatform ?: "darwin"
        return HostCapabilities(
            platform = platform,
            freefallAvailable = false,
            speechAvailable = false,
            voiceAvailable = false,
            clipboardAvailable = platform == "darwin" || platform == "windows",
        )
    }

    private fun applyHostCapabilitiesToState(serverId: String, caps: HostCapabilities) {
        var stopCall = false
        _state.update { cur ->
            if (cur.serverId != serverId && activeServer?.id != serverId) {
                cur
            } else {
                if (!caps.freefallAvailable && cur.voiceCallActive) {
                    stopCall = true
                }
                val effectiveDictation = HostCapabilities.resolveDictationEngine(
                    preferred = preferredDictationEngine,
                    hostPlatform = caps.platform,
                    hostSpeechAvailable = caps.speechAvailable,
                )
                cur.copy(
                    hostPlatform = caps.platform,
                    freefallAvailable = caps.freefallAvailable,
                    hostSpeechAvailable = caps.speechAvailable,
                    dictationEngine = if (cur.dictating) cur.dictationEngine else effectiveDictation,
                )
            }
        }
        if (stopCall) {
            rejectUnsupportedVoiceCall(serverId)
        }
    }

    private fun markFreefallUnavailable(serverId: String) {
        if (serverId.isBlank()) return
        val base = loadCachedCapabilities(serverId) ?: resolveInitialCapabilities(serverId)
        val updated = base.copy(
            freefallAvailable = false,
            voiceAvailable = base.speechAvailable,
        )
        saveCachedCapabilities(serverId, updated)
        applyHostCapabilitiesToState(serverId, updated)
    }

    private fun markSpeechUnavailable(serverId: String) {
        if (serverId.isBlank()) return
        val base = loadCachedCapabilities(serverId) ?: resolveInitialCapabilities(serverId)
        val updated = base.copy(
            speechAvailable = false,
            voiceAvailable = base.freefallAvailable,
        )
        saveCachedCapabilities(serverId, updated)
        applyHostCapabilitiesToState(serverId, updated)
    }

    private fun resolveDictationEngineForTarget(target: Server?): DictationEngine {
        if (target == null) return preferredDictationEngine
        val cur = _state.value
        if (cur.visible && activeServer?.id == target.id) {
            return HostCapabilities.resolveDictationEngine(
                preferred = preferredDictationEngine,
                hostPlatform = cur.hostPlatform,
                hostSpeechAvailable = cur.hostSpeechAvailable,
            )
        }
        val cached = loadCachedCapabilities(target.id)
        if (cached != null) {
            return HostCapabilities.resolveDictationEngine(
                preferred = preferredDictationEngine,
                hostPlatform = cached.platform,
                hostSpeechAvailable = cached.speechAvailable,
            )
        }
        val storedPlatform = lookupStoredServerPlatform(target.id)
        if (storedPlatform != null && storedPlatform != "darwin") {
            return DictationEngine.ANDROID
        }
        return preferredDictationEngine
    }

    private fun rejectUnsupportedVoiceCall(
        serverId: String,
        message: String = FREEFALL_UNAVAILABLE_NOTICE,
    ) {
        voiceCallStartSeq.incrementAndGet()
        voiceCallManager.stopCall()
        _state.update { cur ->
            cur.copy(
                voiceCallActive = false,
                voiceCallListening = false,
                voiceCallRunning = false,
                voiceCallText = "",
            )
        }
        onKeepScreenOnChanged("voice_call", false)
        showShareNotice(message)
        emitVoiceStateToWeb(serverIdOverride = serverId, errorMessage = message)
    }

    private fun fireHostSessionDelete(server: Server, baseUrl: String) {
        Thread({
            runCatching {
                val client = RelayTLS.client(server, HttpClients.shared)
                    .newBuilder()
                    .connectTimeout(2, TimeUnit.SECONDS)
                    .readTimeout(2, TimeUnit.SECONDS)
                    .build()
                val req = Request.Builder()
                    .url("${baseUrl.trimEnd('/')}/api/screen/session")
                    .header("Authorization", "Bearer ${server.token}")
                    .delete()
                    .build()
                client.newCall(req).execute().close()
            }
        }, "FastControl-ScreenDelete").start()
    }

    private fun applyClientPrefs(
        prefs: ScreenClientPrefs,
        pushToHost: Boolean,
        explicitServerId: String? = null,
        extraHostObj: JSONObject? = null,
    ) {
        val prevAudio = streamAudio
        autoSyncClipboard = prefs.autoSyncClipboard
        streamAudio = prefs.streamAudio
        preferredDictationEngine = prefs.dictationEngine
        touchEngine.mouseMode = prefs.mouseMode
        identityStore.saveClientPrefs(prefs)
        if (_state.value.visible) {
            if (streamAudio) {
                audioPlayer.start(48000)
            } else {
                audioPlayer.stop()
            }
            if (prevAudio != streamAudio && nativeHandle != 0L) {
                val curPreset = _state.value.qualityPreset.coerceIn(0, 2)
                val curFps = _state.value.targetFps.coerceIn(15, 120)
                val curCodec = if (_state.value.codec.lowercase() == "h264" || _state.value.codec.lowercase() == "avc") {
                    MdConstants.CODEC_H264
                } else {
                    MdConstants.CODEC_HEVC
                }
                val (hwW, hwH) = decoderMaxSizeForCodec(curCodec)
                val (w, h, bitrate) = streamProfileFor(curPreset, curFps, hwW, hwH)
                val wantAudio = streamAudio
                submitNative {
                    val cur = nativeHandle
                    if (cur != 0L) {
                        ScreenNative.nativeClientSetStreamConfig(
                            cur, w, h, curFps, bitrate, curCodec, curPreset,
                            _state.value.activeWindowId.toInt(), false, true, wantAudio,
                        )
                    }
                }
            }
        }
        _state.update {
            val nextEngine = if (it.visible) {
                HostCapabilities.resolveDictationEngine(
                    preferred = prefs.dictationEngine,
                    hostPlatform = it.hostPlatform,
                    hostSpeechAvailable = it.hostSpeechAvailable,
                )
            } else {
                prefs.dictationEngine
            }
            it.copy(
                mouseMode = prefs.mouseMode,
                cursorHighlight = prefs.cursorHighlight,
                streamAudio = prefs.streamAudio,
                dictationEngine = if (it.dictating) it.dictationEngine else nextEngine,
            )
        }
        val prefsJson = prefs.toJson()
        mainHandler.post { onEmitWebPrefs(prefsJson) }

        if (pushToHost) {
            val server = resolveServer(explicitServerId ?: activeServer?.id)
            if (server != null) {
                val body = JSONObject()
                    .put("autoSyncClipboard", prefs.autoSyncClipboard)
                    .put("cursorHighlightGlow", prefs.cursorHighlight)
                    .put("mouseMode", if (prefs.mouseMode == MouseMode.DIRECT) "direct" else "trackpad")
                    .put(
                        "sttProvider",
                        when (prefs.dictationEngine) {
                            DictationEngine.PARAKEET -> "parakeet"
                            DictationEngine.WHISPER -> "whisper"
                            DictationEngine.ANDROID -> "android"
                        },
                    )
                val freefallProvider = extraHostObj?.optString("freefallProvider").orEmpty().trim()
                if (freefallProvider.isNotEmpty()) {
                    body.put("freefallProvider", freefallProvider)
                }
                Thread({
                    postDormantBytes(
                        server = server,
                        path = "/api/control-panel/settings",
                        contentType = "application/json; charset=utf-8",
                        body = body.toString().toByteArray(Charsets.UTF_8),
                    )
                }, "FastControl-SyncSettings").start()
            }
        }
    }

    private fun dispatchVoiceTask(text: String) {
        val trimmed = text.trim()
        if (trimmed.isEmpty()) return
        val liveHandle = nativeHandle
        if (liveHandle != 0L && _state.value.visible && _state.value.phase == ScreenPhase.LIVE) {
            if (!_state.value.freefallAvailable) {
                rejectUnsupportedVoiceCall(activeServer?.id ?: _state.value.serverId)
                return
            }
            val payload = trimmed.toByteArray(Charsets.UTF_8)
            submitNative {
                val cur = nativeHandle
                if (cur != 0L) ScreenNative.nativeClientSendFreefallTask(cur, payload)
            }
            return
        }
        val server = resolveServer(voiceTargetServerId.ifBlank { activeServer?.id }) ?: return
        val cached = loadCachedCapabilities(server.id)
        if (cached != null && !cached.freefallAvailable) {
            rejectUnsupportedVoiceCall(server.id)
            return
        }
        val body = JSONObject().put("text", trimmed).toString().toByteArray(Charsets.UTF_8)
        Thread({
            val code = postDormantBytesWithStatus(server, "/api/voice/task", "application/json; charset=utf-8", body)
            if (code == 501 || code == 503) {
                markFreefallUnavailable(server.id)
                rejectUnsupportedVoiceCall(server.id)
            }
        }, "FastControl-VoiceTask").start()
    }

    private fun dispatchVoiceStop() {
        val liveHandle = nativeHandle
        if (liveHandle != 0L && _state.value.visible) {
            submitNative {
                val cur = nativeHandle
                if (cur != 0L) ScreenNative.nativeClientSendFreefallStop(cur)
            }
            return
        }
        val server = resolveServer(voiceTargetServerId.ifBlank { activeServer?.id }) ?: return
        Thread({
            postDormantBytes(server, "/api/voice/stop", "application/json; charset=utf-8", ByteArray(0))
        }, "FastControl-VoiceStop").start()
    }

    private fun uploadHttpDictate(wavFile: File, engine: DictationEngine): Boolean {
        val server = resolveServer(voiceTargetServerId.ifBlank { activeServer?.id }) ?: return false
        val engineParam = if (engine == DictationEngine.WHISPER) "whisper" else "parakeet"
        val client = RelayTLS.client(server, HttpClients.voice)
        for (base in orderedHttpUrls(server)) {
            val req = Request.Builder()
                .url("$base/api/voice/dictate?engine=$engineParam")
                .header("Authorization", "Bearer ${server.token}")
                .post(wavFile.asRequestBody("audio/wav".toMediaType()))
                .build()
            try {
                client.newCall(req).execute().use { resp ->
                    if (resp.isSuccessful) return true
                    if (resp.code == 501 || resp.code == 503) {
                        markSpeechUnavailable(server.id)
                        return false
                    }
                    if (resp.code == 401 || resp.code == 403) return false
                }
            } catch (_: Exception) {
            }
        }
        return false
    }

    private fun postDormantBytes(
        server: Server,
        path: String,
        contentType: String,
        body: ByteArray,
        connectTimeoutMs: Long = 4_000L,
        readTimeoutMs: Long = 10_000L,
    ): Boolean = postDormantBytesWithStatus(
        server = server,
        path = path,
        contentType = contentType,
        body = body,
        connectTimeoutMs = connectTimeoutMs,
        readTimeoutMs = readTimeoutMs,
    ) in 200..299

    private fun postDormantBytesWithStatus(
        server: Server,
        path: String,
        contentType: String,
        body: ByteArray,
        connectTimeoutMs: Long = 4_000L,
        readTimeoutMs: Long = 10_000L,
    ): Int {
        val client = RelayTLS.client(server, HttpClients.shared)
            .newBuilder()
            .connectTimeout(connectTimeoutMs, TimeUnit.MILLISECONDS)
            .readTimeout(readTimeoutMs, TimeUnit.MILLISECONDS)
            .build()
        val mediaType = contentType.toMediaType()
        var lastCode = -1
        for (base in orderedHttpUrls(server)) {
            val req = Request.Builder()
                .url("$base$path")
                .header("Authorization", "Bearer ${server.token}")
                .post(body.toRequestBody(mediaType))
                .build()
            try {
                client.newCall(req).execute().use { resp ->
                    lastCode = resp.code
                    if (resp.isSuccessful) return resp.code
                    if (resp.code == 401 || resp.code == 403 || resp.code == 501 || resp.code == 503) {
                        return resp.code
                    }
                }
            } catch (_: Exception) {
            }
        }
        return lastCode
    }

    private fun decodeBoundedJpeg(uri: Uri): ByteArray? {
        val bounds = BitmapFactory.Options().apply { inJustDecodeBounds = true }
        appContext.contentResolver.openInputStream(uri)?.use {
            BitmapFactory.decodeStream(it, null, bounds)
        }
        if (bounds.outWidth <= 0 || bounds.outHeight <= 0) return null
        var sample = 1
        while (maxOf(bounds.outWidth, bounds.outHeight) / sample > 2048) {
            sample *= 2
        }
        val decoded = appContext.contentResolver.openInputStream(uri)?.use {
            BitmapFactory.decodeStream(it, null, BitmapFactory.Options().apply { inSampleSize = sample })
        } ?: return null

        var scaled: Bitmap? = null
        try {
            val maxDim = maxOf(decoded.width, decoded.height)
            val target = if (maxDim > 2048) {
                val ratio = 2048f / maxDim.toFloat()
                Bitmap.createScaledBitmap(
                    decoded,
                    (decoded.width * ratio).roundToInt().coerceAtLeast(1),
                    (decoded.height * ratio).roundToInt().coerceAtLeast(1),
                    true,
                ).also { scaled = it }
            } else {
                decoded
            }
            var quality = 86
            while (quality >= 40) {
                val baos = ByteArrayOutputStream()
                if (!target.compress(Bitmap.CompressFormat.JPEG, quality, baos)) return null
                val bytes = baos.toByteArray()
                if (bytes.size <= MdConstants.MAX_CTRL_IMAGE_BYTES) return bytes
                quality -= 12
            }
            return null
        } finally {
            if (scaled != null && scaled !== decoded) {
                scaled?.recycle()
            }
            decoded.recycle()
        }
    }

    private fun buildEndpointsForServer(
        server: Server,
        bootstrapEndpoints: List<ScreenEndpoint>,
        udpPort: Int,
    ): List<ScreenEndpoint> {
        val discovered = RelayDiscovery.snapshotForSavedServers(appContext)
            .firstOrNull { it.serverId == server.id }
        val discoveredHost = discovered?.url?.toHttpUrlOrNull()?.host
        val port = if (discovered != null && discovered.udpPort in 1..65535) {
            discovered.udpPort
        } else {
            udpPort
        }
        return ScreenEndpointBuilder.build(
            bootstrapEndpoints = bootstrapEndpoints,
            serverUrls = server.urls,
            discoveredLanHost = discoveredHost,
            udpPort = port,
        )
    }

    private fun orderedHttpUrls(server: Server): List<String> {
        val out = LinkedHashSet<String>()
        if (activeServer?.id == server.id && activeBaseUrl.isNotBlank()) {
            out.add(activeBaseUrl.trimEnd('/'))
        }
        RelayDiscovery.snapshotForSavedServers(appContext)
            .firstOrNull { it.serverId == server.id }
            ?.let { out.add(it.url.trimEnd('/')) }
        for (u in server.urls) {
            out.add(u.trimEnd('/'))
        }
        return out.toList().sortedBy { url ->
            val h = url.toHttpUrlOrNull()?.host.orEmpty()
            when {
                url == activeBaseUrl.trimEnd('/') && activeBaseUrl.isNotBlank() -> 0
                ScreenEndpointBuilder.isNumericIpv4(h) && ScreenEndpointBuilder.classifyHost(h) == MdConstants.PATH_LAN -> 1
                ScreenEndpointBuilder.isNumericIpv4(h) -> 2
                else -> 3
            }
        }
    }

    private fun resolveServer(serverId: String?): Server? {
        val servers = Store.servers(appContext)
        if (servers.isEmpty()) return null
        val wanted = serverId?.trim().orEmpty()
        if (wanted.isNotEmpty()) {
            servers.firstOrNull { it.id == wanted }?.let { return it }
        }
        val active = UiState.activeServer
        if (active.isNotEmpty()) {
            servers.firstOrNull { it.id == active }?.let { return it }
        }
        return servers.first()
    }

    private fun submitNative(block: () -> Unit) {
        val exec = nativeExecutor ?: return
        runCatching { exec.execute(block) }
    }

    private fun showShareNotice(message: String) {
        mainHandler.post {
            _state.update { it.copy(shareNotice = message) }
            mainHandler.removeCallbacks(clearShareNoticeRunnable)
            mainHandler.postDelayed(clearShareNoticeRunnable, 2_400L)
        }
    }

    private fun buildScreenStateJson(): JSONObject {
        val s = _state.value
        val phaseStr = when (s.phase) {
            ScreenPhase.IDLE -> "idle"
            ScreenPhase.OPENING -> "opening"
            ScreenPhase.LIVE -> "live"
            ScreenPhase.RECONNECTING -> "reconnecting"
            ScreenPhase.CLOSING -> "closing"
            ScreenPhase.FAILED -> "failed"
        }
        return JSONObject()
            .put("v", 1)
            .put("server", s.serverId)
            .put("covered", s.visible)
            .put("phase", phaseStr)
            .put("fps", if (s.phase == ScreenPhase.LIVE) s.fps else 0)
            .put("latencyMs", if (s.phase == ScreenPhase.LIVE) s.latencyMs else 0)
            .put(
                "error",
                if (s.errorMessage.isNotBlank()) {
                    JSONObject()
                        .put("code", s.errorCode)
                        .put("message", s.errorMessage)
                } else {
                    JSONObject.NULL
                },
            )
    }

    private fun emitScreenStateToWeb(force: Boolean) {
        if (!force && _state.value.visible) return
        val now = System.currentTimeMillis()
        if (!force && now - lastWebStateEmitMs < 450L) return
        lastWebStateEmitMs = now
        val payload = buildScreenStateJson()
        mainHandler.post { onEmitWebScreenState(payload) }
    }

    private fun emitVoiceStateToWeb(
        serverIdOverride: String? = null,
        errorMessage: String? = null,
    ) {
        val s = _state.value
        val payload = JSONObject()
            .put("v", 1)
            .put("server", serverIdOverride?.ifBlank { null } ?: voiceTargetServerId.ifBlank { s.serverId })
            .put("active", s.voiceCallActive)
            .put("listening", s.voiceCallListening)
            .put("running", s.voiceCallRunning)
            .put("text", s.voiceCallText)
        if (!errorMessage.isNullOrBlank()) {
            payload.put("error", errorMessage)
        }
        mainHandler.post { onEmitWebVoiceState(payload) }
    }

    private fun acquireLowLatencyWifiLock() {
        synchronized(lifecycleLock) {
            if (wifiLock?.isHeld == true) return
            runCatching {
                val wm = appContext.getSystemService(Context.WIFI_SERVICE) as? WifiManager ?: return
                val mode = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
                    WifiManager.WIFI_MODE_FULL_LOW_LATENCY
                } else {
                    @Suppress("DEPRECATION")
                    WifiManager.WIFI_MODE_FULL_HIGH_PERF
                }
                val lock = wm.createWifiLock(mode, "FastControl:LiveScreen")
                lock.setReferenceCounted(false)
                lock.acquire()
                wifiLock = lock
            }
        }
    }

    private fun releaseLowLatencyWifiLock() {
        synchronized(lifecycleLock) {
            val lock = wifiLock
            wifiLock = null
            if (lock != null) {
                runCatching { if (lock.isHeld) lock.release() }
            }
        }
    }

    private val hwDecoderCapCache = HashMap<Int, Pair<Int, Int>>()

    private fun decoderMaxSizeForCodec(codecId: Int): Pair<Int, Int> {
        synchronized(hwDecoderCapCache) {
            hwDecoderCapCache[codecId]?.let { return it }
        }
        val queried = LowLatencyDecoder.queryMaxHardwareDecoderSize(codecId) ?: (0 to 0)
        synchronized(hwDecoderCapCache) {
            hwDecoderCapCache[codecId] = queried
        }
        return queried
    }

    companion object {
        private const val TAG = "FastControlScreen"
        private const val HOST_CAPS_PREFS_FILE = "fastcontrol_host_caps_v1"
        internal const val FREEFALL_UNAVAILABLE_NOTICE = "Freefall Is Unavailable On This Computer"
        private const val TELEMETRY_POLL_MS = 500L
        private const val TELEMETRY_LOG_INTERVAL_MS = 5_000L
        private const val POSTER_COPY_TIMEOUT_MS = 50L
        private const val POSTER_CLEAR_DELAY_MS = 380L
        private val JSON_MEDIA_TYPE = "application/json; charset=utf-8".toMediaType()

        private fun align16Down(value: Int): Int = (value / 16) * 16

        /**
         * Resolves requested (targetWidth, targetHeight, maxBitrateKbps) for the Android viewer.
         * - Crisp Text: Native (0, 0) or hardware decoder VideoCapabilities upper bound, 65000 kbps.
         * - Balanced: 2560 x 1600 (clamped only if hardware decoder upper bound is smaller), 25000 kbps.
         * - Low Bandwidth: 1280 x 800, 6000 kbps.
         */
        internal fun streamProfileFor(
            preset: Int,
            @Suppress("UNUSED_PARAMETER") targetFps: Int = 60,
            hwMaxWidth: Int = 0,
            hwMaxHeight: Int = 0,
        ): Triple<Int, Int, Int> {
            val hwW = if (hwMaxWidth > 0) align16Down(hwMaxWidth).coerceAtLeast(256) else 0
            val hwH = if (hwMaxHeight > 0) align16Down(hwMaxHeight).coerceAtLeast(256) else 0
            return when (preset) {
                MdConstants.QUALITY_CRISP_TEXT -> {
                    val w = if (hwW > 0 && hwH > 0) hwW else 0
                    val h = if (hwW > 0 && hwH > 0) hwH else 0
                    Triple(w, h, 65_000)
                }
                MdConstants.QUALITY_LOW_BANDWIDTH -> {
                    val w = if (hwW > 0) minOf(1280, hwW) else 1280
                    val h = if (hwH > 0) minOf(800, hwH) else 800
                    Triple(w, h, 6_000)
                }
                else -> {
                    val w = if (hwW > 0) minOf(2560, hwW) else 2560
                    val h = if (hwH > 0) minOf(1600, hwH) else 1600
                    Triple(w, h, 25_000)
                }
            }
        }
    }
}
