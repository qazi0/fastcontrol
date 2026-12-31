package net.siraj.fastcontrol.host

import android.app.Activity
import android.app.KeyguardManager
import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.app.Service
import android.content.ClipData
import android.content.ClipboardManager
import android.content.Context
import android.content.Intent
import android.content.pm.ServiceInfo
import android.net.ConnectivityManager
import android.net.NetworkCapabilities
import android.net.wifi.WifiInfo
import android.net.wifi.WifiManager
import android.os.Build
import android.os.Handler
import android.os.IBinder
import android.os.Looper
import android.os.PowerManager
import android.os.Process
import android.os.SystemClock
import android.provider.Settings
import android.util.DisplayMetrics
import android.util.Log
import android.view.WindowManager
import androidx.core.app.NotificationCompat
import androidx.core.app.RemoteInput
import androidx.core.content.FileProvider
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import net.siraj.fastcontrol.MainActivity
import net.siraj.fastcontrol.NetworkMonitor
import net.siraj.fastcontrol.R
import net.siraj.fastcontrol.bridge.MdConstants
import net.siraj.fastcontrol.bridge.NativeHostListener
import net.siraj.fastcontrol.bridge.NativeTelemetry
import net.siraj.fastcontrol.bridge.ScreenHostNative
import net.siraj.fastcontrol.bridge.ScreenNative
import org.json.JSONArray
import org.json.JSONObject
import java.io.Closeable
import java.io.File
import java.io.FileOutputStream
import java.nio.ByteBuffer
import java.util.Base64
import java.util.concurrent.Executors
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicLong

data class AndroidHostUiState(
    val enabled: Boolean = false,
    val running: Boolean = false,
    val streaming: Boolean = false,
    val turboAvailable: Boolean = false,
    val adbPaired: Boolean = false,
    val turboStarting: Boolean = false,
    val wirelessPairListening: Boolean = false,
    val wirelessPairPort: Int = 0,
    val wirelessPairStatus: String = "",
    val activeMode: String = "none", // "turbo", "tier2", "none"
    val screenOff: Boolean = false,
    val locked: Boolean = false,
    val accessibilityEnabled: Boolean = false,
    val hasMediaProjectionGrant: Boolean = false,
    val hostName: String = "Android",
    val httpPort: Int = AndroidHostSettings.DEFAULT_HTTP_PORT,
    val udpPort: Int = MdConstants.DEFAULT_PORT,
    val primaryUrl: String = "",
    val tailscaleUrl: String = "",
    val allUrls: List<String> = emptyList(),
    val pairingUri: String = "",
    val tlsPinHex: String = "",
    val pairingCodeFormatted: String = "",
    val pairingCodeExpiresAtMs: Long = 0L,
    val peerName: String = "",
    val peerIp: String = "",
    val pairedDeviceCount: Int = 0,
    val lastError: String = "",
)

/**
 * Always-on Android Duplex Host service (0% idle CPU when no viewer is connected).
 *
 * Lifecycle:
 * - Starts strictly with FOREGROUND_SERVICE_TYPE_SPECIAL_USE at idle, boot, and Turbo Mode.
 * - Promotes dynamically to SPECIAL_USE | MEDIA_PROJECTION only when Tier 2 fallback capture
 *   is actively streaming, and demotes immediately when the peer disconnects.
 * - Prefers Turbo Mode (@fastcontrol_shell_v1, up to 120 fps, zero cast popups, lockscreen
 *   unlock, physical screen-off) and falls back automatically to Tier 2 Pure App Mode.
 */
class AndroidHostService : Service() {

    private val mainHandler = Handler(Looper.getMainLooper())
    private val worker = Executors.newSingleThreadExecutor { r ->
        Thread(r, "fc-android-host").apply { isDaemon = true }
    }
    private val inputExecutor = Executors.newSingleThreadExecutor { r ->
        Thread(
            {
                runCatching { Process.setThreadPriority(Process.THREAD_PRIORITY_URGENT_DISPLAY) }
                r.run()
            },
            "fc-host-input",
        ).apply { isDaemon = true }
    }
    private val inputCoalescer = HostInputCoalescer(
        executor = inputExecutor,
        onMouse = { action, button, x, y -> activeBackend?.injectMouse(action, button, x, y) },
        onScroll = { dxPx, dyPx, phase -> activeBackend?.injectScroll(dxPx, dyPx, phase) },
    )
    private val adbBootstrapExecutor = Executors.newSingleThreadExecutor { r ->
        Thread(r, "fc-adb-bootstrap").apply { isDaemon = true }
    }
    private val wirelessPairLock = Any()
    @Volatile private var wirelessPairWatcher: Closeable? = null
    @Volatile private var wirelessPairListening = false
    @Volatile private var wirelessPairPort = 0
    @Volatile private var wirelessPairStatus = ""
    @Volatile private var turboStarting = false
    private val autoBootAttempts = AtomicInteger(0)
    private val lastAutoBootAttemptMs = AtomicLong(0L)
    private lateinit var adbKeyStore: LocalAdbKeyStore
    private val running = AtomicBoolean(false)
    private val mediaProjectionFgsActive = AtomicBoolean(false)
    private val pendingIdrRequested = AtomicBoolean(false)
    private val pendingBitrateBps = AtomicInteger(0)
    private val lastForwardedBitrateBps = AtomicInteger(0)
    private val idleTeardownGen = AtomicLong(0L)
    private val connectStartGen = AtomicLong(0L)
    private val streamLocksGuard = Any()
    private var wifiLock: WifiManager.WifiLock? = null
    private var cpuWakeLock: PowerManager.WakeLock? = null
    private var bootstrapWakeLock: PowerManager.WakeLock? = null
    private val wakeLockRenewRunnable = object : Runnable {
        override fun run() {
            if (!running.get() || !peerConnected) return
            synchronized(streamLocksGuard) {
                cpuWakeLock?.let { wl ->
                    runCatching { wl.acquire(CPU_WAKE_LOCK_MS) }
                }
            }
            mainHandler.postDelayed(this, CPU_WAKE_LOCK_RENEW_MS)
        }
    }

    private lateinit var store: HostIdentityStore
    private lateinit var nsdAdvertiser: HostNsdAdvertiser
    private var networkMonitor: NetworkMonitor? = null

    @Volatile private var settings = AndroidHostSettings()
    @Volatile private var bearerToken: String = ""
    @Volatile private var tlsMaterial: HostTlsMaterial? = null
    @Volatile private var hostX25519PkB64: String = ""
    @Volatile private var hostEd25519PkB64: String = ""
    @Volatile private var nativeHostHandle: Long = 0L
    @Volatile private var httpServer: HostHttpServer? = null

    private val backendLock = Any()
    private val udpPlaneLock = Any()
    @Volatile private var turboBackend: TurboShellHostBackend? = null
    @Volatile private var tier2Backend: Tier2MediaProjectionBackend? = null
    @Volatile private var activeBackend: HostCaptureBackend? = null
    @Volatile private var lastStreamRequest = HostStreamRequest()
    @Volatile private var activeWifiBudget = WifiLinkBudget(
        defaultBitrateKbps = HOST_WIFI_DEFAULT_BITRATE_KBPS,
        maxBitrateKbps = HOST_WIFI_MAX_BITRATE_KBPS,
        lanFloorKbps = HOST_LAN_BITRATE_FLOOR_KBPS,
    )
    @Volatile private var peerConnected = false
    @Volatile private var peerName = ""
    @Volatile private var peerIp = ""
    @Volatile private var turboAvailable = false
    @Volatile private var turboSupportsInprocessUdp = false
    @Volatile private var directUdpActive = false
    @Volatile private var directUdpClient: ShellDaemonClient? = null
    @Volatile private var directUdpBoundPort = 0
    @Volatile private var directUdpLastState: ShellUdpState? = null
    @Volatile private var turboMaxFps = 120
    @Volatile private var turboHevcSupported = true
    @Volatile private var displayWidth = 1080
    @Volatile private var displayHeight = 2400
    @Volatile private var screenOff = false
    @Volatile private var locked = false
    @Volatile private var lastSentAndroidStatePacked = -1
    @Volatile private var lastError = ""
    private val lastClipboardSentAtMs = AtomicLong(0L)
    @Volatile private var lastClipboardSentText = ""
    private val lastTurboReprobeMs = AtomicLong(0L)

    private val fpsWindowStartMs = AtomicLong(0L)
    private var fpsWindowFrames = 0
    private var fpsWindowBytes = 0L

    private val nativeListener = object : NativeHostListener {
        override fun onSessionState(state: Int, telemetry: NativeTelemetry) {
            worker.execute { handleNativeSessionState(state, telemetry) }
        }

        override fun onStreamConfig(
            targetWidth: Int,
            targetHeight: Int,
            targetFps: Int,
            maxBitrateKbps: Int,
            codec: Int,
            preset: Int,
            flags: Int,
        ) {
            worker.execute {
                val budget = refreshWifiLinkBudgetAndApplyNative()
                val maxW = if (targetWidth > 0) targetWidth.coerceIn(256, 8192) else 0
                val maxH = if (targetHeight > 0) targetHeight.coerceIn(256, 8192) else 0
                val fps = if (targetFps > 0) targetFps.coerceIn(15, 240) else 120
                val requestedKbps = resolveInitialBitrateKbps(maxBitrateKbps, budget)
                val bitrateBps = requestedKbps * 1000
                val streamAudio = (flags and STREAM_FLAG_AUDIO) != 0
                val req = HostStreamRequest(
                    maxWidth = maxW,
                    maxHeight = maxH,
                    targetFps = fps,
                    bitrateBps = bitrateBps,
                    codec = if (codec == MdConstants.CODEC_HEVC || codec == MdConstants.CODEC_H264) {
                        codec
                    } else {
                        MdConstants.CODEC_HEVC
                    },
                    streamAudio = streamAudio,
                )
                lastStreamRequest = req
                // Cancel any pending initial connect debounce now that viewer config arrived.
                connectStartGen.incrementAndGet()
                val cur = activeBackend
                if (cur != null && cur.isActive) {
                    lastForwardedBitrateBps.set(bitrateBps)
                    cur.reconfigure(req)
                    val h = nativeHostHandle
                    if (h != 0L) {
                        ScreenHostNative.nativeHostSetActiveCodec(h, cur.activeCodec)
                    }
                } else if (peerConnected) {
                    startCaptureBackendLocked(req)
                }
            }
        }

        override fun onIdrRequested() {
            val cur = activeBackend
            if (cur != null && cur.isActive) {
                inputCoalescer.enqueueTask(priority = true) { activeBackend?.requestKeyframe() }
            } else {
                // Latch initial MD_HS_FLAG_WANT_IDR while capture backend is starting up.
                pendingIdrRequested.set(true)
            }
        }

        override fun onBitrateTarget(targetKbps: Int, targetFps: Int) {
            val budget = activeWifiBudget
            val clampedKbps = clampAbrBitrateKbps(
                targetKbps = targetKbps,
                lanFloorKbps = budget.lanFloorKbps,
                maxKbps = budget.maxBitrateKbps,
            )
            val bps = clampedKbps * 1000
            if (bps == lastForwardedBitrateBps.get() && pendingBitrateBps.get() == 0) {
                return
            }
            val hadPending = pendingBitrateBps.getAndSet(bps) != 0
            if (!hadPending) {
                inputCoalescer.enqueueTask(priority = true) {
                    val latest = pendingBitrateBps.getAndSet(0)
                    val backend = activeBackend
                    if (latest > 0 && backend != null && backend.isActive &&
                        latest != lastForwardedBitrateBps.getAndSet(latest)
                    ) {
                        backend.setBitrate(latest)
                    }
                }
            }
        }

        override fun onMouseInput(action: Int, button: Int, clickCount: Int, modifiers: Int, x: Int, y: Int) {
            inputCoalescer.enqueueMouse(action, button, x, y)
        }

        override fun onScrollInput(dxPx: Int, dyPx: Int, modifiers: Int, phase: Int) {
            inputCoalescer.enqueueScroll(dxPx, dyPx, phase)
        }

        override fun onKeyInput(macKeycode: Int, isDown: Boolean, modifiers: Int) {
            inputCoalescer.enqueueTask { activeBackend?.injectKey(macKeycode, isDown, modifiers) }
        }

        override fun onTextInput(utf8Bytes: ByteArray) {
            val text = String(utf8Bytes, Charsets.UTF_8)
            if (text.isNotEmpty()) {
                inputCoalescer.enqueueTask { activeBackend?.injectText(text) }
            }
        }

        override fun onMacroInput(macroKind: Int) {
            inputCoalescer.enqueueTask { handleMacro(macroKind) }
        }

        override fun onClipboardText(utf8Bytes: ByteArray) {
            val text = String(utf8Bytes, Charsets.UTF_8)
            if (text.isNotEmpty()) {
                worker.execute { applyIncomingClipboardText(text, paste = false) }
            }
        }

        override fun onClipboardImage(imageBytes: ByteArray, paste: Boolean) {
            if (imageBytes.isNotEmpty()) {
                val mime = if (imageBytes.size >= 4 &&
                    imageBytes[0] == 0x89.toByte() &&
                    imageBytes[1] == 0x50.toByte()
                ) {
                    "image/png"
                } else {
                    "image/jpeg"
                }
                worker.execute { applyIncomingClipboardImage(imageBytes, mime, paste) }
            }
        }

        override fun onWakeDisplay() {
            worker.execute { wakeDisplay() }
        }

        override fun onAndroidAction(actionId: Int, arg: Int) {
            worker.execute { performAndroidActionInternal(actionId, arg) }
        }

        override fun onPeerDisconnect() {
            worker.execute {
                idleTeardownGen.incrementAndGet()
                connectStartGen.incrementAndGet()
                peerConnected = false
                peerName = ""
                peerIp = ""
                stopCaptureBackendLocked()
                publishUiState()
                httpServer?.bumpAndBroadcastControlPanel()
            }
        }
    }

