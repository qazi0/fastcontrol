package net.siraj.fastcontrol.host.shell

import android.os.Build
import android.os.SystemClock
import android.view.KeyEvent
import net.siraj.fastcontrol.bridge.MdConstants
import net.siraj.fastcontrol.bridge.NativeHostListener
import net.siraj.fastcontrol.bridge.NativeTelemetry
import net.siraj.fastcontrol.bridge.ScreenHostNative
import net.siraj.fastcontrol.host.HostInputCoalescer
import net.siraj.fastcontrol.host.MacKeycodeToAndroid
import java.nio.ByteBuffer
import java.nio.charset.StandardCharsets
import java.util.concurrent.Executors
import java.util.concurrent.ScheduledFuture
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicLong
import java.util.concurrent.atomic.AtomicReference
import java.util.concurrent.locks.ReentrantReadWriteLock
import kotlin.concurrent.read
import kotlin.concurrent.write

/**
 * In-process C17 UDP data plane running directly inside UID-2000 (`shell`) `ShellHostMain`.
 *
 * Eliminates the loopback TCP hop for video, audio, and input and runs in root cgroups
 * (`cpu:/`, `freezer:/`), giving 100% immunity to Samsung One UI Freecess/OLAF freezes
 * while keeping Keystore, HTTPS `:8787`, mDNS, and WiFi/WakeLock control in `AndroidHostService`.
 */