    private val backendCallbacks = object : HostBackendCallbacks {
        override fun onVideoFrame(
            annexB: ByteArray,
            length: Int,
            frameId: Int,
            ptsUs: Long,
            codec: Int,
            width: Int,
            height: Int,
            flags: Int,
        ) {
            val handle = nativeHostHandle
            if (handle == 0L || length <= 0) return
            displayWidth = width
            displayHeight = height
            ScreenHostNative.nativeHostSendVideo(
                handle = handle,
                bitstream = annexB,
                length = length,
                frameId = frameId,
                ptsUs = ptsUs,
                codec = codec,
                width = width,
                height = height,
                flags = flags,
            )
            recordVideoPerf(handle, length, width, height)
        }

        override fun onVideoFrameDirect(
            directBuf: ByteBuffer,
            offset: Int,
            length: Int,
            frameId: Int,
            ptsUs: Long,
            codec: Int,
            width: Int,
            height: Int,
            flags: Int,
        ) {
            val handle = nativeHostHandle
            if (handle == 0L || length <= 0) return
            displayWidth = width
            displayHeight = height
            ScreenHostNative.nativeHostSendVideoDirect(
                handle = handle,
                directBuf = directBuf,
                offset = offset,
                length = length,
                frameId = frameId,
                ptsUs = ptsUs,
                codec = codec,
                width = width,
                height = height,
                flags = flags,
            )
            recordVideoPerf(handle, length, width, height)
        }

        override fun onAudioFrame(
            pcm16: ByteArray,
            length: Int,
            seq: Int,
            ptsUs: Long,
            sampleRate: Int,
            channels: Int,
            format: Int,
            frameSamples: Int,
        ) {
            val handle = nativeHostHandle
            if (handle == 0L || length <= 0) return
            ScreenHostNative.nativeHostSendAudio(
                handle = handle,
                pcmBytes = pcm16,
                length = length,
                seq = seq,
                ptsUs = ptsUs,
                sampleRate = sampleRate,
                channels = channels,
                format = format,
                frameSamples = frameSamples,
            )
        }

        override fun onDisplayStateChanged(
            width: Int,
            height: Int,
            screenOff: Boolean,
            locked: Boolean,
            maxRefreshHz: Int,
        ) {
            if (width > 0 && height > 0) {
                displayWidth = width
                displayHeight = height
            }
            this@AndroidHostService.screenOff = screenOff
            this@AndroidHostService.locked = locked
            emitAndroidStateToPeer(force = false)
            publishUiState()
            httpServer?.bumpAndBroadcastControlPanel()
        }

        override fun onClipboardChanged(text: String) {
            if (!settings.autoSyncClipboard || text.isEmpty()) return
            val now = SystemClock.elapsedRealtime()
            if (text == lastClipboardSentText && now - lastClipboardSentAtMs.get() < 1_500L) {
                return
            }
            val handle = nativeHostHandle
            if (handle == 0L || !peerConnected) return
            val bytes = text.toByteArray(Charsets.UTF_8)
            if (bytes.size <= 262_144) {
                ScreenHostNative.nativeHostSendClipboardText(handle, bytes)
            }
        }

        override fun onBackendError(message: String, fatal: Boolean) {
            Log.w(TAG, "Capture backend error (fatal=$fatal): $message")
            lastError = message
            if (!fatal) {
                publishUiState()
                return
            }
            worker.execute {
                val cur = activeBackend
                if (cur != null && cur.mode == HostCaptureMode.TURBO && peerConnected) {
                    // Attempt automatic Tier 2 fallback if grant is available.
                    stopCaptureBackendLocked()
                    turboAvailable = false
                    if (mediaProjectionGrant != null) {
                        startCaptureBackendLocked(lastStreamRequest)
                    }
                }
                publishUiState()
            }
        }
    }

    private val httpDelegate = object : HostControlDelegate {
        override fun getHostName(): String = settings.hostName
        override fun getBearerToken(): String = bearerToken
        override fun getTlsPinHex(): String = if (settings.useTls) tlsMaterial?.pinHex.orEmpty() else ""
        override fun isTlsEnabled(): Boolean = settings.useTls
        override fun getHttpPort(): Int = httpServer?.boundPort?.takeIf { it > 0 } ?: settings.httpPort
        override fun getUdpPort(): Int {
            if (directUdpActive) {
                return directUdpBoundPort.takeIf { it > 0 } ?: settings.udpPort
            }
            val h = nativeHostHandle
            val bound = if (h != 0L) ScreenHostNative.nativeHostGetBoundPort(h) else 0
            return if (bound > 0) bound else settings.udpPort
        }

        override fun getReachableUrls(): List<String> =
            HostNetworkAddresses.buildUrls(settings.useTls, getHttpPort())

        override fun getUdpEndpoints(): List<HostEndpointInfo> =
            HostNetworkAddresses.buildUdpEndpoints(getUdpPort())

        override fun getControlPanelJson(rev: Long): JSONObject = buildControlPanelJson(rev)

        override fun applyControlPanelPatch(patch: JSONObject): JSONObject {
            val cur = settings
            val updated = cur.copy(
                autoSyncClipboard = if (patch.has("autoSyncClipboard")) {
                    patch.optBoolean("autoSyncClipboard", cur.autoSyncClipboard)
                } else {
                    cur.autoSyncClipboard
                },
            )
            settings = updated
            store.saveSettings(updated)
            return buildControlPanelJson(0L)
        }

        override fun handleScreenBootstrap(body: JSONObject): HostHttpActionResult =
            handleBootstrapRequest(body)

        override fun handleScreenSessionDelete(): JSONObject {
            if (directUdpActive) {
                worker.execute {
                    directUdpClient?.disconnectDirectUdpPeer()
                    peerConnected = false
                    peerName = ""
                    peerIp = ""
                    screenOff = false
                    directUdpLastState = null
                    releaseStreamingLocks()
                    publishUiState()
                    updateNotification()
                    httpServer?.bumpAndBroadcastControlPanel()
                }
                return JSONObject().put("ok", true).put("streaming", false)
            }
            val h = nativeHostHandle
            if (h != 0L) {
                ScreenHostNative.nativeHostDisconnectPeer(h)
            }
            worker.execute {
                idleTeardownGen.incrementAndGet()
                connectStartGen.incrementAndGet()
                peerConnected = false
                peerName = ""
                peerIp = ""
                stopCaptureBackendLocked()
                publishUiState()
                httpServer?.bumpAndBroadcastControlPanel()
            }
            return JSONObject().put("ok", true).put("streaming", false)
        }

        override fun handleScreenDeviceRevoke(clientX25519PkB64: String): HostHttpActionResult {
            val pkBytes = runCatching { Base64.getUrlDecoder().decode(clientX25519PkB64) }.getOrNull()
                ?: return HostHttpActionResult(400, JSONObject().put("ok", false).put("error", "invalid key"))
            if (pkBytes.size != 32) {
                return HostHttpActionResult(400, JSONObject().put("ok", false).put("error", "invalid key length"))
            }
            val rc = if (directUdpActive) {
                val ack = directUdpClient?.removeDirectUdpClient(pkBytes)
                if (ack != null && ack.ok) ack.value.toInt() else MD_ERR_INVALID_ARG
            } else {
                val h = nativeHostHandle
                if (h != 0L) ScreenHostNative.nativeHostRevokeDevice(h, pkBytes) else MD_ERR_INVALID_ARG
            }
            val removed = store.revokePairedClient(clientX25519PkB64)
            publishUiState()
            return if (rc == MD_OK || removed) {
                HostHttpActionResult(200, JSONObject().put("ok", true).put("revoked", true))
            } else {
                HostHttpActionResult(404, JSONObject().put("ok", false).put("revoked", false))
            }
        }

        override fun getDisplayDimensions(): Pair<Int, Int> = displayWidth to displayHeight

        override fun handleGetClipboardText(): String? = readClipboardText()

        override fun handleSetClipboardText(text: String, paste: Boolean): Boolean =
            applyIncomingClipboardText(text, paste)

        override fun handleSetClipboardImage(bytes: ByteArray, mimeType: String, paste: Boolean): Boolean =
            applyIncomingClipboardImage(bytes, mimeType, paste)

        override fun handleAndroidAction(actionName: String, enabled: Boolean?): HostHttpActionResult {
            val (actionId, arg) = mapActionName(actionName, enabled)
                ?: return HostHttpActionResult(
                    400,
                    JSONObject().put("ok", false).put("error", "unsupported action"),
                )
            val ok = performAndroidActionInternal(actionId, arg)
            return HostHttpActionResult(
                if (ok) 200 else 503,
                JSONObject()
                    .put("ok", ok)
                    .put("action", actionName.lowercase())
                    .put("screenOff", screenOff)
                    .put("captureMode", currentCaptureMode().jsonValue),
            )
        }

        override fun onIncomingConnection() {
            acquireBootstrapWakeLock(INCOMING_CONN_WAKE_LOCK_MS)
        }
    }

    override fun onCreate() {
        super.onCreate()
        instance = this
        store = HostIdentityStore(this)
        adbKeyStore = LocalAdbKeyStore(this)
        nsdAdvertiser = HostNsdAdvertiser(this)
        turboBackend = TurboShellHostBackend { store.loadShellIpcSecretBytes() }
        tier2Backend = Tier2MediaProjectionBackend(
            context = this,
            consumeProjectionGrant = { consumeMediaProjectionGrant() },
            onRequireMediaProjectionFgs = { active -> setMediaProjectionFgs(active) },
            onProjectionInvalidated = { invalidateMediaProjectionGrant() },
        )
        readDisplayMetricsFallback()
        ensureNotificationChannel()
    }

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        // Android 12+ requires startForeground immediately on startForegroundService().
        promoteForeground(includeMediaProjection = mediaProjectionFgsActive.get())

        val action = intent?.action.orEmpty()
        if (action == ACTION_STOP) {
            store.setHostEnabled(false)
            stopSelf()
            return START_NOT_STICKY
        }