internal class ShellDirectUdpHost(
    private val inputController: ShellInputController,
    private val videoEncoder: ShellVideoEncoder,
    private val audioCapturer: ShellAudioCapturer,
    private val onUdpStateChanged: (ShellProtocol.UdpStateMsg) -> Unit,
    private val onClipboardImage: (paste: Boolean, imageBytes: ByteArray) -> Unit,
    private val onVideoRunningChanged: () -> Unit,
    private val onDisplayInfoChanged: (ShellProtocol.DisplayInfoMsg) -> Unit,
) {
    internal data class StreamConfig(
        val maxWidth: Int = 0,
        val maxHeight: Int = 0,
        val targetFps: Int = 120,
        val bitrateBps: Int = 24_000_000,
        val codec: Int = ShellProtocol.CODEC_HEVC,
        val streamAudio: Boolean = false,
    )

    // Serializes start / stop / close / client CRUD / link-budget updates.
    // Never acquired from ctrlExecutor, inputExecutor, video TX, audio TX, or clipboard callbacks.
    private val lifecycleLock = Any()
    // Guards every read/use of nativeHandle against concurrent nativeHostDestroy().
    private val handleLock = ReentrantReadWriteLock()
    private val hostGen = AtomicLong(0L)
    private val closed = AtomicBoolean(false)

    @Volatile
    private var nativeHandle: Long = 0L
    @Volatile
    private var boundPort: Int = 0
    @Volatile
    private var peerConnected: Boolean = false
    @Volatile
    private var peerIp: String = ""
    @Volatile
    private var peerName: String = ""
    @Volatile
    private var lastDisplayWidth: Int = 1080
    @Volatile
    private var lastDisplayHeight: Int = 2400
    @Volatile
    private var lastSentAndroidStatePacked: Int = -1
    @Volatile
    private var telemetryTask: ScheduledFuture<*>? = null

    private val activeBudget = AtomicReference(
        ShellProtocol.UdpLinkBudgetMsg(
            defaultBitrateKbps = DEFAULT_WIFI_BITRATE_KBPS,
            maxBitrateKbps = DEFAULT_WIFI_MAX_BITRATE_KBPS,
            lanFloorKbps = DEFAULT_LAN_FLOOR_KBPS,
        ),
    )
    private val lastStreamConfig = AtomicReference(StreamConfig())
    private val connectStartGen = AtomicLong(0L)
    private val idleTeardownGen = AtomicLong(0L)
    private val pendingIdr = AtomicBoolean(false)
    private val pendingBitrateBps = AtomicInteger(0)
    private val lastAppliedBitrateBps = AtomicInteger(0)
    private val lastClipboardEchoText = AtomicReference("")
    private val lastClipboardEchoMs = AtomicLong(0L)

    // Mouse-to-touch pointer tracking (accessed exclusively on fc-shell-udpinput)
    private var lastNormX = 32768
    private var lastNormY = 32768
    private var leftMouseDown = false

    // Perf telemetry window (accessed on fc-shell-udpvtx)
    private var perfWindowStartMs = 0L
    private var perfWindowFrames = 0
    private var perfWindowBytes = 0L
    private var perfLastEncodeUs = 0

    private val ctrlExecutor = Executors.newSingleThreadScheduledExecutor { r ->
        Thread(r, "fc-shell-udpctrl").apply { isDaemon = true }
    }
    private val inputExecutor = Executors.newSingleThreadExecutor { r ->
        Thread(r, "fc-shell-udpinput").apply {
            isDaemon = true
            priority = Thread.MAX_PRIORITY
        }
    }

    private val inputCoalescer = HostInputCoalescer(
        executor = inputExecutor,
        onMouse = { action, button, x, y -> dispatchMouseAsTouch(action, button, x, y) },
        onScroll = { dxPx, dyPx, phase -> dispatchScroll(dxPx, dyPx, phase) },
    )

    private inline fun <T> withNativeHandle(expectedGen: Long = -1L, block: (Long) -> T): T? {
        return handleLock.read {
            if (expectedGen >= 0L && hostGen.get() != expectedGen) return@read null
            val h = nativeHandle
            if (h == 0L) return@read null
            block(h)
        }
    }

    private val directVideoSink = object : ShellVideoEncoder.DirectVideoSink {
        override fun sendVideoDirect(
            directBuf: ByteBuffer,
            offset: Int,
            length: Int,
            frameId: Int,
            ptsUs: Long,
            codec: Int,
            width: Int,
            height: Int,
            flags: Int,
            captureEncodeUs: Int,
        ) {
            if (length <= 0 || !peerConnected) return
            withNativeHandle { h ->
                if (!peerConnected) return@withNativeHandle
                lastDisplayWidth = width
                lastDisplayHeight = height
                ScreenHostNative.nativeHostSendVideoDirect(
                    handle = h,
                    directBuf = directBuf,
                    offset = offset,
                    length = length,
                    frameId = frameId,
                    ptsUs = ptsUs,
                    codec = codec,
                    width = width,
                    height = height,
                    flags = mapShellToMdVideoFlags(flags),
                )
                recordVideoPerf(h, length, width, height, captureEncodeUs)
            }
        }
    }

    private val directAudioSink = object : ShellAudioCapturer.DirectAudioSink {
        override fun sendAudio(
            pcmData: ByteArray,
            length: Int,
            seq: Int,
            ptsUs: Long,
            sampleRate: Int,
            channels: Int,
            format: Int,
            frameSamples: Int,
        ) {
            if (length <= 0 || !peerConnected) return
            withNativeHandle { h ->
                if (!peerConnected) return@withNativeHandle
                ScreenHostNative.nativeHostSendAudio(
                    handle = h,
                    pcmBytes = pcmData,
                    length = length,
                    seq = seq,
                    ptsUs = ptsUs,
                    sampleRate = sampleRate,
                    channels = channels,
                    format = format,
                    frameSamples = frameSamples,
                )
            }
        }
    }

    private val nativeListener = object : NativeHostListener {
        override fun onSessionState(state: Int, telemetry: NativeTelemetry) {
            val gen = hostGen.get()
            submitCtrlForGen(gen) { handleSessionState(state, telemetry, gen) }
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
            val gen = hostGen.get()
            submitCtrlForGen(gen) {
                val budget = activeBudget.get()
                val maxW = if (targetWidth > 0) targetWidth.coerceIn(256, 8192) else 0
                val maxH = if (targetHeight > 0) targetHeight.coerceIn(256, 8192) else 0
                val fps = if (targetFps > 0) targetFps.coerceIn(15, 240) else 120
                val requestedKbps = resolveInitialBitrateKbps(maxBitrateKbps, budget)
                val bitrateBps = requestedKbps * 1000
                val streamAudio = (flags and STREAM_FLAG_AUDIO) != 0
                val chosenCodec = if (codec == MdConstants.CODEC_HEVC || codec == MdConstants.CODEC_H264) {
                    codec
                } else {
                    ShellProtocol.CODEC_HEVC
                }
                val cfg = StreamConfig(
                    maxWidth = maxW,
                    maxHeight = maxH,
                    targetFps = fps,
                    bitrateBps = bitrateBps,
                    codec = chosenCodec,
                    streamAudio = streamAudio,
                )
                lastStreamConfig.set(cfg)
                connectStartGen.incrementAndGet()
                if (peerConnected) {
                    applyStreamConfigOnCtrl(cfg, gen)
                }
            }
        }

        override fun onIdrRequested() {
            if (videoEncoder.isRunning()) {
                inputCoalescer.enqueueTask(priority = true) { videoEncoder.requestKeyframe() }
            } else {
                pendingIdr.set(true)
            }
        }

        override fun onBitrateTarget(targetKbps: Int, targetFps: Int) {
            val gen = hostGen.get()
            val budget = activeBudget.get()
            val clampedKbps = clampAbrBitrateKbps(
                targetKbps = targetKbps,
                lanFloorKbps = budget.lanFloorKbps,
                maxKbps = budget.maxBitrateKbps,
            )
            val bps = clampedKbps * 1000
            if (bps == lastAppliedBitrateBps.get() && pendingBitrateBps.get() == 0) {
                return
            }
            val hadPending = pendingBitrateBps.getAndSet(bps) != 0
            if (!hadPending) {
                submitCtrlForGen(gen) {
                    val latest = pendingBitrateBps.getAndSet(0)
                    if (latest > 0 && videoEncoder.isRunning() && latest != lastAppliedBitrateBps.getAndSet(latest)) {
                        videoEncoder.setBitrate(latest)
                    }
                }
            }
        }

        override fun onMouseInput(action: Int, button: Int, clickCount: Int, modifiers: Int, x: Int, y: Int) {
            if (!peerConnected) return
            inputCoalescer.enqueueMouse(action, button, x, y)
        }

        override fun onScrollInput(dxPx: Int, dyPx: Int, modifiers: Int, phase: Int) {
            if (!peerConnected) return
            inputCoalescer.enqueueScroll(dxPx, dyPx, phase)
        }

        override fun onKeyInput(macKeycode: Int, isDown: Boolean, modifiers: Int) {
            if (!peerConnected) return
            inputCoalescer.enqueueTask {
                val mapped = MacKeycodeToAndroid.map(macKeycode, modifiers) ?: return@enqueueTask
                val keyAction = if (isDown) ShellProtocol.KEY_DOWN else ShellProtocol.KEY_UP
                inputController.injectKey(
                    ShellProtocol.KeyMsg(keyAction, 0, mapped.keyCode, mapped.metaState),
                    0,
                )
            }
        }

        override fun onTextInput(utf8Bytes: ByteArray) {
            if (!peerConnected || utf8Bytes.isEmpty()) return
            val text = String(utf8Bytes, StandardCharsets.UTF_8)
            if (text.isNotEmpty()) {
                inputCoalescer.enqueueTask { inputController.injectText(text, 0) }
            }
        }

        override fun onMacroInput(macroKind: Int) {
            if (!peerConnected) return
            inputCoalescer.enqueueTask { dispatchMacro(macroKind) }
        }

        override fun onClipboardText(utf8Bytes: ByteArray) {
            if (!peerConnected || utf8Bytes.isEmpty()) return
            val text = String(utf8Bytes, StandardCharsets.UTF_8)
            if (text.isEmpty()) return
            val gen = hostGen.get()
            submitCtrlForGen(gen) {
                lastClipboardEchoText.set(text)
                lastClipboardEchoMs.set(SystemClock.elapsedRealtime())
                inputController.setClipboardText(text, paste = false, 0)
            }
        }

        override fun onClipboardImage(imageBytes: ByteArray, paste: Boolean) {
            if (!peerConnected || imageBytes.isEmpty()) return
            val gen = hostGen.get()
            submitCtrlForGen(gen) { onClipboardImage(paste, imageBytes) }
        }

        override fun onWakeDisplay() {
            val gen = hostGen.get()
            submitCtrlForGen(gen) {
                inputController.wakeDevice(0)
                pushAndroidStateToPeer(force = true, expectedGen = gen)
            }
        }

        override fun onAndroidAction(actionId: Int, arg: Int) {
            val gen = hostGen.get()
            submitCtrlForGen(gen) {
                inputController.handleAction(ShellProtocol.ActionMsg(actionId, arg), 0)
                pushAndroidStateToPeer(force = true, expectedGen = gen)
            }
        }

        override fun onPeerDisconnect() {
            val gen = hostGen.get()
            submitCtrlForGen(gen) {
                idleTeardownGen.incrementAndGet()
                connectStartGen.incrementAndGet()
                peerConnected = false
                peerIp = ""
                peerName = ""
                stopStreamingOnCtrl(gen)
                emitUdpState(MdConstants.STATE_DISCONNECTED, streaming = false)
            }
        }
    }

    fun isRunning(): Boolean = handleLock.read { nativeHandle != 0L }

    fun start(req: ShellProtocol.UdpStartMsg): ShellProtocol.UdpAckMsg {
        try {
            return synchronized(lifecycleLock) {
                if (closed.get()) {
                    return@synchronized ShellProtocol.UdpAckMsg(
                        ShellProtocol.C2S_UDP_START,
                        false,
                        0L,
                        "Session closed",
                    )
                }
                if (nativeHandle != 0L) {
                    stopInternalLocked()
                }
                if (!ScreenHostNative.ensureLoadedForShell()) {
                    return@synchronized ShellProtocol.UdpAckMsg(
                        ShellProtocol.C2S_UDP_START,
                        false,
                        0L,
                        "libfastcontrol_screen.so unavailable in shell process",
                    )
                }
                val budget = sanitizeBudget(
                    ShellProtocol.UdpLinkBudgetMsg(
                        defaultBitrateKbps = req.defaultBitrateKbps,
                        maxBitrateKbps = req.maxBitrateKbps,
                        lanFloorKbps = req.lanFloorKbps,
                    ),
                )
                activeBudget.set(budget)
                lastStreamConfig.set(StreamConfig(bitrateBps = budget.defaultBitrateKbps * 1000))

                val hostName = req.hostName.ifBlank { Build.MODEL ?: "Android" }
                val handle = ScreenHostNative.nativeHostCreate(req.seed64, req.port, hostName, nativeListener)
                if (handle == 0L) {
                    return@synchronized ShellProtocol.UdpAckMsg(
                        ShellProtocol.C2S_UDP_START,
                        false,
                        0L,
                        "nativeHostCreate failed",
                    )
                }

                ScreenHostNative.nativeHostSetMaxBitrateKbps(handle, budget.maxBitrateKbps)
                for (client in req.clients) {
                    ScreenHostNative.nativeHostRegisterDevice(
                        handle,
                        client.x25519Pk,
                        client.ed25519Pk,
                        client.deviceName,
                    )
                }

                // Publish handle + new generation before starting C17 IO thread so callbacks see valid handle/gen.
                val newGen = hostGen.incrementAndGet()
                handleLock.write {
                    nativeHandle = handle
                    boundPort = req.port
                }

                val rc = ScreenHostNative.nativeHostStart(handle)
                if (rc != 0) {
                    hostGen.incrementAndGet()
                    handleLock.write {
                        if (nativeHandle == handle) {
                            nativeHandle = 0L
                            boundPort = 0
                        }
                    }
                    runCatching { ScreenHostNative.nativeHostDestroy(handle) }
                    return@synchronized ShellProtocol.UdpAckMsg(
                        ShellProtocol.C2S_UDP_START,
                        false,
                        0L,
                        "nativeHostStart failed (rc=$rc)",
                    )
                }
                val actualPort = ScreenHostNative.nativeHostGetBoundPort(handle)
                handleLock.write {
                    if (hostGen.get() == newGen && nativeHandle == handle) {
                        boundPort = actualPort
                    }
                }
                videoEncoder.setDirectVideoSink(directVideoSink)
                audioCapturer.setDirectAudioSink(directAudioSink)
                ShellLog.i(
                    "Direct UDP host started in UID-2000: port=$actualPort clients=${req.clients.size} " +
                        "budget=${budget.defaultBitrateKbps}/${budget.maxBitrateKbps}/${budget.lanFloorKbps}kbps",
                )
                ShellProtocol.UdpAckMsg(ShellProtocol.C2S_UDP_START, true, actualPort.toLong(), "")
            }
        } finally {
            req.seed64.fill(0)
        }
    }

    fun stop(): ShellProtocol.UdpAckMsg = synchronized(lifecycleLock) {
        stopInternalLocked()
        ShellProtocol.UdpAckMsg(ShellProtocol.C2S_UDP_STOP, true, 0L, "")
    }

    fun upsertClient(entry: ShellProtocol.UdpClientEntry): ShellProtocol.UdpAckMsg = synchronized(lifecycleLock) {
        val seqFloor = withNativeHandle { h ->
            ScreenHostNative.nativeHostRegisterDevice(h, entry.x25519Pk, entry.ed25519Pk, entry.deviceName)
        } ?: return@synchronized ShellProtocol.UdpAckMsg(
            ShellProtocol.C2S_UDP_UPSERT_CLIENT,
            false,
            -1L,
            "Direct UDP host not running",
        )
        if (seqFloor < 0L) {
            ShellProtocol.UdpAckMsg(ShellProtocol.C2S_UDP_UPSERT_CLIENT, false, seqFloor, "nativeHostRegisterDevice failed")
        } else {
            ShellProtocol.UdpAckMsg(ShellProtocol.C2S_UDP_UPSERT_CLIENT, true, seqFloor, "")
        }
    }

    fun removeClient(x25519Pk: ByteArray): ShellProtocol.UdpAckMsg = synchronized(lifecycleLock) {
        val rc = withNativeHandle { h ->
            ScreenHostNative.nativeHostRevokeDevice(h, x25519Pk)
        } ?: return@synchronized ShellProtocol.UdpAckMsg(
            ShellProtocol.C2S_UDP_REMOVE_CLIENT,
            false,
            -1L,
            "Direct UDP host not running",
        )
        if (rc != 0) {
            ShellProtocol.UdpAckMsg(ShellProtocol.C2S_UDP_REMOVE_CLIENT, false, rc.toLong(), "nativeHostRevokeDevice rc=$rc")
        } else {
            ShellProtocol.UdpAckMsg(ShellProtocol.C2S_UDP_REMOVE_CLIENT, true, 0L, "")
        }
    }

    fun setLinkBudget(req: ShellProtocol.UdpLinkBudgetMsg): ShellProtocol.UdpAckMsg = synchronized(lifecycleLock) {
        val budget = sanitizeBudget(req)
        activeBudget.set(budget)
        withNativeHandle { h ->
            ScreenHostNative.nativeHostSetMaxBitrateKbps(h, budget.maxBitrateKbps)
        }
        val maxBps = budget.maxBitrateKbps * 1000
        if (videoEncoder.isRunning() && lastAppliedBitrateBps.get() > maxBps) {
            lastAppliedBitrateBps.set(maxBps)
            videoEncoder.setBitrate(maxBps)
        }
        ShellLog.i(
            "Direct UDP link budget updated: default=${budget.defaultBitrateKbps} " +
                "max=${budget.maxBitrateKbps} floor=${budget.lanFloorKbps} kbps",
        )
        ShellProtocol.UdpAckMsg(ShellProtocol.C2S_UDP_SET_LINK_BUDGET, true, 0L, "")
    }

    fun disconnectPeer(): ShellProtocol.UdpAckMsg = synchronized(lifecycleLock) {
        withNativeHandle { h ->
            runCatching { ScreenHostNative.nativeHostDisconnectPeer(h) }
        }
        idleTeardownGen.incrementAndGet()
        connectStartGen.incrementAndGet()
        peerConnected = false
        peerIp = ""
        peerName = ""
        cancelTelemetryLoop()
        stopStreamingInternal(expectedGen = -1L)
        emitUdpState(MdConstants.STATE_DISCONNECTED, streaming = false)
        ShellProtocol.UdpAckMsg(ShellProtocol.C2S_UDP_DISCONNECT_PEER, true, 0L, "")
    }

    fun onDisplayStateChanged(info: ShellProtocol.DisplayInfoMsg) {
        if (info.displayWidth > 0 && info.displayHeight > 0) {
            lastDisplayWidth = info.displayWidth
            lastDisplayHeight = info.displayHeight
        }
        pushAndroidStateToPeer(force = false, snapshot = info)
    }

    fun sendClipboardTextIfConnected(text: String): Boolean {
        if (!peerConnected || text.isEmpty()) return false
        return withNativeHandle { h ->
            if (!peerConnected) return@withNativeHandle false
            val nowMs = SystemClock.elapsedRealtime()
            if (text == lastClipboardEchoText.get() && (nowMs - lastClipboardEchoMs.get()) < CLIPBOARD_ECHO_SUPPRESS_MS) {
                return@withNativeHandle true
            }
            ScreenHostNative.nativeHostSendClipboardText(h, text.toByteArray(StandardCharsets.UTF_8))
            true
        } ?: false
    }

    fun close() {
        if (!closed.compareAndSet(false, true)) return
        synchronized(lifecycleLock) {
            stopInternalLocked()
        }
        ctrlExecutor.shutdownNow()
        inputExecutor.shutdownNow()
        runCatching { ctrlExecutor.awaitTermination(500L, TimeUnit.MILLISECONDS) }
        runCatching { inputExecutor.awaitTermination(500L, TimeUnit.MILLISECONDS) }
    }

    private fun stopInternalLocked() {
        // 1. Invalidate active generation & cancel scheduled timers so no stale tasks act.
        hostGen.incrementAndGet()
        idleTeardownGen.incrementAndGet()
        connectStartGen.incrementAndGet()
        peerConnected = false
        peerIp = ""
        peerName = ""
        cancelTelemetryLoop()

        // 2. Stop C17 IO thread FIRST (without holding handleLock.writeLock) so no new native callbacks arrive.
        val handleToStop = handleLock.read { nativeHandle }
        if (handleToStop != 0L) {
            runCatching { ScreenHostNative.nativeHostStop(handleToStop) }
        }

        // 3. Drain ctrlExecutor so any in-flight handleSessionState / applyStreamConfig finishes before teardown.
        if (!ctrlExecutor.isShutdown) {
            runCatching { ctrlExecutor.submit {}.get(CTRL_DRAIN_TIMEOUT_MS, TimeUnit.MILLISECONDS) }
        }

        // 4. Detach direct sinks and stop/join audio + video encoder (and fc-shell-udpvtx) cleanly.
        videoEncoder.setDirectVideoSink(null)
        audioCapturer.setDirectAudioSink(null)
        stopStreamingInternal(expectedGen = -1L)

        // 5. Under writeLock, clear nativeHandle so all concurrent readLock users finish and future reads see 0L.
        val handleToDestroy = handleLock.write {
            val h = nativeHandle
            nativeHandle = 0L
            boundPort = 0
            h
        }

        // 6. Destroy C17 host only after zero threads can ever reference handleToDestroy again.
        if (handleToDestroy != 0L) {
            runCatching { ScreenHostNative.nativeHostDestroy(handleToDestroy) }
            ShellLog.i("Direct UDP host stopped and destroyed")
        }
    }

    private fun handleSessionState(state: Int, telemetry: NativeTelemetry, gen: Long) {
        if (closed.get() || hostGen.get() != gen) return
        when (state) {
            MdConstants.STATE_CONNECTED -> {
                idleTeardownGen.incrementAndGet()
                peerConnected = true
                peerIp = telemetry.peerIp
                peerName = telemetry.peerName.ifBlank { "Mac" }
                lastSentAndroidStatePacked = -1
                if (videoEncoder.isRunning()) {
                    connectStartGen.incrementAndGet()
                    applyStreamConfigOnCtrl(lastStreamConfig.get(), gen)
                    pendingIdr.set(false)
                    videoEncoder.requestKeyframe()
                } else {
                    val startGen = connectStartGen.incrementAndGet()
                    runCatching {
                        ctrlExecutor.schedule(
                            {
                                if (!closed.get() &&
                                    hostGen.get() == gen &&
                                    connectStartGen.get() == startGen &&
                                    peerConnected &&
                                    !videoEncoder.isRunning()
                                ) {
                                    applyStreamConfigOnCtrl(lastStreamConfig.get(), gen)
                                }
                            },
                            INITIAL_STREAM_CONFIG_WAIT_MS,
                            TimeUnit.MILLISECONDS,
                        )
                    }
                }
                pushAndroidStateToPeer(force = true, expectedGen = gen)
                startTelemetryLoop(gen)
                emitUdpState(MdConstants.STATE_CONNECTED, streaming = true, telemetry = telemetry)
            }

            MdConstants.STATE_IDLE -> {
                connectStartGen.incrementAndGet()
                val genIdle = idleTeardownGen.incrementAndGet()
                runCatching {
                    ctrlExecutor.schedule(
                        {
                            if (!closed.get() &&
                                hostGen.get() == gen &&
                                idleTeardownGen.get() == genIdle &&
                                !peerConnected
                            ) {
                                stopStreamingOnCtrl(gen)
                                emitUdpState(MdConstants.STATE_IDLE, streaming = false)
                            }
                        },
                        IDLE_RECONNECT_GRACE_MS,
                        TimeUnit.MILLISECONDS,
                    )
                }
                peerConnected = false
                cancelTelemetryLoop()
            }

            MdConstants.STATE_DISCONNECTED -> {
                idleTeardownGen.incrementAndGet()
                connectStartGen.incrementAndGet()
                peerConnected = false
                peerIp = ""
                peerName = ""
                cancelTelemetryLoop()
                stopStreamingOnCtrl(gen)
                emitUdpState(MdConstants.STATE_DISCONNECTED, streaming = false)
            }

            MdConstants.STATE_HANDSHAKING, MdConstants.STATE_RESUMING -> {
                emitUdpState(state, streaming = videoEncoder.isRunning(), telemetry = telemetry)
            }
        }
    }

    private fun applyStreamConfigOnCtrl(cfg: StreamConfig, gen: Long) {
        if (closed.get() || hostGen.get() != gen || !peerConnected) return
        val budget = activeBudget.get()
        val effectiveBps = (resolveInitialBitrateKbps(cfg.bitrateBps / 1000, budget) * 1000)
            .coerceAtLeast(ShellVideoEncoder.MIN_BITRATE_BPS)
        if (!ShellServices.isScreenInteractive(0)) {
            ShellLog.i("Auto-waking sleeping display for direct UDP stream")
            inputController.wakeDevice(0)
        }
        val dispInfo = ShellDisplayControl.snapshotDisplayMsg(0)
        onDisplayInfoChanged(dispInfo)
        val clampedFps = cfg.targetFps.coerceIn(15, dispInfo.maxRefreshHz.coerceIn(60, 240))
        val predictedCodec = if (cfg.codec == ShellProtocol.CODEC_HEVC &&
            ShellVideoEncoder.hasHardwareEncoder(ShellVideoEncoder.MIME_HEVC)
        ) {
            ShellProtocol.CODEC_HEVC
        } else {
            ShellProtocol.CODEC_H264
        }

        // Activate native video path BEFORE starting MediaCodec so frame 0 IDR is never dropped.
        val armed = withNativeHandle(gen) { h ->
            ScreenHostNative.nativeHostSetActiveCodec(h, predictedCodec)
            ScreenHostNative.nativeHostSetVideoActive(h, true)
            true
        } ?: false
        if (!armed || closed.get() || hostGen.get() != gen) return

        lastAppliedBitrateBps.set(effectiveBps)
        videoEncoder.startOrReconfigure(
            ShellProtocol.VideoStartMsg(
                maxWidth = cfg.maxWidth,
                maxHeight = cfg.maxHeight,
                targetFps = clampedFps,
                bitrateBps = effectiveBps,
                codec = cfg.codec,
                flags = ShellProtocol.VIDEO_START_FLAG_LOW_LATENCY,
            ),
        )
        if (cfg.streamAudio) {
            if (!audioCapturer.isRunning()) {
                audioCapturer.start(
                    ShellProtocol.AudioStartMsg(
                        sampleRate = ShellAudioCapturer.DEFAULT_SAMPLE_RATE,
                        channels = ShellAudioCapturer.DEFAULT_CHANNELS,
                        mode = ShellProtocol.AUDIO_MODE_AUTO,
                        frameSamples = ShellAudioCapturer.DEFAULT_FRAME_SAMPLES,
                    ),
                )
            }
        } else if (audioCapturer.isRunning()) {
            audioCapturer.stop()
        }
        val actualCodec = videoEncoder.activeCodec()
        if (actualCodec != predictedCodec) {
            withNativeHandle(gen) { h ->
                ScreenHostNative.nativeHostSetActiveCodec(h, actualCodec)
            }
        }
        if (pendingIdr.compareAndSet(true, false)) {
            videoEncoder.requestKeyframe()
        }
        onVideoRunningChanged()
        pushAndroidStateToPeer(force = true, expectedGen = gen, snapshot = dispInfo)
    }

    private fun stopStreamingOnCtrl(gen: Long) {
        if (hostGen.get() != gen) return
        stopStreamingInternal(expectedGen = gen)
    }

    private fun stopStreamingInternal(expectedGen: Long) {
        cancelTelemetryLoop()
        inputCoalescer.clear()
        withNativeHandle(expectedGen) { h ->
            runCatching { ScreenHostNative.nativeHostSetVideoActive(h, false) }
        }
        audioCapturer.stop()
        videoEncoder.stop()
        inputController.releaseAllTouches(0)
        ShellDisplayControl.restorePhysicalDisplayPowerIfNeeded()
        lastAppliedBitrateBps.set(0)
        pendingBitrateBps.set(0)
        pendingIdr.set(false)
        onVideoRunningChanged()
    }

    private fun startTelemetryLoop(gen: Long) {
        cancelTelemetryLoop()
        if (closed.get() || hostGen.get() != gen || !peerConnected) return
        telemetryTask = runCatching {
            ctrlExecutor.scheduleAtFixedRate(
                {
                    if (closed.get() || hostGen.get() != gen || !peerConnected) return@scheduleAtFixedRate
                    val tel = withNativeHandle(gen) { h ->
                        runCatching { ScreenHostNative.nativeHostGetTelemetry(h) }.getOrNull()
                    } ?: return@scheduleAtFixedRate
                    emitUdpState(MdConstants.STATE_CONNECTED, streaming = videoEncoder.isRunning(), telemetry = tel)
                },
                TELEMETRY_REPORT_INTERVAL_MS,
                TELEMETRY_REPORT_INTERVAL_MS,
                TimeUnit.MILLISECONDS,
            )
        }.getOrNull()
    }

    private fun cancelTelemetryLoop() {
        val task = telemetryTask
        telemetryTask = null
        task?.cancel(false)
    }

    private fun emitUdpState(state: Int, streaming: Boolean, telemetry: NativeTelemetry? = null) {
        val msg = ShellProtocol.UdpStateMsg(
            state = state,
            streaming = streaming,
            codec = telemetry?.codec ?: videoEncoder.activeCodec(),
            width = if ((telemetry?.videoWidth ?: 0) > 0) telemetry!!.videoWidth else lastDisplayWidth,
            height = if ((telemetry?.videoHeight ?: 0) > 0) telemetry!!.videoHeight else lastDisplayHeight,
            fpsX10 = telemetry?.fpsX10 ?: 0,
            bitrateKbps = telemetry?.bitrateKbps ?: (lastAppliedBitrateBps.get() / 1000),
            rttUs = telemetry?.rttUs ?: 0,
            peerIp = telemetry?.peerIp?.ifEmpty { peerIp } ?: peerIp,
            peerName = telemetry?.peerName?.ifEmpty { peerName } ?: peerName,
        )
        onUdpStateChanged(msg)
    }

    private fun pushAndroidStateToPeer(
        force: Boolean,
        expectedGen: Long = -1L,
        snapshot: ShellProtocol.DisplayInfoMsg? = null,
    ) {
        if (!peerConnected) return
        withNativeHandle(expectedGen) { h ->
            if (!peerConnected) return@withNativeHandle
            val info = snapshot ?: ShellDisplayControl.snapshotDisplayMsg(0)
            val packed = (if (info.physicalScreenOff) 1 else 0) or
                (CAPTURE_MODE_TURBO shl 1) or
                ((if (info.locked) 1 else 0) shl 4)
            if (!force && packed == lastSentAndroidStatePacked) return@withNativeHandle
            lastSentAndroidStatePacked = packed
            ScreenHostNative.nativeHostSendAndroidState(h, info.physicalScreenOff, CAPTURE_MODE_TURBO, info.locked)
        }
    }

    private fun recordVideoPerf(handle: Long, length: Int, width: Int, height: Int, captureEncodeUs: Int) {
        val nowMs = SystemClock.elapsedRealtime()
        if (captureEncodeUs > 0) {
            perfLastEncodeUs = captureEncodeUs
        }
        if (perfWindowStartMs == 0L) {
            perfWindowStartMs = nowMs
        }
        perfWindowFrames++
        perfWindowBytes += length.toLong()
        val elapsedMs = nowMs - perfWindowStartMs
        if (elapsedMs >= 1_000L) {
            val fpsX10 = ((perfWindowFrames * 10_000L) / elapsedMs).toInt().coerceAtLeast(0)
            val kbps = ((perfWindowBytes * 8L) / elapsedMs).toInt().coerceAtLeast(0)
            ScreenHostNative.nativeHostUpdatePerf(handle, perfLastEncodeUs, fpsX10, kbps, width, height)
            perfWindowStartMs = nowMs
            perfWindowFrames = 0
            perfWindowBytes = 0L
        }
    }

    private fun dispatchMouseAsTouch(action: Int, button: Int, normX: Int, normY: Int) {
        val nx = when (action) {
            MdConstants.MOUSE_DOWN_AT_CURSOR, MdConstants.MOUSE_UP_AT_CURSOR -> lastNormX
            MdConstants.MOUSE_MOVE_REL -> (lastNormX + normX * 4).coerceIn(0, 65535)
            else -> normX.coerceIn(0, 65535)
        }
        val ny = when (action) {
            MdConstants.MOUSE_DOWN_AT_CURSOR, MdConstants.MOUSE_UP_AT_CURSOR -> lastNormY
            MdConstants.MOUSE_MOVE_REL -> (lastNormY + normY * 4).coerceIn(0, 65535)
            else -> normY.coerceIn(0, 65535)
        }
        lastNormX = nx
        lastNormY = ny

        if (button == MdConstants.BTN_RIGHT) {
            if (action == MdConstants.MOUSE_DOWN || action == MdConstants.MOUSE_DOWN_AT_CURSOR) {
                inputController.handleAction(ShellProtocol.ActionMsg(ShellProtocol.ACTION_BACK, 0), 0)
            }
            return
        }

        when (action) {
            MdConstants.MOUSE_DOWN, MdConstants.MOUSE_DOWN_AT_CURSOR -> {
                if (button == MdConstants.BTN_LEFT || button == MdConstants.BTN_NONE) {
                    leftMouseDown = true
                    inputController.injectTouch(
                        ShellProtocol.TouchMsg(ShellProtocol.TOUCH_DOWN, 0, nx, ny, 65535),
                        0,
                    )
                }
            }
            MdConstants.MOUSE_MOVE_ABS, MdConstants.MOUSE_MOVE_REL -> {
                if (leftMouseDown || button == MdConstants.BTN_LEFT) {
                    leftMouseDown = true
                    inputController.injectTouch(
                        ShellProtocol.TouchMsg(ShellProtocol.TOUCH_MOVE, 0, nx, ny, 65535),
                        0,
                    )
                }
            }
            MdConstants.MOUSE_UP, MdConstants.MOUSE_UP_AT_CURSOR -> {
                if (leftMouseDown || button == MdConstants.BTN_LEFT || button == MdConstants.BTN_NONE) {
                    leftMouseDown = false
                    inputController.injectTouch(
                        ShellProtocol.TouchMsg(ShellProtocol.TOUCH_UP, 0, nx, ny, 0),
                        0,
                    )
                }
            }
        }
    }

    private fun dispatchScroll(dxPx: Int, dyPx: Int, phase: Int) {
        inputController.injectScroll(ShellProtocol.ScrollMsg(lastNormX, lastNormY, dxPx, dyPx, phase), 0)
    }

    private fun dispatchMacro(macroKind: Int) {
        val ctrlMeta = KeyEvent.META_CTRL_ON or KeyEvent.META_CTRL_LEFT_ON
        when (macroKind) {
            MdConstants.MACRO_APPROVE_ENTER, MdConstants.MACRO_ENTER -> {
                inputController.injectKey(ShellProtocol.KeyMsg(ShellProtocol.KEY_PRESS_RELEASE, 0, KeyEvent.KEYCODE_ENTER, 0), 0)
            }
            MdConstants.MACRO_INTERRUPT_ESC -> {
                inputController.handleAction(ShellProtocol.ActionMsg(ShellProtocol.ACTION_BACK, 0), 0)
            }
            MdConstants.MACRO_COPY -> {
                inputController.injectKey(ShellProtocol.KeyMsg(ShellProtocol.KEY_PRESS_RELEASE, 0, KeyEvent.KEYCODE_C, ctrlMeta), 0)
            }
            MdConstants.MACRO_PASTE -> {
                inputController.injectKey(ShellProtocol.KeyMsg(ShellProtocol.KEY_PRESS_RELEASE, 0, KeyEvent.KEYCODE_V, ctrlMeta), 0)
            }
            MdConstants.MACRO_UNDO -> {
                inputController.injectKey(ShellProtocol.KeyMsg(ShellProtocol.KEY_PRESS_RELEASE, 0, KeyEvent.KEYCODE_Z, ctrlMeta), 0)
            }
        }
    }

    private fun submitCtrlForGen(gen: Long, block: () -> Unit) {
        if (closed.get() || hostGen.get() != gen) return
        runCatching {
            ctrlExecutor.execute {
                if (closed.get() || hostGen.get() != gen) return@execute
                try {
                    block()
                } catch (t: Throwable) {
                    if (!closed.get()) {
                        ShellLog.e("Direct UDP ctrl task failed", t)
                    }
                }
            }
        }
    }

    companion object {
        private const val CAPTURE_MODE_TURBO = 1
        private const val STREAM_FLAG_AUDIO = 1 shl 3
        private const val INITIAL_STREAM_CONFIG_WAIT_MS = 35L
        private const val IDLE_RECONNECT_GRACE_MS = 150L
        private const val TELEMETRY_REPORT_INTERVAL_MS = 1_000L
        private const val CTRL_DRAIN_TIMEOUT_MS = 1_500L
        private const val CLIPBOARD_ECHO_SUPPRESS_MS = 1_500L
        private const val DEFAULT_WIFI_BITRATE_KBPS = 24_000
        private const val DEFAULT_WIFI_MAX_BITRATE_KBPS = 36_000
        private const val DEFAULT_LAN_FLOOR_KBPS = 10_000
        private const val SEVERE_LOSS_BITRATE_THRESHOLD_KBPS = 4_000

        internal fun sanitizeBudget(budget: ShellProtocol.UdpLinkBudgetMsg): ShellProtocol.UdpLinkBudgetMsg {
            val maxKbps = budget.maxBitrateKbps.coerceIn(1_000, 65_000)
            val defaultKbps = budget.defaultBitrateKbps.coerceIn(500, maxKbps)
            val floorKbps = budget.lanFloorKbps.coerceIn(500, maxKbps)
            return ShellProtocol.UdpLinkBudgetMsg(defaultKbps, maxKbps, floorKbps)
        }

        internal fun resolveInitialBitrateKbps(
            requestedKbps: Int,
            budget: ShellProtocol.UdpLinkBudgetMsg,
        ): Int {
            if (requestedKbps <= 0) return budget.defaultBitrateKbps
            val cap = if (budget.maxBitrateKbps < DEFAULT_WIFI_MAX_BITRATE_KBPS) {
                budget.defaultBitrateKbps
            } else {
                budget.maxBitrateKbps
            }
            return requestedKbps.coerceIn(500, cap)
        }

        internal fun clampAbrBitrateKbps(
            targetKbps: Int,
            lanFloorKbps: Int,
            maxKbps: Int,
            severeThresholdKbps: Int = SEVERE_LOSS_BITRATE_THRESHOLD_KBPS,
        ): Int {
            val raw = targetKbps.coerceIn(500, maxKbps)
            return if (raw <= severeThresholdKbps) raw else maxOf(raw, lanFloorKbps)
        }

        internal fun mapShellToMdVideoFlags(shellFlags: Int): Int {
            var mdFlags = 0
            if ((shellFlags and ShellProtocol.VIDEO_FLAG_KEYFRAME) != 0) {
                mdFlags = mdFlags or MdConstants.VIDEO_FLAG_KEYFRAME
            }
            if ((shellFlags and ShellProtocol.VIDEO_FLAG_CONFIG) != 0) {
                mdFlags = mdFlags or MdConstants.VIDEO_FLAG_CONFIG
            }
            return mdFlags
        }
    }
}