        if (!running.getAndSet(true)) {
            worker.execute { startHostStack() }
        } else if (action == ACTION_START || action == ACTION_REFRESH) {
            worker.execute {
                if (!directUdpActive) {
                    probeTurboStatus()
                    ensureUdpPlaneUpgradedIfAvailableOnWorker()
                }
                if (action == ACTION_REFRESH) {
                    refreshTlsAndDiscoveryIfNeeded()
                }
                publishUiState()
                updateNotification()
            }
        }
        return START_STICKY
    }

    override fun onBind(intent: Intent?): IBinder? = null

    override fun onDestroy() {
        running.set(false)
        connectStartGen.incrementAndGet()
        idleTeardownGen.incrementAndGet()
        if (instance === this) instance = null
        networkMonitor?.stop()
        networkMonitor = null
        cancelWirelessPairingInternal()
        adbBootstrapExecutor.shutdownNow()
        nsdAdvertiser.stop()
        httpServer?.stop()
        httpServer = null

        // Stop and drain worker/input executors BEFORE tearing down native & direct UDP handles
        // so no concurrent startHostStack / upgrade / disconnect task can recreate UDP :47910.
        worker.shutdownNow()
        inputExecutor.shutdownNow()
        runCatching { worker.awaitTermination(800L, TimeUnit.MILLISECONDS) }

        synchronized(backendLock) {
            stopCaptureBackendLocked()
        }
        stopDirectUdpBlockingForDestroy()
        inputCoalescer.clear()
        releaseStreamingLocks()
        stopAndDestroyInAppNativeHostLocked()
        peerConnected = false
        peerName = ""
        peerIp = ""
        screenOff = false
        publishUiState(serviceRunning = false)
        super.onDestroy()
    }

    private fun startHostStack() {
        try {
            settings = store.loadSettings().copy(enabled = true)
            store.setHostEnabled(true)
            bearerToken = store.loadOrCreateBearerToken()
            probeTurboStatus()

            // 1. Derive host UDP public keys and bring up the UDP data plane:
            //    prefer UID-2000 in-process native UDP host (100% OLAF-immune, zero loopback TCP hop),
            //    falling back seamlessly to in-app ScreenHostNative when Turbo is unavailable.
            ScreenHostNative.ensureLoaded()
            val seeds = store.loadOrCreateUdpIdentitySeeds()
            try {
                val pubKeys = ScreenNative.nativeIdentityPublicKeys(seeds)
                if (pubKeys == null || pubKeys.size < 64) {
                    throw IllegalStateException("Unable to derive host UDP public keys")
                }
                hostX25519PkB64 = Base64.getUrlEncoder().withoutPadding()
                    .encodeToString(pubKeys.copyOfRange(0, 32))
                hostEd25519PkB64 = Base64.getUrlEncoder().withoutPadding()
                    .encodeToString(pubKeys.copyOfRange(32, 64))

                val initialBudget = queryWifiLinkBudgetSnapshot()
                activeWifiBudget = initialBudget

                val activatedDirect = if (turboAvailable && turboSupportsInprocessUdp) {
                    tryActivateDirectUdpOnWorker(seeds, initialBudget)
                } else {
                    false
                }
                if (!activatedDirect) {
                    startInAppNativeHostLocked(seeds, initialBudget)
                }
            } finally {
                seeds.fill(0)
            }

            // 2. Start HTTP/HTTPS + RFC 6455 /ws server.
            val sslCtx = if (settings.useTls) {
                val mat = refreshTlsMaterial()
                mat.buildSslContext()
            } else {
                null
            }
            val server = HostHttpServer(httpDelegate)
            try {
                server.start(settings.httpPort, sslCtx)
            } catch (ex: Exception) {
                Log.w(TAG, "Preferred port ${settings.httpPort} busy (${ex.message}), falling back to ephemeral port")
                server.start(0, sslCtx)
            }
            httpServer = server

            // 3. Advertise `_fastcontrol._tcp.` via mDNS.
            val actualUdp = httpDelegate.getUdpPort()
            nsdAdvertiser.start(
                HostNsdAdvertiser.AdvertiseConfig(
                    hostName = settings.hostName,
                    httpPort = server.boundPort,
                    udpPort = actualUdp,
                    useTls = settings.useTls,
                    token = bearerToken,
                    tailscaleIp = currentTailscaleIp(),
                ),
            )

            // 4. Watch Wi-Fi / Tailscale transitions to keep TLS SANs & mDNS fresh.
            autoBootAttempts.set(0)
            lastAutoBootAttemptMs.set(0L)
            mainHandler.post {
                networkMonitor?.stop()
                networkMonitor = NetworkMonitor(
                    context = this,
                    tag = "HostNetMon",
                    onChange = {
                        worker.execute {
                            refreshTlsAndDiscoveryIfNeeded()
                            maybeAutoArmTurboOnWifiReady()
                            publishUiState()
                        }
                    },
                ).also { it.start() }
            }

            lastError = ""
            publishUiState()
            updateNotification()

            // 5. If Wireless Debugging was previously paired and Turbo is not running yet
            //    (e.g. right after a phone reboot), automatically re-arm UID-2000 Turbo Mode
            //    with zero USB and zero manual taps whenever WRITE_SECURE_SETTINGS or
            //    Wireless Debugging is available.
            maybeAutoArmTurboOnWifiReady()
        } catch (ex: Throwable) {
            Log.e(TAG, "Failed to start Android Host stack", ex)
            lastError = ex.message ?: "Failed to start host"
            publishUiState()
        }
    }

    private fun refreshTlsMaterial(): HostTlsMaterial {
        val addrs = HostNetworkAddresses.discoverIpv4Addresses().map { it.ip }
        val ipSans = (addrs + "127.0.0.1").distinct()
        val label = HostNsdAdvertiser.sanitizeHostLabel(settings.hostName)
        val dnsSans = listOf("localhost", "$label.local")
        val mat = store.loadOrRefreshTlsMaterial(
            commonName = settings.hostName,
            dnsSans = dnsSans,
            ipSans = ipSans,
        )
        tlsMaterial = mat
        return mat
    }

    private fun refreshTlsAndDiscoveryIfNeeded() {
        val server = httpServer ?: return
        if (!running.get()) return
        if (settings.useTls) {
            val prevSig = tlsMaterial?.sanSignature
            val nextMat = refreshTlsMaterial()
            if (prevSig != null && prevSig != nextMat.sanSignature) {
                val port = server.boundPort.takeIf { it > 0 } ?: settings.httpPort
                runCatching {
                    val sslCtx = nextMat.buildSslContext()
                    server.start(port, sslCtx)
                }.onFailure { ex ->
                    Log.w(TAG, "TLS server SAN reload failed: ${ex.message}")
                }
            }
        }
        nsdAdvertiser.refreshOnNetworkChange(tailscaleIp = currentTailscaleIp())
        val budget = refreshWifiLinkBudgetAndApplyNative()
        val cur = activeBackend
        if (cur != null && cur.isActive) {
            val curBps = lastForwardedBitrateBps.get()
            val maxBps = budget.maxBitrateKbps * 1000
            if (curBps > maxBps) {
                lastForwardedBitrateBps.set(maxBps)
                inputCoalescer.enqueueTask(priority = true) { activeBackend?.setBitrate(maxBps) }
            }
        }
        httpServer?.bumpAndBroadcastControlPanel()
    }

    private fun startInAppNativeHostLocked(seeds: ByteArray, budget: WifiLinkBudget) {
        synchronized(udpPlaneLock) {
            if (!running.get()) return
            stopAndDestroyInAppNativeHostLocked()
            val handle = ScreenHostNative.nativeHostCreate(
                seed64 = seeds,
                listenPort = settings.udpPort,
                hostName = settings.hostName,
                listener = nativeListener,
            )
            if (handle == 0L) {
                throw IllegalStateException("nativeHostCreate failed")
            }
            if (!running.get()) {
                ScreenHostNative.nativeHostStop(handle)
                ScreenHostNative.nativeHostDestroy(handle)
                return
            }
            nativeHostHandle = handle
            for (client in store.loadPairedClients()) {
                runCatching {
                    ScreenHostNative.nativeHostRegisterDevice(
                        handle = handle,
                        x25519Pk = client.x25519Bytes(),
                        ed25519Pk = client.ed25519Bytes(),
                        deviceName = client.deviceName,
                    )
                }
            }
            val startRc = ScreenHostNative.nativeHostStart(handle)
            if (startRc != MD_OK || !running.get()) {
                stopAndDestroyInAppNativeHostLocked()
                if (startRc != MD_OK) {
                    throw IllegalStateException("nativeHostStart failed ($startRc)")
                }
                return
            }
            ScreenHostNative.nativeHostSetMaxBitrateKbps(handle, budget.maxBitrateKbps)
        }
    }

    private fun stopAndDestroyInAppNativeHostLocked() {
        val h = synchronized(udpPlaneLock) {
            val cur = nativeHostHandle
            nativeHostHandle = 0L
            cur
        }
        if (h != 0L) {
            ScreenHostNative.nativeHostStop(h)
            ScreenHostNative.nativeHostDestroy(h)
        }
    }

    private fun tryActivateDirectUdpOnWorker(seeds: ByteArray, budget: WifiLinkBudget): Boolean {
        if (!running.get()) return false
        val secret = store.loadShellIpcSecretBytes() ?: return false
        // Stop in-app UDP host FIRST so UDP :47910 is completely free for UID-2000 ShellHostMain.
        synchronized(backendLock) {
            stopCaptureBackendLocked()
        }
        stopAndDestroyInAppNativeHostLocked()
        if (!running.get()) return false

        val client = ShellDaemonClient()
        val listener = object : ShellDaemonListener {
            override fun onVideoFrame(frame: ShellVideoFrame) = Unit
            override fun onAudioFrame(frame: ShellAudioFrame) = Unit

            override fun onDisplayInfo(info: ShellDisplayInfo) {
                runCatching {
                    worker.execute {
                        if (!running.get() || !directUdpActive || directUdpClient !== client) return@execute
                        if (info.dispW > 0 && info.dispH > 0) {
                            displayWidth = info.dispW
                            displayHeight = info.dispH
                        }
                        if (info.maxRefreshHz > 0) {
                            turboMaxFps = info.maxRefreshHz.coerceIn(60, 240)
                        }
                        screenOff = info.physicalScreenOff
                        locked = info.locked
                        publishUiState()
                        httpServer?.bumpAndBroadcastControlPanel()
                    }
                }
            }

            override fun onClipboardData(source: Int, text: String) = Unit

            override fun onDirectUdpState(state: ShellUdpState) {
                runCatching {
                    worker.execute {
                        if (!running.get() || !directUdpActive || directUdpClient !== client) return@execute
                        directUdpLastState = state
                        if (state.width > 0 && state.height > 0) {
                            displayWidth = state.width
                            displayHeight = state.height
                        }
                        if (state.state == MdConstants.STATE_CONNECTED || state.streaming) {
                            peerConnected = true
                            peerName = state.peerName.ifBlank { "Mac" }
                            peerIp = state.peerIp
                            acquireStreamingLocks()
                        } else if (state.state == MdConstants.STATE_IDLE ||
                            state.state == MdConstants.STATE_DISCONNECTED
                        ) {
                            peerConnected = false
                            peerName = ""
                            peerIp = ""
                            screenOff = false
                            releaseStreamingLocks()
                        }
                        publishUiState()
                        updateNotification()
                        httpServer?.bumpAndBroadcastControlPanel()
                    }
                }
            }

            override fun onDirectUdpClipboardImage(imageBytes: ByteArray, paste: Boolean) {
                if (imageBytes.isEmpty()) return
                val mime = if (imageBytes.size >= 4 &&
                    imageBytes[0] == 0x89.toByte() &&
                    imageBytes[1] == 0x50.toByte()
                ) {
                    "image/png"
                } else {
                    "image/jpeg"
                }
                runCatching { worker.execute { applyIncomingClipboardImage(imageBytes, mime, paste) } }
            }

            override fun onError(code: Int, message: String) {
                Log.w(TAG, "Direct UDP shell daemon error ($code): $message")
                lastError = message
                publishUiState()
            }

            override fun onDisconnected() {
                runCatching {
                    worker.execute {
                        val wasOwned = synchronized(udpPlaneLock) {
                            if (!directUdpActive || directUdpClient !== client) {
                                false
                            } else {
                                directUdpActive = false
                                directUdpClient = null
                                directUdpBoundPort = 0
                                directUdpLastState = null
                                true
                            }
                        }
                        if (!wasOwned) return@execute
                        Log.w(TAG, "Direct UDP shell daemon disconnected; restoring in-app UDP host")
                        turboAvailable = false
                        turboSupportsInprocessUdp = false
                        peerConnected = false
                        peerName = ""
                        peerIp = ""
                        screenOff = false
                        releaseStreamingLocks()
                        if (running.get()) {
                            runCatching {
                                val fallbackSeeds = store.loadOrCreateUdpIdentitySeeds()
                                try {
                                    startInAppNativeHostLocked(fallbackSeeds, activeWifiBudget)
                                } finally {
                                    fallbackSeeds.fill(0)
                                }
                            }.onFailure { ex ->
                                Log.e(TAG, "Failed to restore in-app UDP host after daemon drop", ex)
                                lastError = ex.message ?: "UDP restore failed"
                            }
                            publishUiState()
                            updateNotification()
                            httpServer?.bumpAndBroadcastControlPanel()
                        }
                    }
                }
            }
        }

        val ack = client.connect(secret, listener) ?: return false
        if (!running.get() || !ack.supportsInprocessUdp) {
            client.disconnect()
            return false
        }
        val entries = store.loadPairedClients().mapNotNull { c ->
            runCatching { ShellUdpClientEntry(c.x25519Bytes(), c.ed25519Bytes(), c.deviceName) }.getOrNull()
        }
        val startAck = client.startDirectUdp(
            port = settings.udpPort,
            maxBitrateKbps = budget.maxBitrateKbps,
            defaultBitrateKbps = budget.defaultBitrateKbps,
            lanFloorKbps = budget.lanFloorKbps,
            seed64 = seeds,
            hostName = settings.hostName,
            clients = entries,
        )
        if (startAck == null || !startAck.ok) {
            Log.w(TAG, "C2S_UDP_START failed: ${startAck?.error ?: "timeout"}; falling back to in-app UDP")
            client.disconnect()
            return false
        }
        val boundPort = startAck.value.toInt().takeIf { it > 0 } ?: settings.udpPort
        val committed = synchronized(udpPlaneLock) {
            if (!running.get()) {
                false
            } else {
                directUdpClient = client
                directUdpActive = true
                directUdpBoundPort = boundPort
                directUdpLastState = null
                true
            }
        }
        if (!committed) {
            runCatching { client.stopDirectUdp(1_000L) }
            runCatching { client.disconnect() }
            return false
        }
        turboAvailable = true
        turboSupportsInprocessUdp = true
        if (ack.dispW > 0 && ack.dispH > 0) {
            displayWidth = ack.dispW
            displayHeight = ack.dispH
        }
        if (ack.maxRefreshHz > 0) {
            turboMaxFps = ack.maxRefreshHz.coerceIn(60, 240)
        }
        turboHevcSupported = ack.supportsHevc
        screenOff = ack.physicalScreenOff
        locked = ack.locked
        lastError = ""
        Log.i(TAG, "Direct UID-2000 UDP host active on port=$boundPort (OLAF-immune)")
        return true
    }

    private fun stopDirectUdpOnWorker(timeoutMs: Long = 2_000L) {
        val c = synchronized(udpPlaneLock) {
            val prev = directUdpClient
            directUdpActive = false
            directUdpClient = null
            directUdpBoundPort = 0
            directUdpLastState = null
            prev
        }
        if (c != null) {
            c.stopDirectUdp(timeoutMs)
            c.disconnect()
        }
    }

    private fun stopDirectUdpBlockingForDestroy() {
        val c = synchronized(udpPlaneLock) {
            val prev = directUdpClient
            directUdpActive = false
            directUdpClient = null
            directUdpBoundPort = 0
            directUdpLastState = null
            prev
        }
        if (c != null) {
            // Avoid NetworkOnMainThreadException when onDestroy() runs on main looper.
            val t = Thread({
                runCatching { c.stopDirectUdp(1_500L) }
                runCatching { c.disconnect() }
            }, "fc-host-udp-stop").apply { isDaemon = true; start() }
            runCatching { t.join(1_800L) }
        }
    }

    private fun ensureUdpPlaneUpgradedIfAvailableOnWorker() {
        if (!running.get() || directUdpActive || peerConnected) return
        if (!turboAvailable || !turboSupportsInprocessUdp) return
        val seeds = runCatching { store.loadOrCreateUdpIdentitySeeds() }.getOrNull() ?: return
        val budget = queryWifiLinkBudgetSnapshot()
        activeWifiBudget = budget
        val prevPort = httpDelegate.getUdpPort()
        try {
            if (!tryActivateDirectUdpOnWorker(seeds, budget)) {
                runCatching { startInAppNativeHostLocked(seeds, budget) }
                return
            }
        } finally {
            seeds.fill(0)
        }
        val nextPort = httpDelegate.getUdpPort()
        val server = httpServer
        if (server != null && nextPort != prevPort) {
            nsdAdvertiser.start(
                HostNsdAdvertiser.AdvertiseConfig(
                    hostName = settings.hostName,
                    httpPort = server.boundPort,
                    udpPort = nextPort,
                    useTls = settings.useTls,
                    token = bearerToken,
                    tailscaleIp = currentTailscaleIp(),
                ),
            )
        }
    }

    private fun queryWifiLinkBudgetSnapshot(): WifiLinkBudget {
        val (isWifi, freqMhz, linkMbps) = queryActiveWifiLink()
        val budget = computeWifiLinkBudget(
            frequencyMhz = freqMhz,
            linkSpeedMbps = linkMbps,
            isWifi = isWifi,
        )
        Log.i(
            TAG,
            "Wi-Fi link budget: isWifi=$isWifi wifiFreq=${freqMhz}MHz txLink=${linkMbps}Mbps " +
                "defaultKbps=${budget.defaultBitrateKbps} maxKbps=${budget.maxBitrateKbps} floorKbps=${budget.lanFloorKbps}",
        )
        return budget
    }

    private fun refreshWifiLinkBudgetAndApplyNative(): WifiLinkBudget {
        val budget = queryWifiLinkBudgetSnapshot()
        activeWifiBudget = budget
        if (directUdpActive) {
            directUdpClient?.setDirectUdpLinkBudget(
                defaultBitrateKbps = budget.defaultBitrateKbps,
                maxBitrateKbps = budget.maxBitrateKbps,
                lanFloorKbps = budget.lanFloorKbps,
            )
        } else {
            val h = nativeHostHandle
            if (h != 0L) {
                ScreenHostNative.nativeHostSetMaxBitrateKbps(h, budget.maxBitrateKbps)
            }
        }
        return budget
    }

    private fun queryActiveWifiLink(): Triple<Boolean, Int, Int> {
        var wifiInfo: WifiInfo? = null
        var hasWifiTransport = false
        runCatching {
            val cm = applicationContext.getSystemService(ConnectivityManager::class.java)
            if (cm != null) {
                val activeCaps = cm.activeNetwork?.let { cm.getNetworkCapabilities(it) }
                if (activeCaps?.hasTransport(NetworkCapabilities.TRANSPORT_WIFI) == true) {
                    hasWifiTransport = true
                    if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
                        wifiInfo = activeCaps.transportInfo as? WifiInfo
                    }
                }
                if (wifiInfo == null) {
                    // When VPN (e.g. Tailscale) is activeNetwork, inspect allNetworks for underlying Wi-Fi.
                    @Suppress("DEPRECATION")
                    for (net in cm.allNetworks) {
                        val caps = cm.getNetworkCapabilities(net) ?: continue
                        if (!caps.hasTransport(NetworkCapabilities.TRANSPORT_WIFI)) continue
                        hasWifiTransport = true
                        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
                            val info = caps.transportInfo as? WifiInfo
                            if (info != null) {
                                wifiInfo = info
                                break
                            }
                        }
                    }
                }
            }
        }
        if (wifiInfo == null) {
            runCatching {
                val wm = applicationContext.getSystemService(Context.WIFI_SERVICE) as? WifiManager
                @Suppress("DEPRECATION")
                val fallback = wm?.connectionInfo
                if (fallback != null && (fallback.frequency > 0 || fallback.linkSpeed > 0)) {
                    wifiInfo = fallback
                    hasWifiTransport = true
                }
            }
        }
        val info = wifiInfo ?: return Triple(hasWifiTransport, 0, 0)
        val freq = runCatching { info.frequency }.getOrDefault(0)
        val txMbps = runCatching {
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q && info.txLinkSpeedMbps > 0) {
                info.txLinkSpeedMbps
            } else {
                info.linkSpeed
            }
        }.getOrDefault(0)
        return Triple(true, freq, txMbps)
    }

    private fun currentTailscaleIp(): String =
        HostNetworkAddresses.discoverIpv4Addresses().firstOrNull { it.kind == "tailscale" }?.ip.orEmpty()

    private fun maybeReprobeTurbo(timeoutMs: Int = 400, allowUpgrade: Boolean = false) {
        if (peerConnected) return
        val now = SystemClock.elapsedRealtime()
        val prev = lastTurboReprobeMs.get()
        if (now - prev < TURBO_REPROBE_COOLDOWN_MS) return
        if (!lastTurboReprobeMs.compareAndSet(prev, now)) return
        val wasTurbo = turboAvailable
        probeTurboStatus(timeoutMs = timeoutMs)
        if (allowUpgrade && !directUdpActive && turboAvailable && turboSupportsInprocessUdp &&
            !peerConnected && running.get()
        ) {
            runCatching {
                worker.execute {
                    ensureUdpPlaneUpgradedIfAvailableOnWorker()
                    publishUiState()
                    updateNotification()
                }
            }
        } else if (turboAvailable != wasTurbo) {
            publishUiState()
            updateNotification()
        }
    }

    private fun probeTurboStatus(timeoutMs: Int = 1_200) {
        val secret = store.loadShellIpcSecretBytes()
        if (secret == null) {
            turboAvailable = false
            turboSupportsInprocessUdp = false
            return
        }
        val ack = ShellDaemonClient().probe(secret, timeoutMs = timeoutMs)
        if (ack != null) {
            turboAvailable = true
            turboSupportsInprocessUdp = ack.supportsInprocessUdp
            if (ack.dispW > 0 && ack.dispH > 0) {
                displayWidth = ack.dispW
                displayHeight = ack.dispH
            }
            if (ack.maxRefreshHz > 0) {
                turboMaxFps = ack.maxRefreshHz.coerceIn(60, 240)
            }
            turboHevcSupported = ack.supportsHevc
            screenOff = ack.physicalScreenOff
            locked = ack.locked
        } else {
            turboAvailable = false
            turboSupportsInprocessUdp = false
        }
    }

    private fun handleNativeSessionState(state: Int, telemetry: NativeTelemetry) {
        when (state) {
            MdConstants.STATE_CONNECTED -> {
                // Cancel any pending IDLE reconnect-grace teardown so session-replace reconnects
                // reuse the warm VirtualDisplay + MediaCodec without a 500 ms rebuild stall.
                idleTeardownGen.incrementAndGet()
                peerConnected = true
                peerName = telemetry.peerName.ifBlank { "Mac" }
                peerIp = telemetry.peerIp
                lastSentAndroidStatePacked = -1
                acquireStreamingLocks()
                val alreadyActive = synchronized(backendLock) {
                    val cur = activeBackend
                    if (cur != null && cur.isActive) {
                        connectStartGen.incrementAndGet()
                        cur.reconfigure(lastStreamRequest)
                        val h = nativeHostHandle
                        if (h != 0L) {
                            ScreenHostNative.nativeHostSetActiveCodec(h, cur.activeCodec)
                            ScreenHostNative.nativeHostSetVideoActive(h, true)
                        }
                        pendingIdrRequested.set(false)
                        cur.requestKeyframe()
                        true
                    } else {
                        false
                    }
                }
                if (!alreadyActive) {
                    // Wait up to 35 ms for MD_CTRL_STREAM_CONFIG before starting capture so we
                    // configure MediaCodec once with the viewer's exact FPS/bitrate/codec.
                    val startGen = connectStartGen.incrementAndGet()
                    mainHandler.postDelayed(
                        {
                            if (connectStartGen.get() == startGen && peerConnected && running.get()) {
                                worker.execute {
                                    if (connectStartGen.get() == startGen && peerConnected && running.get()) {
                                        startCaptureBackendLocked(lastStreamRequest)
                                    }
                                }
                            }
                        },
                        INITIAL_STREAM_CONFIG_WAIT_MS,
                    )
                }
                emitAndroidStateToPeer(force = true)
                publishUiState()
                updateNotification()
                httpServer?.bumpAndBroadcastControlPanel()
            }
            MdConstants.STATE_IDLE -> {
                // Brief 150 ms grace window so MD_STATE_IDLE -> MD_STATE_CONNECTED session replace
                // does not tear down VirtualDisplay/MediaCodec, while genuine idle stops cleanly.
                connectStartGen.incrementAndGet()
                val gen = idleTeardownGen.incrementAndGet()
                mainHandler.postDelayed(
                    {
                        if (idleTeardownGen.get() == gen && running.get()) {
                            worker.execute {
                                if (idleTeardownGen.get() == gen) {
                                    peerConnected = false
                                    peerName = ""
                                    peerIp = ""
                                    synchronized(backendLock) {
                                        stopCaptureBackendLocked()
                                    }
                                    publishUiState()
                                    updateNotification()
                                    httpServer?.bumpAndBroadcastControlPanel()
                                }
                            }
                        }
                    },
                    IDLE_RECONNECT_GRACE_MS,
                )
            }
            MdConstants.STATE_DISCONNECTED -> {
                idleTeardownGen.incrementAndGet()
                connectStartGen.incrementAndGet()
                peerConnected = false
                peerName = ""
                peerIp = ""
                synchronized(backendLock) {
                    stopCaptureBackendLocked()
                }
                publishUiState()
                updateNotification()
                httpServer?.bumpAndBroadcastControlPanel()
            }
            else -> {
                publishUiState()
            }
        }
    }

    private fun startCaptureBackendLocked(request: HostStreamRequest) {
        synchronized(backendLock) {
            val budget = refreshWifiLinkBudgetAndApplyNative()
            val clampedKbps = resolveInitialBitrateKbps(request.bitrateBps / 1000, budget)
            val effectiveRequest = request.copy(bitrateBps = clampedKbps * 1000)

            if (activeBackend?.isActive == true) {
                lastForwardedBitrateBps.set(effectiveRequest.bitrateBps)
                activeBackend?.reconfigure(effectiveRequest)
                if (pendingIdrRequested.getAndSet(false)) {
                    activeBackend?.requestKeyframe()
                }
                return
            }
            val h = nativeHostHandle
            // Mark video active + codec BEFORE starting capture so frame 0 IDR is never dropped.
            if (h != 0L) {
                ScreenHostNative.nativeHostSetActiveCodec(h, effectiveRequest.codec)
                ScreenHostNative.nativeHostSetVideoActive(h, true)
            }

            // Prefer Turbo Mode (127.0.0.1:47919) first.
            val turbo = turboBackend
            if (turbo != null && store.loadShellIpcSecretBytes() != null) {
                if (turbo.start(effectiveRequest, backendCallbacks)) {
                    activeBackend = turbo
                    turboAvailable = true
                    lastForwardedBitrateBps.set(effectiveRequest.bitrateBps)
                    displayWidth = turbo.displayWidth
                    displayHeight = turbo.displayHeight
                    screenOff = turbo.isScreenOff
                    locked = turbo.isLocked
                    lastError = ""
                    if (!turbo.isScreenOn && !turbo.isScreenOff) {
                        wakeDisplay()
                    }
                    if (peerConnected) acquireStreamingLocks()
                    if (h != 0L) {
                        ScreenHostNative.nativeHostSetActiveCodec(h, turbo.activeCodec)
                        ScreenHostNative.nativeHostSetVideoActive(h, true)
                    }
                    if (pendingIdrRequested.getAndSet(false)) {
                        turbo.requestKeyframe()
                    }
                    emitAndroidStateToPeer(force = true)
                    publishUiState()
                    updateNotification()
                    return
                } else {
                    turboAvailable = false
                }
            }

            // Automatic fallback to Tier 2 Pure App Mode (MediaProjection + AccessibilityService).
            val tier2 = tier2Backend
            if (tier2 != null && tier2.start(effectiveRequest, backendCallbacks)) {
                activeBackend = tier2
                lastForwardedBitrateBps.set(effectiveRequest.bitrateBps)
                displayWidth = tier2.displayWidth
                displayHeight = tier2.displayHeight
                screenOff = false
                locked = tier2.isLocked
                lastError = ""
                val pm = getSystemService(PowerManager::class.java)
                if (pm != null && !pm.isInteractive) {
                    wakeDisplay()
                }
                if (peerConnected) acquireStreamingLocks()
                if (h != 0L) {
                    ScreenHostNative.nativeHostSetActiveCodec(h, tier2.activeCodec)
                    ScreenHostNative.nativeHostSetVideoActive(h, true)
                }
                if (pendingIdrRequested.getAndSet(false)) {
                    tier2.requestKeyframe()
                }
                emitAndroidStateToPeer(force = true)
                publishUiState()
                updateNotification()
                return
            }

            if (h != 0L) {
                ScreenHostNative.nativeHostSetVideoActive(h, false)
            }
            lastError = "Screen capture permission required"
            publishUiState()
        }
    }

    private fun stopCaptureBackendLocked() {
        synchronized(backendLock) {
            pendingIdrRequested.set(false)
            pendingBitrateBps.set(0)
            lastForwardedBitrateBps.set(0)
            inputCoalescer.clear()
            val cur = activeBackend
            activeBackend = null
            cur?.stop()
            screenOff = false
            val h = nativeHostHandle
            if (h != 0L) {
                ScreenHostNative.nativeHostSetVideoActive(h, false)
            }
            if (mediaProjectionFgsActive.get()) {
                setMediaProjectionFgs(false)
            }
            releaseStreamingLocks()
        }
    }

    private fun acquireBootstrapWakeLock(timeoutMs: Long = BOOTSTRAP_WAKE_LOCK_MS) {
        synchronized(streamLocksGuard) {
            if (cpuWakeLock?.isHeld == true) return
            val pm = getSystemService(PowerManager::class.java) ?: return
            val wl = bootstrapWakeLock ?: runCatching {
                pm.newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, "fastcontrol:host_bootstrap").apply {
                    setReferenceCounted(false)
                }
            }.getOrNull()?.also { bootstrapWakeLock = it } ?: return
            runCatching { wl.acquire(timeoutMs) }
        }
    }

    private fun acquireStreamingLocks() {
        synchronized(streamLocksGuard) {
            if (wifiLock == null) {
                val wm = applicationContext.getSystemService(Context.WIFI_SERVICE) as? WifiManager
                if (wm != null) {
                    val mode = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
                        WifiManager.WIFI_MODE_FULL_LOW_LATENCY
                    } else {
                        @Suppress("DEPRECATION")
                        WifiManager.WIFI_MODE_FULL_HIGH_PERF
                    }
                    runCatching {
                        wm.createWifiLock(mode, "fastcontrol:host_wifi").apply {
                            setReferenceCounted(false)
                            acquire()
                        }
                    }.onSuccess { wifiLock = it }
                }
            }
            if (cpuWakeLock == null) {
                val pm = getSystemService(PowerManager::class.java)
                if (pm != null) {
                    runCatching {
                        pm.newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, "fastcontrol:host_stream").apply {
                            setReferenceCounted(false)
                            acquire(CPU_WAKE_LOCK_MS)
                        }
                    }.onSuccess { cpuWakeLock = it }
                }
            } else {
                runCatching { cpuWakeLock?.acquire(CPU_WAKE_LOCK_MS) }
            }
            bootstrapWakeLock?.let { lock ->
                runCatching { if (lock.isHeld) lock.release() }
            }
            bootstrapWakeLock = null
        }
        mainHandler.removeCallbacks(wakeLockRenewRunnable)
        mainHandler.postDelayed(wakeLockRenewRunnable, CPU_WAKE_LOCK_RENEW_MS)
    }

    private fun releaseStreamingLocks() {
        mainHandler.removeCallbacks(wakeLockRenewRunnable)
        synchronized(streamLocksGuard) {
            wifiLock?.let { lock ->
                runCatching { if (lock.isHeld) lock.release() }
            }
            wifiLock = null
            cpuWakeLock?.let { lock ->
                runCatching { if (lock.isHeld) lock.release() }
            }
            cpuWakeLock = null
            bootstrapWakeLock?.let { lock ->
                runCatching { if (lock.isHeld) lock.release() }
            }
            bootstrapWakeLock = null
        }
    }

    private fun emitAndroidStateToPeer(force: Boolean) {
        val h = nativeHostHandle
        if (h == 0L || !peerConnected) return
        val mode = currentCaptureMode()
        val isLocked = activeBackend?.isLocked ?: isKeyguardLockedNow()
        locked = isLocked
        val packed = ((if (screenOff) 1 else 0) shl 16) or ((mode.wireCode and 0xFF) shl 8) or (if (isLocked) 1 else 0)
        if (!force && packed == lastSentAndroidStatePacked) return
        lastSentAndroidStatePacked = packed
        ScreenHostNative.nativeHostSendAndroidState(h, screenOff, mode.wireCode, isLocked)
    }

    private fun currentCaptureMode(): HostCaptureMode {
        val cur = activeBackend
        if (cur != null) return cur.mode
        return if (turboAvailable) HostCaptureMode.TURBO else HostCaptureMode.TIER2
    }

    private fun handleBootstrapRequest(body: JSONObject): HostHttpActionResult {
        acquireBootstrapWakeLock()
        if (!directUdpActive && nativeHostHandle == 0L) {
            return HostHttpActionResult(503, JSONObject().put("available", false).put("error", "host not running"))
        }
        val xpkB64 = body.optString("clientX25519Pk", "").trim()
        val epkB64 = body.optString("clientEd25519Pk", "").trim()
        val devName = body.optString("deviceName", "Mac").trim().ifEmpty { "Mac" }.take(60)
        val xpk = runCatching { Base64.getUrlDecoder().decode(xpkB64) }.getOrNull()
        val epk = runCatching { Base64.getUrlDecoder().decode(epkB64) }.getOrNull()
        if (xpk == null || xpk.size != 32 || epk == null || epk.size != 32) {
            return HostHttpActionResult(400, JSONObject().put("available", false).put("error", "invalid client keys"))
        }
        val seqFloor = if (directUdpActive) {
            val ack = directUdpClient?.upsertDirectUdpClient(xpk, epk, devName)
            if (ack == null || !ack.ok) {
                val errMsg = ack?.error?.ifBlank { "direct udp register failed" } ?: "direct udp register failed"
                return HostHttpActionResult(500, JSONObject().put("available", false).put("error", errMsg))
            }
            ack.value.coerceAtLeast(0L)
        } else {
            val h = nativeHostHandle
            if (h == 0L) {
                return HostHttpActionResult(503, JSONObject().put("available", false).put("error", "host not running"))
            }
            val rc = ScreenHostNative.nativeHostRegisterDevice(h, xpk, epk, devName)
            if (rc < 0L) {
                return HostHttpActionResult(500, JSONObject().put("available", false).put("error", "register failed ($rc)"))
            }
            rc
        }
        store.upsertPairedClient(
            PairedHostClient(
                clientX25519PkB64 = xpkB64,
                clientEd25519PkB64 = epkB64,
                deviceName = devName,
                handshakeSeqFloor = seqFloor,
            ),
        )
        publishUiState()
        if (!directUdpActive && !turboAvailable) {
            maybeReprobeTurbo(allowUpgrade = false)
        }

        val eps = JSONArray()
        for (ep in httpDelegate.getUdpEndpoints()) {
            eps.put(
                JSONObject()
                    .put("host", ep.host)
                    .put("port", ep.port)
                    .put("kind", ep.kind),
            )
        }
        val canRecord = turboAvailable || mediaProjectionGrant != null
        val canControl = turboAvailable || isAccessibilityEnabled(this)
        val maxFps = if (turboAvailable) turboMaxFps else 60
        val codecStr = if (turboAvailable && turboHevcSupported) "hevc" else "h264"

        val resp = JSONObject()
            .put("available", true)
            .put("udpPort", httpDelegate.getUdpPort())
            .put("hostX25519Pk", hostX25519PkB64)
            .put("hostEd25519Pk", hostEd25519PkB64)
            .put("hostName", settings.hostName)
            .put("platform", "android")
            .put(
                "capabilities",
                JSONObject()
                    .put("freefall", false)
                    .put("speech", false)
                    .put("voice", false)
                    .put("clipboard", true)
                    .put("gui", false),
            )
            .put("endpoints", eps)
            .put("codec", codecStr)
            .put("displayWidth", displayWidth)
            .put("displayHeight", displayHeight)
            .put("maxFps", maxFps)
            .put(
                "permissions",
                JSONObject()
                    .put("screenRecording", canRecord)
                    .put("accessibility", canControl),
            )
            .put("handshakeSeqFloor", seqFloor)
            .put("registered", true)
        return HostHttpActionResult(200, resp)
    }

    private fun buildControlPanelJson(rev: Long): JSONObject {
        if (!directUdpActive) {
            maybeReprobeTurbo(allowUpgrade = true)
        }
        val directState = if (directUdpActive) directUdpLastState else null
        val metricsObj: Any = if (directUdpActive && peerConnected && directState != null) {
            JSONObject()
                .put("fps", directState.fpsX10 / 10.0)
                .put("rttMs", directState.rttUs / 1000.0)
                .put("captureEncodeMs", 0.0)
                .put("bitrateKbps", directState.bitrateKbps)
                .put("width", if (directState.width > 0) directState.width else displayWidth)
                .put("height", if (directState.height > 0) directState.height else displayHeight)
                .put("codec", if (directState.codec == MdConstants.CODEC_HEVC) "hevc" else "h264")
                .put("path", "lan")
                .put("peerIp", directState.peerIp)
        } else {
            val h = nativeHostHandle
            val tel = if (h != 0L && peerConnected) ScreenHostNative.nativeHostGetTelemetry(h) else null
            if (tel != null && peerConnected) {
                JSONObject()
                    .put("fps", tel.fpsX10 / 10.0)
                    .put("rttMs", tel.rttUs / 1000.0)
                    .put("captureEncodeMs", tel.captureEncodeUs / 1000.0)
                    .put("bitrateKbps", tel.bitrateKbps)
                    .put("width", if (tel.videoWidth > 0) tel.videoWidth else displayWidth)
                    .put("height", if (tel.videoHeight > 0) tel.videoHeight else displayHeight)
                    .put("codec", if (tel.codec == MdConstants.CODEC_HEVC) "hevc" else "h264")
                    .put("path", pathKindString(tel.activePath))
                    .put("peerIp", tel.peerIp)
            } else {
                JSONObject.NULL
            }
        }
        val isStreamingNow = if (directUdpActive) {
            peerConnected && (directState?.streaming == true)
        } else {
            peerConnected && activeBackend?.isActive == true
        }

        val canRecord = turboAvailable || mediaProjectionGrant != null
        val canControl = turboAvailable || isAccessibilityEnabled(this)

        return JSONObject()
            .put("t", "controlPanel")
            .put("rev", rev)
            .put("host", settings.hostName)
            .put("platform", "android")
            .put("urls", JSONArray(httpDelegate.getReachableUrls()))
            .put("capabilities", HostHttpServer.androidCapabilitiesJson(includeSpeech = true))
            .put(
                "screen",
                JSONObject()
                    .put("available", true)
                    .put("udpPort", httpDelegate.getUdpPort())
                    .put("streaming", isStreamingNow)
                    .put("captureMode", currentCaptureMode().jsonValue)
                    .put("screenOff", screenOff)
                    .put(
                        "permissions",
                        JSONObject()
                            .put("screenRecording", canRecord)
                            .put("accessibility", canControl),
                    )
                    .put("metrics", metricsObj),
            )
            .put(
                "settings",
                JSONObject()
                    .put("autoSyncClipboard", settings.autoSyncClipboard)
                    .put("cursorHighlightGlow", false)
                    .put("mouseMode", "direct")
                    .put("sttProvider", "android")
                    .put("freefallProvider", ""),
            )
            .put(
                "speech",
                JSONObject()
                    .put("available", false)
                    .put("engines", JSONArray())
                    .put("installable", false)
                    .put("installing", false)
                    .put("progress", 0)
                    .put("error", "")
                    .put("formats", JSONArray()),
            )
            .put(
                "freefall",
                JSONObject()
                    .put("available", false)
                    .put("provider", "")
                    .put("running", false)
                    .put("state", "idle")
                    .put("detail", "Unavailable")
                    .put("providers", JSONArray()),
            )
            .put(
                "agents",
                JSONObject()
                    .put("runningTotal", 0)
                    .put(
                        "providers",
                        JSONObject()
                            .put("codex", JSONObject().put("available", false).put("running", 0))
                            .put("claude", JSONObject().put("available", false).put("running", 0))
                            .put("antigravity", JSONObject().put("available", false).put("running", 0))
                            .put("grok", JSONObject().put("available", false).put("signedIn", false).put("running", 0)),
                    )
                    .put("activeSessions", JSONArray()),
            )
            .put("recoveryPeers", JSONArray())
            .put("quotas", JSONObject())
    }

    private fun handleMacro(macroKind: Int) {
        val backend = activeBackend ?: return
        when (macroKind) {
            1, 14 -> { // ENTER
                backend.injectKey(0x24, true, 0)
                backend.injectKey(0x24, false, 0)
            }
            2 -> backend.performAction(ShellIpcWire.ACTION_BACK, 0)
            9 -> { // Copy
                backend.injectKey(0x08, true, MdConstants.MOD_CTRL)
                backend.injectKey(0x08, false, MdConstants.MOD_CTRL)
            }
            10 -> { // Paste
                backend.injectKey(0x09, true, MdConstants.MOD_CTRL)
                backend.injectKey(0x09, false, MdConstants.MOD_CTRL)
            }
            11 -> { // Undo
                backend.injectKey(0x06, true, MdConstants.MOD_CTRL)
                backend.injectKey(0x06, false, MdConstants.MOD_CTRL)
            }
        }
    }

    private fun performAndroidActionInternal(actionId: Int, arg: Int): Boolean {
        if (actionId == ShellIpcWire.ACTION_SCREEN_OFF && !settings.allowScreenOff) {
            return false
        }
        val ok = if (directUdpActive) {
            val c = directUdpClient
            if (c != null && c.isConnected) {
                if (actionId == ShellIpcWire.ACTION_SCREEN_OFF) {
                    val targetOff = when (arg) {
                        0 -> false
                        1 -> true
                        else -> !screenOff
                    }
                    c.setScreenOff(targetOff)
                } else {
                    c.sendAction(actionId, arg)
                }
            } else {
                false
            }
        } else {
            val active = activeBackend
            when {
                active != null -> active.performAction(actionId, arg)
                turboAvailable -> turboBackend?.performAction(actionId, arg) == true
                else -> tier2Backend?.performAction(actionId, arg) == true
            }
        }
        if (actionId == ShellIpcWire.ACTION_SCREEN_OFF && ok && !directUdpActive) {
            screenOff = activeBackend?.isScreenOff ?: turboBackend?.isScreenOff ?: false
        }
        emitAndroidStateToPeer(force = false)
        publishUiState()
        httpServer?.bumpAndBroadcastControlPanel()
        return ok
    }

    private fun wakeDisplay() {
        if (directUdpActive) {
            if (directUdpClient?.sendAction(ShellIpcWire.ACTION_WAKE, 0) == true) return
        }
        val active = activeBackend
        if (active != null && active.mode == HostCaptureMode.TURBO) {
            active.performAction(ShellIpcWire.ACTION_WAKE, 0)
            return
        }
        if (turboAvailable) {
            if (turboBackend?.performAction(ShellIpcWire.ACTION_WAKE, 0) == true) return
        }
        @Suppress("DEPRECATION")
        runCatching {
            val pm = getSystemService(PowerManager::class.java) ?: return@runCatching
            val wl = pm.newWakeLock(
                PowerManager.SCREEN_BRIGHT_WAKE_LOCK or PowerManager.ACQUIRE_CAUSES_WAKEUP,
                "fastcontrol:host_wake",
            )
            wl.acquire(1_500L)
            mainHandler.postDelayed({ runCatching { if (wl.isHeld) wl.release() } }, 1_500L)
        }
    }

    private fun readClipboardText(): String? {
        activeBackend?.getClipboardText()?.let { return it }
        if (turboAvailable) {
            turboBackend?.getClipboardText()?.let { return it }
        }
        return tier2Backend?.getClipboardText()
    }

    private fun applyIncomingClipboardText(text: String, paste: Boolean): Boolean {
        lastClipboardSentText = text
        lastClipboardSentAtMs.set(SystemClock.elapsedRealtime())
        if (directUdpActive) {
            if (directUdpClient?.setClipboardText(text, paste) == true) return true
        }
        val active = activeBackend
        if (active != null && active.setClipboardText(text, paste)) return true
        if (turboAvailable && turboBackend?.setClipboardText(text, paste) == true) return true
        return tier2Backend?.setClipboardText(text, paste) == true
    }

    private fun applyIncomingClipboardImage(bytes: ByteArray, mimeType: String, paste: Boolean): Boolean {
        return try {
            val ext = if (mimeType == "image/png") "png" else "jpg"
            val dir = File(cacheDir, "host_clipboard").apply { mkdirs() }
            val file = File(dir, "clip_${System.currentTimeMillis()}.$ext")
            FileOutputStream(file).use { it.write(bytes) }
            pruneOldClipboardImages(dir, keepCount = 4)
            val uri = FileProvider.getUriForFile(this, "$packageName.clipboard", file)
            mainHandler.post {
                runCatching {
                    val cm = getSystemService(ClipboardManager::class.java)
                    cm?.setPrimaryClip(ClipData.newUri(contentResolver, "FastControl Image", uri))
                    if (paste) {
                        if (directUdpActive) {
                            val mapped = MacKeycodeToAndroid.map(0x09, MdConstants.MOD_CTRL)
                            if (mapped != null) {
                                worker.execute {
                                    directUdpClient?.sendKey(ShellIpcWire.KEY_DOWN, mapped.keyCode, mapped.metaState)
                                    directUdpClient?.sendKey(ShellIpcWire.KEY_UP, mapped.keyCode, mapped.metaState)
                                }
                            }
                        } else {
                            activeBackend?.injectKey(0x09, true, MdConstants.MOD_CTRL)
                            activeBackend?.injectKey(0x09, false, MdConstants.MOD_CTRL)
                        }
                    }
                }
            }
            true
        } catch (ex: Throwable) {
            Log.w(TAG, "Clipboard image write failed: ${ex.message}")
            false
        }
    }

    private fun pruneOldClipboardImages(dir: File, keepCount: Int) {
        val files = dir.listFiles { f -> f.isFile && f.name.startsWith("clip_") } ?: return
        if (files.size <= keepCount) return
        files.sortedByDescending { it.lastModified() }
            .drop(keepCount)
            .forEach { runCatching { it.delete() } }
    }

    private fun recordVideoPerf(handle: Long, frameLen: Int, width: Int, height: Int) {
        val now = SystemClock.elapsedRealtime()
        if (fpsWindowStartMs.get() == 0L) {
            fpsWindowStartMs.set(now)
            fpsWindowFrames = 1
            fpsWindowBytes = frameLen.toLong()
            return
        }
        fpsWindowFrames++
        fpsWindowBytes += frameLen.toLong()
        val elapsedMs = now - fpsWindowStartMs.get()
        if (elapsedMs >= 1_000L) {
            val fpsX10 = ((fpsWindowFrames * 10_000L) / elapsedMs).toInt()
            val bitrateKbps = ((fpsWindowBytes * 8L) / elapsedMs).toInt()
            ScreenHostNative.nativeHostUpdatePerf(handle, 0, fpsX10, bitrateKbps, width, height)
            fpsWindowStartMs.set(now)
            fpsWindowFrames = 0
            fpsWindowBytes = 0L
        }
    }

    private fun consumeMediaProjectionGrant(): Pair<Int, Intent>? {
        val grant = mediaProjectionGrant ?: return null
        if (Build.VERSION.SDK_INT >= 34) {
            mediaProjectionGrant = null
            publishUiState()
        }
        return grant
    }

    private fun invalidateMediaProjectionGrant() {
        if (mediaProjectionGrant != null) {
            mediaProjectionGrant = null
        }
        publishUiState()
    }

    private fun setMediaProjectionFgs(active: Boolean): Boolean {
        if (mediaProjectionFgsActive.get() == active) return true
        val ok = if (Looper.myLooper() == Looper.getMainLooper()) {
            promoteForeground(includeMediaProjection = active)
        } else {
            val result = AtomicBoolean(false)
            val latch = java.util.concurrent.CountDownLatch(1)
            mainHandler.post {
                try {
                    result.set(promoteForeground(includeMediaProjection = active))
                } finally {
                    latch.countDown()
                }
            }
            runCatching { latch.await(1_500L, java.util.concurrent.TimeUnit.MILLISECONDS) }
            result.get()
        }
        mediaProjectionFgsActive.set(active && ok)
        return ok
    }

    private fun promoteForeground(includeMediaProjection: Boolean): Boolean {
        val notif = buildNotification()
        val ok = runCatching {
            if (Build.VERSION.SDK_INT >= 34) {
                val type = if (includeMediaProjection) {
                    ServiceInfo.FOREGROUND_SERVICE_TYPE_SPECIAL_USE or ServiceInfo.FOREGROUND_SERVICE_TYPE_MEDIA_PROJECTION
                } else {
                    ServiceInfo.FOREGROUND_SERVICE_TYPE_SPECIAL_USE
                }
                startForeground(FG_NOTIFICATION_ID, notif, type)
            } else if (Build.VERSION.SDK_INT >= 29 && includeMediaProjection) {
                startForeground(FG_NOTIFICATION_ID, notif, ServiceInfo.FOREGROUND_SERVICE_TYPE_MEDIA_PROJECTION)
            } else {
                startForeground(FG_NOTIFICATION_ID, notif)
            }
            true
        }.getOrElse { ex ->
            Log.w(TAG, "startForeground(mediaProjection=$includeMediaProjection) failed: ${ex.message}")
            if (includeMediaProjection) {
                mediaProjectionGrant = null
                mediaProjectionFgsActive.set(false)
                runCatching {
                    if (Build.VERSION.SDK_INT >= 34) {
                        startForeground(FG_NOTIFICATION_ID, notif, ServiceInfo.FOREGROUND_SERVICE_TYPE_SPECIAL_USE)
                    } else {
                        startForeground(FG_NOTIFICATION_ID, notif)
                    }
                }
                publishUiState()
            }
            false
        }
        return ok
    }

    private fun ensureNotificationChannel() {
        if (Build.VERSION.SDK_INT < 26) return
        val nm = getSystemService(NotificationManager::class.java) ?: return
        if (nm.getNotificationChannel(CHANNEL_ID) == null) {
            val ch = NotificationChannel(CHANNEL_ID, "Host Mode", NotificationManager.IMPORTANCE_LOW).apply {
                description = "Keeps FastControl reachable from your Mac"
                setShowBadge(false)
            }
            nm.createNotificationChannel(ch)
        }
        if (nm.getNotificationChannel(PAIR_CHANNEL_ID) == null) {
            val pairCh = NotificationChannel(
                PAIR_CHANNEL_ID,
                "Wireless Turbo Pairing",
                NotificationManager.IMPORTANCE_HIGH,
            ).apply {
                description = "Enter the 6-digit Wireless Debugging pairing code without leaving Settings"
                setShowBadge(false)
            }
            nm.createNotificationChannel(pairCh)
        }
    }

    private fun postWirelessPairingNotification(statusText: String) {
        mainHandler.post {
            runCatching {
                val nm = getSystemService(NotificationManager::class.java) ?: return@runCatching
                val replyIntent = Intent(this, WirelessAdbPairReceiver::class.java).apply {
                    action = WirelessAdbPairReceiver.ACTION_REPLY_PAIR_CODE
                }
                val replyFlags = if (Build.VERSION.SDK_INT >= 31) {
                    PendingIntent.FLAG_UPDATE_CURRENT or PendingIntent.FLAG_MUTABLE
                } else {
                    PendingIntent.FLAG_UPDATE_CURRENT
                }
                val replyPi = PendingIntent.getBroadcast(this, 142, replyIntent, replyFlags)
                val remoteInput = RemoteInput.Builder(WirelessAdbPairReceiver.KEY_PAIR_CODE)
                    .setLabel(if (wirelessPairPort > 0) "6-Digit Code (Port $wirelessPairPort)" else "6-Digit Code Or Code:Port")
                    .build()
                val replyAction = NotificationCompat.Action.Builder(
                    R.drawable.ic_stat_relay,
                    "Enter Pairing Code",
                    replyPi,
                ).addRemoteInput(remoteInput).build()

                val cancelIntent = Intent(this, WirelessAdbPairReceiver::class.java).apply {
                    action = WirelessAdbPairReceiver.ACTION_CANCEL_PAIR
                }
                val cancelPi = PendingIntent.getBroadcast(
                    this,
                    143,
                    cancelIntent,
                    PendingIntent.FLAG_UPDATE_CURRENT or PendingIntent.FLAG_IMMUTABLE,
                )
                val notif = NotificationCompat.Builder(this, PAIR_CHANNEL_ID)
                    .setSmallIcon(R.drawable.ic_stat_relay)
                    .setContentTitle("Pair Wireless Turbo")
                    .setContentText(statusText)
                    .setOngoing(true)
                    .setOnlyAlertOnce(true)
                    .setPriority(NotificationCompat.PRIORITY_HIGH)
                    .addAction(replyAction)
                    .addAction(0, "Cancel", cancelPi)
                    .build()
                nm.notify(PAIR_NOTIFICATION_ID, notif)
            }
        }
    }

    private fun cancelWirelessPairingNotification() {
        mainHandler.post {
            runCatching {
                getSystemService(NotificationManager::class.java)?.cancel(PAIR_NOTIFICATION_ID)
            }
        }
    }

    internal fun beginWirelessPairingInternal() {
        synchronized(wirelessPairLock) {
            runCatching { wirelessPairWatcher?.close() }
            wirelessPairWatcher = null
            wirelessPairPort = 0
            wirelessPairListening = true
            wirelessPairStatus = "Open Developer Options > Wireless Debugging > Pair With Code"
            wirelessPairWatcher = LocalAdbDiscovery.watchPairingPort(this) { port ->
                wirelessPairPort = port
                wirelessPairStatus = "Found Pairing Port $port. Enter 6-Digit Code."
                postWirelessPairingNotification("Pairing Port $port Ready. Tap Enter Pairing Code.")
                publishUiState()
            }
        }
        postWirelessPairingNotification("Tap Pair Device With Pairing Code, Then Enter The 6 Digits Here.")
        publishUiState()
    }

    internal fun cancelWirelessPairingInternal() {
        synchronized(wirelessPairLock) {
            runCatching { wirelessPairWatcher?.close() }
            wirelessPairWatcher = null
            wirelessPairListening = false
            wirelessPairPort = 0
            wirelessPairStatus = ""
        }
        cancelWirelessPairingNotification()
        publishUiState()
    }

    internal fun submitWirelessPairCodeInternal(rawInput: String) {
        if (turboStarting) return
        turboStarting = true
        wirelessPairStatus = "Pairing Wireless Debugging..."
        lastError = ""
        postWirelessPairingNotification("Pairing Wireless Debugging...")
        publishUiState()

        runCatching {
            adbBootstrapExecutor.execute {
                try {
                    var port = wirelessPairPort
                    val parsedInitial = LocalTurboBootstrapper.parsePairingInput(rawInput, port)
                    val (code, resolvedPort) = if (parsedInitial != null) {
                        parsedInitial
                    } else {
                        val digits = rawInput.filter { it.isDigit() }
                        if (digits.length != 6) {
                            wirelessPairStatus = "Enter A 6-Digit Pairing Code (Or Code:Port)."
                            lastError = wirelessPairStatus
                            postWirelessPairingNotification(wirelessPairStatus)
                            return@execute
                        }
                        port = LocalAdbDiscovery.discoverLocalPort(this, AdbProtocol.SERVICE_TYPE_PAIRING, 3_500L) ?: 0
                        if (port !in 1..65535) {
                            wirelessPairStatus = "Pairing Port Not Found. Keep The Pairing Dialog Open Or Enter Code:Port."
                            lastError = wirelessPairStatus
                            postWirelessPairingNotification(wirelessPairStatus)
                            return@execute
                        }
                        wirelessPairPort = port
                        digits to port
                    }

                    val pairResult = LocalTurboBootstrapper.pairWirelessDebugging(this, code, resolvedPort)
                    if (!pairResult.ok) {
                        wirelessPairStatus = pairResult.message
                        lastError = pairResult.message
                        postWirelessPairingNotification(pairResult.message)
                        return@execute
                    }

                    // Pairing succeeded! Stop pairing watcher and immediately launch UID-2000 Turbo Mode.
                    synchronized(wirelessPairLock) {
                        runCatching { wirelessPairWatcher?.close() }
                        wirelessPairWatcher = null
                        wirelessPairListening = false
                        wirelessPairPort = 0
                        wirelessPairStatus = "Paired. Starting Turbo Mode..."
                    }
                    postWirelessPairingNotification("Paired. Starting Turbo Mode...")
                    publishUiState()

                    val bootResult = LocalTurboBootstrapper.startTurboViaLocalAdb(this, allowAutoToggleWifiAdb = true)
                    if (bootResult.ok) {
                        store.invalidateShellSecretCache()
                        cancelWirelessPairingNotification()
                        wirelessPairStatus = ""
                        lastError = ""
                        worker.execute {
                            probeTurboStatus()
                            ensureUdpPlaneUpgradedIfAvailableOnWorker()
                            publishUiState()
                            updateNotification()
                            httpServer?.bumpAndBroadcastControlPanel()
                        }
                    } else {
                        wirelessPairStatus = ""
                        lastError = bootResult.message
                        cancelWirelessPairingNotification()
                    }
                } finally {
                    turboStarting = false
                    publishUiState()
                }
            }
        }.onFailure {
            turboStarting = false
            publishUiState()
        }
    }

    private fun maybeAutoArmTurboOnWifiReady() {
        if (!running.get() || turboAvailable || turboStarting) return
        if (!runCatching { adbKeyStore.isPaired() }.getOrDefault(false)) return
        val canToggle = LocalTurboBootstrapper.hasWriteSecureSettings(this) ||
            LocalTurboBootstrapper.isWirelessDebuggingEnabled(this)
        if (!canToggle) return
        val hasLanIp = HostNetworkAddresses.discoverIpv4Addresses().any { it.kind == "lan" }
        if (!hasLanIp) return
        val now = SystemClock.elapsedRealtime()
        val prev = lastAutoBootAttemptMs.get()
        if (prev != 0L && now - prev < 20_000L) return
        if (autoBootAttempts.get() >= 2) return
        if (!lastAutoBootAttemptMs.compareAndSet(prev, now)) return
        autoBootAttempts.incrementAndGet()
        startTurboViaWirelessAdbInternal(autoFromBoot = true)
    }

    internal fun startTurboViaWirelessAdbInternal(autoFromBoot: Boolean = false) {
        if (turboStarting || turboAvailable) return
        turboStarting = true
        if (!autoFromBoot) {
            lastError = ""
        }
        publishUiState()

        runCatching {
            adbBootstrapExecutor.execute {
                try {
                    val result = LocalTurboBootstrapper.startTurboViaLocalAdb(
                        context = this,
                        allowAutoToggleWifiAdb = true,
                    )
                    if (result.ok) {
                        store.invalidateShellSecretCache()
                        lastError = ""
                        worker.execute {
                            probeTurboStatus()
                            ensureUdpPlaneUpgradedIfAvailableOnWorker()
                            publishUiState()
                            updateNotification()
                            httpServer?.bumpAndBroadcastControlPanel()
                        }
                    } else if (!autoFromBoot) {
                        lastError = result.message
                    } else {
                        Log.i(TAG, "Auto-start Turbo on boot deferred: ${result.message}")
                    }
                } finally {
                    turboStarting = false
                    publishUiState()
                }
            }
        }.onFailure {
            turboStarting = false
            publishUiState()
        }
    }

    private fun buildNotification(): Notification {
        val openIntent = Intent(this, MainActivity::class.java).apply {
            action = Intent.ACTION_VIEW
            data = android.net.Uri.parse("fastcontrol://host")
            addFlags(Intent.FLAG_ACTIVITY_SINGLE_TOP or Intent.FLAG_ACTIVITY_CLEAR_TOP)
        }
        val contentPi = PendingIntent.getActivity(
            this,
            101,
            openIntent,
            PendingIntent.FLAG_UPDATE_CURRENT or PendingIntent.FLAG_IMMUTABLE,
        )
        val stopIntent = Intent(this, AndroidHostService::class.java).apply { action = ACTION_STOP }
        val stopPi = PendingIntent.getService(
            this,
            102,
            stopIntent,
            PendingIntent.FLAG_UPDATE_CURRENT or PendingIntent.FLAG_IMMUTABLE,
        )
        val subtitle = when {
            peerConnected && peerName.isNotBlank() -> "Controlled By $peerName"
            peerConnected -> "Controlled From Mac"
            turboAvailable -> "Ready (Turbo)"
            else -> "Ready For Mac Connection"
        }
        val builder = if (Build.VERSION.SDK_INT >= 26) {
            Notification.Builder(this, CHANNEL_ID)
        } else {
            @Suppress("DEPRECATION")
            Notification.Builder(this)
        }
        return builder
            .setSmallIcon(R.drawable.ic_stat_relay)
            .setContentTitle("FastControl Host")
            .setContentText(subtitle)
            .setOngoing(true)
            .setContentIntent(contentPi)
            .addAction(Notification.Action.Builder(null, "Stop", stopPi).build())
            .build()
    }

    private fun updateNotification() {
        mainHandler.post {
            if (!running.get()) return@post
            runCatching {
                getSystemService(NotificationManager::class.java)
                    ?.notify(FG_NOTIFICATION_ID, buildNotification())
            }
        }
    }

    private fun readDisplayMetricsFallback() {
        val wm = getSystemService(WindowManager::class.java) ?: return
        if (Build.VERSION.SDK_INT >= 30) {
            val b = wm.maximumWindowMetrics.bounds
            if (b.width() > 0 && b.height() > 0) {
                displayWidth = b.width()
                displayHeight = b.height()
            }
        } else {
            val dm = DisplayMetrics()
            @Suppress("DEPRECATION")
            wm.defaultDisplay?.getRealMetrics(dm)
            if (dm.widthPixels > 0 && dm.heightPixels > 0) {
                displayWidth = dm.widthPixels
                displayHeight = dm.heightPixels
            }
        }
    }

    private fun isKeyguardLockedNow(): Boolean =
        runCatching { getSystemService(KeyguardManager::class.java)?.isKeyguardLocked == true }
            .getOrDefault(false)

    private fun publishUiState(serviceRunning: Boolean = running.get()) {
        val addrs = if (serviceRunning) HostNetworkAddresses.discoverIpv4Addresses() else emptyList()
        val port = httpDelegate.getHttpPort()
        val urls = if (serviceRunning) HostNetworkAddresses.buildUrls(settings.useTls, port, addrs) else emptyList()
        val tsIp = addrs.firstOrNull { it.kind == "tailscale" }?.ip.orEmpty()
        val tsUrl = if (serviceRunning && tsIp.isNotEmpty()) {
            val scheme = if (settings.useTls) "https" else "http"
            "$scheme://$tsIp:$port"
        } else {
            ""
        }
        val pin = if (serviceRunning && settings.useTls) tlsMaterial?.pinHex.orEmpty() else ""
        val uri = if (serviceRunning && urls.isNotEmpty() && bearerToken.isNotEmpty()) {
            HostNetworkAddresses.buildPairingUri(
                urls = urls,
                token = bearerToken,
                hostName = settings.hostName,
                pinHex = pin,
            )
        } else {
            ""
        }
        val activeOffer = httpServer?.currentPairingCode()
        val pairedCount = runCatching { store.loadPairedClients().size }.getOrDefault(0)
        _stateFlow.value = AndroidHostUiState(
            enabled = store.isHostEnabled(),
            running = serviceRunning,
            streaming = if (directUdpActive) {
                peerConnected && (directUdpLastState?.streaming == true)
            } else {
                peerConnected && activeBackend?.isActive == true
            },
            turboAvailable = turboAvailable,
            adbPaired = runCatching { adbKeyStore.isPaired() }.getOrDefault(false),
            turboStarting = turboStarting,
            wirelessPairListening = wirelessPairListening,
            wirelessPairPort = wirelessPairPort,
            wirelessPairStatus = wirelessPairStatus,
            activeMode = currentCaptureMode().jsonValue,
            screenOff = screenOff,
            locked = locked,
            accessibilityEnabled = isAccessibilityEnabled(this),
            hasMediaProjectionGrant = mediaProjectionGrant != null,
            hostName = settings.hostName,
            httpPort = port,
            udpPort = httpDelegate.getUdpPort(),
            primaryUrl = urls.firstOrNull().orEmpty(),
            tailscaleUrl = tsUrl,
            allUrls = urls,
            pairingUri = uri,
            tlsPinHex = pin,
            pairingCodeFormatted = activeOffer?.formatted.orEmpty(),
            pairingCodeExpiresAtMs = activeOffer?.expiresAtMs ?: 0L,
            peerName = peerName,
            peerIp = peerIp,
            pairedDeviceCount = pairedCount,
            lastError = lastError,
        )
    }

    internal fun stopTurboDaemonInternal() {
        worker.execute {
            val wasDirect = directUdpActive
            if (wasDirect) {
                stopDirectUdpOnWorker()
                peerConnected = false
                peerName = ""
                peerIp = ""
                screenOff = false
                releaseStreamingLocks()
            } else {
                synchronized(backendLock) {
                    if (activeBackend?.mode == HostCaptureMode.TURBO) {
                        stopCaptureBackendLocked()
                    }
                }
            }
            val secret = store.loadShellIpcSecretBytes()
            if (secret != null) {
                ShellDaemonClient().shutdownDaemon(secret)
            }
            turboAvailable = false
            turboSupportsInprocessUdp = false
            if (wasDirect && running.get()) {
                runCatching {
                    val seeds = store.loadOrCreateUdpIdentitySeeds()
                    try {
                        startInAppNativeHostLocked(seeds, activeWifiBudget)
                    } finally {
                        seeds.fill(0)
                    }
                }.onFailure { ex ->
                    Log.w(TAG, "Failed to restore in-app UDP after stopping Turbo daemon: ${ex.message}")
                }
            }
            publishUiState()
            updateNotification()
            httpServer?.bumpAndBroadcastControlPanel()
        }
    }

    internal fun generateNewPairingCode(): HostPairingCode? {
        val offer = httpServer?.generatePairingCode()
        publishUiState()
        return offer
    }

    companion object {
        private const val TAG = "FastControlHostSvc"
        private const val CHANNEL_ID = "host_mode"
        private const val PAIR_CHANNEL_ID = "wireless_turbo_pair"
        private const val FG_NOTIFICATION_ID = 41
        private const val PAIR_NOTIFICATION_ID = 42
        private const val ACTION_START = "net.siraj.fastcontrol.host.START"
        private const val ACTION_STOP = "net.siraj.fastcontrol.host.STOP"
        private const val ACTION_REFRESH = "net.siraj.fastcontrol.host.REFRESH"
        private const val MD_OK = 0
        private const val MD_ERR_INVALID_ARG = -1
        private const val STREAM_FLAG_AUDIO = 1 shl 3
        private const val TURBO_REPROBE_COOLDOWN_MS = 1_500L
        private const val IDLE_RECONNECT_GRACE_MS = 150L
        private const val INITIAL_STREAM_CONFIG_WAIT_MS = 35L
        private const val INCOMING_CONN_WAKE_LOCK_MS = 3_000L
        private const val BOOTSTRAP_WAKE_LOCK_MS = 10_000L
        private const val CPU_WAKE_LOCK_MS = 4L * 60L * 60L * 1000L
        private const val CPU_WAKE_LOCK_RENEW_MS = 3L * 60L * 60L * 1000L
        internal const val HOST_WIFI_DEFAULT_BITRATE_KBPS = 24_000
        internal const val HOST_WIFI_MAX_BITRATE_KBPS = 36_000
        internal const val HOST_LAN_BITRATE_FLOOR_KBPS = 10_000
        internal const val HOST_SEVERE_LOSS_BITRATE_THRESHOLD_KBPS = 4_000

        internal data class WifiLinkBudget(
            val defaultBitrateKbps: Int,
            val maxBitrateKbps: Int,
            val lanFloorKbps: Int,
        )

        internal fun computeWifiLinkBudget(
            frequencyMhz: Int,
            linkSpeedMbps: Int,
            isWifi: Boolean = true,
        ): WifiLinkBudget {
            if (!isWifi || (frequencyMhz <= 0 && linkSpeedMbps <= 0)) {
                return WifiLinkBudget(
                    defaultBitrateKbps = HOST_WIFI_DEFAULT_BITRATE_KBPS,
                    maxBitrateKbps = HOST_WIFI_MAX_BITRATE_KBPS,
                    lanFloorKbps = HOST_LAN_BITRATE_FLOOR_KBPS,
                )
            }
            val is24Ghz = frequencyMhz in 2400..2500
            val isLowPhy = linkSpeedMbps in 1..90
            val isVeryLowPhy = linkSpeedMbps in 1..45
            val (defaultKbps, maxKbps) = when {
                isVeryLowPhy -> 8_000 to 10_000
                is24Ghz || isLowPhy -> 12_000 to 14_000
                frequencyMhz >= 4900 && linkSpeedMbps in 91..250 -> 18_000 to 24_000
                else -> HOST_WIFI_DEFAULT_BITRATE_KBPS to HOST_WIFI_MAX_BITRATE_KBPS
            }
            val floorKbps = minOf(HOST_LAN_BITRATE_FLOOR_KBPS, (maxKbps * 6) / 10)
            return WifiLinkBudget(
                defaultBitrateKbps = defaultKbps,
                maxBitrateKbps = maxKbps,
                lanFloorKbps = floorKbps,
            )
        }

        internal fun resolveInitialBitrateKbps(
            requestedKbps: Int,
            budget: WifiLinkBudget,
        ): Int {
            if (requestedKbps <= 0) return budget.defaultBitrateKbps
            // On constrained Wi-Fi links (2.4 GHz or moderate PHY), start cleanly at defaultBitrateKbps
            // when the viewer requests higher, letting ABR probe up to maxBitrateKbps only if clean.
            val cap = if (budget.maxBitrateKbps < HOST_WIFI_MAX_BITRATE_KBPS) {
                budget.defaultBitrateKbps
            } else {
                budget.maxBitrateKbps
            }
            return requestedKbps.coerceIn(500, cap)
        }

        internal fun clampAbrBitrateKbps(
            targetKbps: Int,
            lanFloorKbps: Int = HOST_LAN_BITRATE_FLOOR_KBPS,
            severeThresholdKbps: Int = HOST_SEVERE_LOSS_BITRATE_THRESHOLD_KBPS,
            maxKbps: Int = HOST_WIFI_MAX_BITRATE_KBPS,
        ): Int {
            val raw = targetKbps.coerceIn(500, maxKbps)
            // Keep crisp quality above the link-proportional LAN floor across transient Wi-Fi jitter;
            // allow dropping below the LAN floor when ABR signals severe sustained loss (<= 4 Mbps).
            return if (raw <= severeThresholdKbps) raw else maxOf(raw, lanFloorKbps)
        }

        @Volatile private var instance: AndroidHostService? = null
        @Volatile private var mediaProjectionGrant: Pair<Int, Intent>? = null

        private val _stateFlow = MutableStateFlow(AndroidHostUiState())
        val stateFlow: StateFlow<AndroidHostUiState> = _stateFlow.asStateFlow()

        fun start(context: Context) {
            val app = context.applicationContext
            HostIdentityStore(app).setHostEnabled(true)
            val intent = Intent(app, AndroidHostService::class.java).apply { action = ACTION_START }
            if (Build.VERSION.SDK_INT >= 26) {
                app.startForegroundService(intent)
            } else {
                app.startService(intent)
            }
        }

        fun stop(context: Context) {
            val app = context.applicationContext
            HostIdentityStore(app).setHostEnabled(false)
            app.stopService(Intent(app, AndroidHostService::class.java))
            refreshIdleSnapshot(app)
        }

        fun setEnabled(context: Context, enabled: Boolean) {
            if (enabled) start(context) else stop(context)
        }

        fun startIfEnabled(context: Context) {
            val app = context.applicationContext
            if (HostIdentityStore(app).isHostEnabled()) {
                start(app)
            } else {
                refreshIdleSnapshot(app)
            }
        }

        fun storeMediaProjectionGrant(context: Context, resultCode: Int, data: Intent) {
            if (resultCode == Activity.RESULT_OK) {
                mediaProjectionGrant = resultCode to Intent(data)
                refresh(context)
            }
        }

        fun onShellSecretUpdated(context: Context) {
            instance?.store?.invalidateShellSecretCache()
            refresh(context)
        }

        fun refresh(context: Context) {
            val svc = instance
            if (svc != null) {
                svc.worker.execute {
                    if (!svc.directUdpActive) {
                        svc.probeTurboStatus()
                        svc.ensureUdpPlaneUpgradedIfAvailableOnWorker()
                    }
                    svc.publishUiState()
                    svc.updateNotification()
                }
            } else {
                refreshIdleSnapshot(context.applicationContext)
            }
        }

        fun stopTurboDaemon(context: Context) {
            val svc = instance
            if (svc != null) {
                svc.stopTurboDaemonInternal()
                return
            }
            val app = context.applicationContext
            Thread({
                val secret = HostIdentityStore(app).loadShellIpcSecretBytes()
                if (secret != null) {
                    ShellDaemonClient().shutdownDaemon(secret)
                }
                _stateFlow.value = _stateFlow.value.copy(
                    turboAvailable = false,
                    activeMode = if (mediaProjectionGrant != null) "tier2" else "none",
                )
            }, "fc-host-turbo-stop").apply { isDaemon = true; start() }
        }

        fun startTurboWireless(context: Context) {
            val app = context.applicationContext
            val svc = instance
            if (svc != null) {
                svc.startTurboViaWirelessAdbInternal(autoFromBoot = false)
                return
            }
            start(app)
        }

        fun beginWirelessPairing(context: Context) {
            val app = context.applicationContext
            val svc = instance
            if (svc != null) {
                svc.beginWirelessPairingInternal()
            } else {
                start(app)
                Handler(Looper.getMainLooper()).postDelayed({
                    instance?.beginWirelessPairingInternal()
                }, 400L)
            }
        }

        fun submitWirelessPairCode(context: Context, rawInput: String) {
            val app = context.applicationContext
            val svc = instance
            if (svc != null) {
                svc.submitWirelessPairCodeInternal(rawInput)
            } else {
                start(app)
                Handler(Looper.getMainLooper()).postDelayed({
                    instance?.submitWirelessPairCodeInternal(rawInput)
                }, 400L)
            }
        }

        fun cancelWirelessPairing(context: Context) {
            instance?.cancelWirelessPairingInternal()
        }

        internal fun generatePairingCode(): HostPairingCode? = instance?.generateNewPairingCode()

        fun isAccessibilityEnabled(context: Context): Boolean {
            if (FastControlAccessibilityService.isEnabled) return true
            val enabled = runCatching {
                Settings.Secure.getString(
                    context.contentResolver,
                    Settings.Secure.ENABLED_ACCESSIBILITY_SERVICES,
                ).orEmpty()
            }.getOrDefault("")
            val pkg = context.packageName
            return enabled.contains("$pkg/.host.FastControlAccessibilityService") ||
                enabled.contains("$pkg/$pkg.host.FastControlAccessibilityService")
        }

        private fun refreshIdleSnapshot(app: Context) {
            val store = HostIdentityStore(app)
            val s = store.loadSettings()
            val secret = store.loadShellIpcSecretBytes()
            val pairedCount = runCatching { store.loadPairedClients().size }.getOrDefault(0)
            val adbPairedNow = runCatching { LocalAdbKeyStore(app).isPaired() }.getOrDefault(false)
            _stateFlow.value = _stateFlow.value.copy(
                enabled = s.enabled,
                running = instance != null,
                streaming = false,
                adbPaired = adbPairedNow,
                activeMode = if (secret != null && _stateFlow.value.turboAvailable) "turbo" else "none",
                accessibilityEnabled = isAccessibilityEnabled(app),
                hasMediaProjectionGrant = mediaProjectionGrant != null,
                hostName = s.hostName,
                httpPort = s.httpPort,
                udpPort = s.udpPort,
                pairedDeviceCount = pairedCount,
            )
            if (secret != null) {
                Thread({
                    val ok = ShellDaemonClient().probe(secret, timeoutMs = 1_000) != null
                    _stateFlow.value = _stateFlow.value.copy(
                        turboAvailable = ok,
                        activeMode = if (ok) "turbo" else if (mediaProjectionGrant != null) "tier2" else "none",
                    )
                }, "fc-host-probe").apply { isDaemon = true; start() }
            }
        }

        internal fun mapActionName(name: String, enabled: Boolean?): Pair<Int, Int>? =
            when (name.trim().lowercase()) {
                "back" -> ShellIpcWire.ACTION_BACK to 0
                "home" -> ShellIpcWire.ACTION_HOME to 0
                "recents", "overview" -> ShellIpcWire.ACTION_RECENTS to 0
                "wake" -> ShellIpcWire.ACTION_WAKE to 0
                "power" -> ShellIpcWire.ACTION_POWER to 0
                "screen_off", "screenoff" -> {
                    val arg = when (enabled) {
                        true -> 1
                        false -> 0
                        null -> 2
                    }
                    ShellIpcWire.ACTION_SCREEN_OFF to arg
                }
                "volume_up", "vol_up" -> ShellIpcWire.ACTION_VOLUME_UP to 0
                "volume_down", "vol_down" -> ShellIpcWire.ACTION_VOLUME_DOWN to 0
                "notifications" -> ShellIpcWire.ACTION_NOTIFICATIONS to 0
                else -> null
            }

        private fun pathKindString(kind: Int): String = when (kind) {
            MdConstants.PATH_LAN -> "lan"
            MdConstants.PATH_TAILSCALE -> "tailscale"
            MdConstants.PATH_DIRECT -> "direct"
            else -> "unknown"
        }
    }
}
