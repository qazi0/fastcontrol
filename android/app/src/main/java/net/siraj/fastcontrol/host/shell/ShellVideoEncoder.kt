package net.siraj.fastcontrol.host.shell

import android.media.MediaCodec
import android.media.MediaCodecInfo
import android.media.MediaCodecList
import android.media.MediaFormat
import android.os.Build
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.os.Process
import android.os.SystemClock
import android.view.Surface
import java.io.IOException
import java.nio.ByteBuffer
import java.util.ArrayDeque
import java.util.Locale
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicReference
import java.util.concurrent.locks.ReentrantLock
import kotlin.concurrent.withLock
import kotlin.math.abs
import kotlin.math.floor
import kotlin.math.max
import kotlin.math.min
import kotlin.math.roundToInt

/**
 * Zero-copy hardware `MediaCodec` Surface encoder with:
 * - Hardware `VideoCapabilities` size + frame-rate validation (unbounded up to 240 fps with QTI headroom)
 * - Full hardware `KEY_OPERATING_RATE` clock headroom + Qualcomm Codec2 low-latency tuning
 * - Zero-copy direct `ByteBuffer` 2-slot async handoff for in-process UID-2000 UDP transport
 * - Bounded 4-slot loopback TCP fallback sender with drop logging and capture-to-dequeue diagnostics
 * - Bitrate update hysteresis and cooldown on all upward/downward changes (eliminates `CCodecConfig` stalls)
 * - Complete teardown at idle (0% idle CPU)
 */
internal class ShellVideoEncoder(
    private val writer: ShellProtocol.FrameWriter,
    private val onDisplayInfoChanged: (ShellProtocol.DisplayInfoMsg) -> Unit,
    private val onError: (Int, String) -> Unit,
) {
    internal interface DirectVideoSink {
        fun sendVideoDirect(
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
        )
    }

    private val running = AtomicBoolean(false)
    private val resetPending = AtomicBoolean(false)
    private val pendingScreenOffOnStart = AtomicBoolean(false)
    private val activeConfig = AtomicReference<ShellProtocol.VideoStartMsg?>(null)
    private val liveCodec = AtomicReference<MediaCodec?>(null)
    private val frameCounter = AtomicInteger(0)

    @Volatile
    private var directVideoSink: DirectVideoSink? = null
    @Volatile
    private var activeCodecType: Int = ShellProtocol.CODEC_HEVC

    private val bitrateLock = Any()
    @Volatile
    private var lastAppliedBitrateBps: Int = 0
    @Volatile
    private var lastBitrateUpdateMs: Long = 0L
    @Volatile
    private var lastAutoIdrRequestMs: Long = 0L

    @Volatile
    private var lastPtsUs: Long = 0L
    @Volatile
    private var lastDispW: Int = 0
    @Volatile
    private var lastDispH: Int = 0
    @Volatile
    private var lastDispRot: Int = -1
    @Volatile
    private var workerThread: Thread? = null
    @Volatile
    private var displayListener: DisplayListenerHandle? = null
    @Volatile
    private var lastMirrorTeardownMs: Long = 0L

    private enum class DrainOutcome {
        PRODUCED_FRAMES,
        ENDED_WITHOUT_FRAMES,
        FIRST_FRAME_STALLED,
    }

    internal enum class WatchdogAction {
        NONE,
        NUDGE,
        RECOVER,
    }

    fun isRunning(): Boolean = running.get()

    fun activeCodec(): Int = activeCodecType

    fun setDirectVideoSink(sink: DirectVideoSink?) {
        directVideoSink = sink
    }

    @Synchronized
    fun startOrReconfigure(config: ShellProtocol.VideoStartMsg) {
        val wantScreenOffOnce = (config.flags and ShellProtocol.VIDEO_START_FLAG_SCREEN_OFF_ON_START) != 0
        val sanitized = config.copy(flags = config.flags and ShellProtocol.VIDEO_START_FLAG_SCREEN_OFF_ON_START.inv())
        val prev = activeConfig.getAndSet(sanitized)
        if (wantScreenOffOnce) {
            pendingScreenOffOnStart.set(true)
        }
        if (running.get()) {
            if (pendingScreenOffOnStart.compareAndSet(true, false) && !ShellDisplayControl.isPhysicalScreenOff()) {
                ShellDisplayControl.setPhysicalDisplayPower(0, false)
                onDisplayInfoChanged(ShellDisplayControl.snapshotDisplayMsg(0))
            }
            if (prev != null &&
                prev.maxWidth == sanitized.maxWidth &&
                prev.maxHeight == sanitized.maxHeight &&
                prev.targetFps == sanitized.targetFps &&
                prev.codec == sanitized.codec
            ) {
                if (prev.bitrateBps != sanitized.bitrateBps) {
                    setBitrate(sanitized.bitrateBps)
                }
                return
            }
            requestReset()
            return
        }

        running.set(true)
        resetPending.set(false)
        registerDisplayWatch()

        val t = Thread({ runEncodeLoop() }, "fc-shell-video")
        t.priority = Thread.MAX_PRIORITY
        workerThread = t
        t.start()
    }

    @Synchronized
    fun stop() {
        running.set(false)
        resetPending.set(false)
        pendingScreenOffOnStart.set(false)
        ShellDisplayControl.restorePhysicalDisplayPowerIfNeeded()
        unregisterDisplayWatch()
        signalEosQuietly(liveCodec.get())
        val t = workerThread
        workerThread = null
        if (t != null && t !== Thread.currentThread()) {
            try {
                t.join(2000L)
            } catch (_: InterruptedException) {
                Thread.currentThread().interrupt()
            }
        }
        ShellDisplayControl.restorePhysicalDisplayPowerIfNeeded()
    }

    fun requestKeyframe() {
        val codec = liveCodec.get() ?: return
        try {
            val params = Bundle().apply {
                putInt(MediaCodec.PARAMETER_KEY_REQUEST_SYNC_FRAME, 0)
            }
            codec.setParameters(params)
        } catch (t: Throwable) {
            ShellLog.w("requestKeyframe failed: ${t.message}")
        }
    }

    fun setBitrate(bitrateBps: Int) {
        val clamped = bitrateBps.coerceIn(MIN_BITRATE_BPS, MAX_BITRATE_BPS)
        val prev = activeConfig.get()
        if (prev != null) {
            activeConfig.set(prev.copy(bitrateBps = clamped))
        }
        val codec = liveCodec.get() ?: return
        val nowMs = SystemClock.elapsedRealtime()
        synchronized(bitrateLock) {
            val elapsedMs = nowMs - lastBitrateUpdateMs
            if (!shouldApplyBitrateUpdate(lastAppliedBitrateBps, clamped, elapsedMs)) {
                return
            }
            val prevApplied = lastAppliedBitrateBps
            try {
                val params = Bundle().apply {
                    putInt(MediaCodec.PARAMETER_KEY_VIDEO_BITRATE, clamped)
                }
                codec.setParameters(params)
                lastAppliedBitrateBps = clamped
                lastBitrateUpdateMs = nowMs
                ShellLog.i("Bitrate updated: ${prevApplied / 1000} -> ${clamped / 1000} kbps (dt=${elapsedMs}ms)")
            } catch (t: Throwable) {
                ShellLog.w("setBitrate failed: ${t.message}")
            }
        }
    }

    private fun requestReset() {
        resetPending.set(true)
        signalEosQuietly(liveCodec.get())
    }

    private fun signalEosQuietly(codec: MediaCodec?) {
        if (codec == null) return
        try {
            codec.signalEndOfInputStream()
        } catch (_: Throwable) {
            // Codec may already be stopping or unconfigured.
        }
    }

    private fun registerDisplayWatch() {
        unregisterDisplayWatch()
        val mainLooper = Looper.getMainLooper() ?: return
        val handler = Handler(mainLooper)
        displayListener = ShellDisplayControl.registerDisplayListener(handler) { changedId ->
            if (changedId != 0 || !running.get()) return@registerDisplayListener
            val info = ShellDisplayControl.getDisplayInfo(0)
            if (info.width != lastDispW || info.height != lastDispH || info.rotation != lastDispRot) {
                ShellLog.i("Display changed to ${info.width}x${info.height} rot=${info.rotation}; resetting encoder")
                requestReset()
            }
        }
    }

    private fun unregisterDisplayWatch() {
        val h = displayListener
        displayListener = null
        ShellDisplayControl.unregisterDisplayListener(h)
    }

    private fun runEncodeLoop() {
        runCatching { Process.setThreadPriority(Process.THREAD_PRIORITY_URGENT_DISPLAY) }
        // Prepare a Looper on this thread to prevent OEM MediaCodec deadlocks (e.g. Meizu).
        if (Looper.myLooper() == null) {
            Looper.prepare()
        }

        var maxSizeCapOverride = 0
        var maxFpsCapOverride = 0
        var lastAttemptEdge = 0
        var lastAttemptFps = 0
        var consecutiveErrors = 0
        var firstFrameRecoveries = 0
        var disableRefreshConfig = false

        try {
            while (running.get()) {
                val wasReset = resetPending.getAndSet(false)
                if (wasReset) {
                    maxSizeCapOverride = 0
                    maxFpsCapOverride = 0
                    consecutiveErrors = 0
                    firstFrameRecoveries = 0
                    disableRefreshConfig = false
                }
                val cfg = activeConfig.get() ?: break
                val dispInfo = ShellDisplayControl.getDisplayInfo(0)
                lastDispW = dispInfo.width
                lastDispH = dispInfo.height
                lastDispRot = dispInfo.rotation

                val codecType = if (cfg.codec == ShellProtocol.CODEC_HEVC && hasHardwareEncoder(MIME_HEVC)) {
                    ShellProtocol.CODEC_HEVC
                } else {
                    ShellProtocol.CODEC_H264
                }
                activeCodecType = codecType
                val mime = if (codecType == ShellProtocol.CODEC_HEVC) MIME_HEVC else MIME_AVC
                val requestedFps = (if (cfg.targetFps > 0) cfg.targetFps else dispInfo.maxRefreshHz)
                    .coerceIn(MIN_TARGET_FPS, MAX_TARGET_FPS)
                val requestedBitrate = (if (cfg.bitrateBps > 0) cfg.bitrateBps else DEFAULT_BITRATE_BPS)
                    .coerceIn(MIN_BITRATE_BPS, MAX_BITRATE_BPS)
                val lowLatency = (cfg.flags and ShellProtocol.VIDEO_START_FLAG_LOW_LATENCY) != 0

                if (pendingScreenOffOnStart.compareAndSet(true, false) &&
                    !ShellDisplayControl.isPhysicalScreenOff()
                ) {
                    ShellDisplayControl.setPhysicalDisplayPower(0, false)
                }

                onDisplayInfoChanged(ShellDisplayControl.snapshotDisplayMsg(0))

                var codec: MediaCodec? = null
                var inputSurface: Surface? = null
                var mirrorHandle: MirrorDisplayHandle? = null
                var tcpSender: AsyncVideoSender? = null
                var directSender: DirectVideoSender? = null
                var started = false

                try {
                    codec = createPreferredEncoder(mime)
                    val codecName = codec.name
                    val caps = runCatching {
                        codec.codecInfo.getCapabilitiesForType(mime).videoCapabilities
                    }.getOrNull()
                    val widthAlignment = max(2, caps?.widthAlignment ?: 2)
                    val heightAlignment = max(2, caps?.heightAlignment ?: 2)
                    val reqMaxW = if (maxSizeCapOverride > 0) maxSizeCapOverride else cfg.maxWidth
                    val reqMaxH = if (maxSizeCapOverride > 0) maxSizeCapOverride else cfg.maxHeight

                    var (encW, encH) = computeEncodeSize(
                        dispW = dispInfo.width,
                        dispH = dispInfo.height,
                        maxW = reqMaxW,
                        maxH = reqMaxH,
                        widthAlignment = widthAlignment,
                        heightAlignment = heightAlignment,
                    )
                    if (caps != null && !runCatching { caps.isSizeSupported(encW, encH) }.getOrDefault(true)) {
                        val hwMaxW = runCatching { caps.supportedWidths.upper }.getOrDefault(0)
                        val hwMaxH = runCatching { caps.supportedHeights.upper }.getOrDefault(0)
                        val clamped = clampToHardwareLimits(
                            width = encW,
                            height = encH,
                            hwMaxW = hwMaxW,
                            hwMaxH = hwMaxH,
                            widthAlignment = widthAlignment,
                            heightAlignment = heightAlignment,
                        )
                        encW = clamped.first
                        encH = clamped.second
                    }

                    val hwMaxFpsForSize = runCatching {
                        if (caps != null && caps.isSizeSupported(encW, encH)) {
                            caps.getSupportedFrameRatesFor(encW, encH).upper
                        } else {
                            0.0
                        }
                    }.getOrDefault(0.0)
                    val sizeAndRateSupported = runCatching {
                        caps?.areSizeAndRateSupported(encW, encH, requestedFps.toDouble()) ?: true
                    }.getOrDefault(true)
                    val targetFps = selectSupportedFps(
                        requestedFps = if (maxFpsCapOverride > 0) min(requestedFps, maxFpsCapOverride) else requestedFps,
                        hwMaxFps = hwMaxFpsForSize,
                        sizeAndRateSupported = sizeAndRateSupported,
                        isQtiCodec = codecName.startsWith("c2.qti.", ignoreCase = true),
                    )
                    val operatingRate = selectOperatingRate(targetFps, hwMaxFpsForSize)

                    lastAttemptEdge = max(encW, encH)
                    lastAttemptFps = targetFps

                    val bitrate = runCatching {
                        val maxHwBps = caps?.bitrateRange?.upper ?: MAX_BITRATE_BPS
                        requestedBitrate.coerceAtMost(max(MIN_BITRATE_BPS, maxHwBps))
                    }.getOrDefault(requestedBitrate)

                    val sinceTeardownMs = SystemClock.elapsedRealtime() - lastMirrorTeardownMs
                    if (lastMirrorTeardownMs > 0L && sinceTeardownMs in 0L until MIRROR_RECREATE_MIN_GAP_MS) {
                        SystemClock.sleep(MIRROR_RECREATE_MIN_GAP_MS - sinceTeardownMs)
                        if (!running.get()) break
                    }

                    val appliedOpRate = configureEncoderWithFallbacks(
                        codec = codec,
                        codecName = codecName,
                        mime = mime,
                        width = encW,
                        height = encH,
                        bitrate = bitrate,
                        targetFps = targetFps,
                        operatingRate = operatingRate,
                        lowLatency = lowLatency,
                    )
                    inputSurface = codec.createInputSurface()
                    codec.start()
                    started = true
                    liveCodec.set(codec)

                    val mirrorName = nextMirrorDisplayName(mirrorNameCounter.incrementAndGet())
                    val reqRefreshHz = if (disableRefreshConfig) 0f else targetFps.toFloat()
                    mirrorHandle = ShellDisplayControl.createMirrorDisplay(
                        name = mirrorName,
                        targetWidth = encW,
                        targetHeight = encH,
                        displayInfo = dispInfo,
                        surface = inputSurface,
                        requestedRefreshHz = reqRefreshHz,
                    )

                    synchronized(bitrateLock) {
                        lastAppliedBitrateBps = bitrate
                        lastBitrateUpdateMs = SystemClock.elapsedRealtime()
                    }
                    // Guarantee frame 0 is an immediate IDR with parameter sets.
                    requestKeyframe()

                    val sinkSnapshot = directVideoSink
                    val pathName = if (sinkSnapshot != null) "direct-udp" else "loopback-tcp"
                    ShellLog.i(
                        "Video started: ${encW}x${encH} @ ${targetFps}fps opRate=$appliedOpRate " +
                            "(req=${requestedFps} hwMax=${String.format(Locale.US, "%.1f", hwMaxFpsForSize)}) " +
                            "${bitrate / 1000}kbps codec=$codecName path=$pathName mirror=$mirrorName " +
                            "dm=${mirrorHandle.usingDisplayManager} vdCfg=${mirrorHandle.usedRefreshConfig} " +
                            "vdHz=${String.format(Locale.US, "%.1f", mirrorHandle.refreshRateHz)}",
                    )

                    val outcome = if (sinkSnapshot != null) {
                        val ds = DirectVideoSender(sinkSnapshot)
                        directSender = ds
                        ds.start()
                        drainEncoderDirect(codec, ds, encW, encH, codecType)
                    } else {
                        val ts = AsyncVideoSender(writer)
                        tcpSender = ts
                        ts.start()
                        val res = drainEncoderTcp(codec, ts, encW, encH, codecType, dispInfo.rotation)
                        val writeErr = ts.failure
                        if (writeErr != null) {
                            throw writeErr
                        }
                        res
                    }
                    when (outcome) {
                        DrainOutcome.PRODUCED_FRAMES -> {
                            consecutiveErrors = 0
                            firstFrameRecoveries = 0
                        }
                        DrainOutcome.FIRST_FRAME_STALLED -> {
                            if (running.get() && !resetPending.get()) {
                                firstFrameRecoveries++
                                val fallback5Arg = shouldFallbackFromRefreshConfig(
                                    usedRefreshConfig = mirrorHandle.usedRefreshConfig,
                                    targetFps = targetFps,
                                    recoveryAttempt = firstFrameRecoveries,
                                )
                                if (fallback5Arg) {
                                    disableRefreshConfig = true
                                }
                                ShellLog.w(
                                    "First-frame watchdog triggered after ${FIRST_FRAME_WATCHDOG_MS}ms " +
                                        "(0 frames, mirror=$mirrorName, vdCfg=${mirrorHandle.usedRefreshConfig}, " +
                                        "attempt=$firstFrameRecoveries/$MAX_FIRST_FRAME_RECOVERIES, fallback5Arg=$fallback5Arg); " +
                                        "bouncing encoder and mirror",
                                )
                                if (firstFrameRecoveries > MAX_FIRST_FRAME_RECOVERIES) {
                                    onError(
                                        ShellProtocol.ERR_VIDEO_FAILED,
                                        "Video encoder emitted 0 frames after $MAX_FIRST_FRAME_RECOVERIES recoveries",
                                    )
                                    running.set(false)
                                    break
                                }
                                SystemClock.sleep(MIRROR_RECREATE_MIN_GAP_MS)
                            }
                        }
                        DrainOutcome.ENDED_WITHOUT_FRAMES -> {
                            // Normal stop or explicit reset before frame 0.
                        }
                    }
                } catch (ioe: IOException) {
                    ShellLog.w("Video socket write ended: ${ioe.message}")
                    running.set(false)
                    break
                } catch (t: Throwable) {
                    if (!running.get()) break
                    consecutiveErrors++
                    ShellLog.e("Video encode error (attempt=$consecutiveErrors)", t)
                    if (consecutiveErrors < MAX_CONSECUTIVE_ERRORS && lastAttemptFps > 60) {
                        // Step down >90 -> 90 -> 60 before sacrificing native resolution.
                        maxFpsCapOverride = if (lastAttemptFps > 90) 90 else 60
                        SystemClock.sleep(30L)
                    } else {
                        val currentEdge = if (lastAttemptEdge > 0) lastAttemptEdge else max(dispInfo.width, dispInfo.height)
                        val nextCap = pickSmallerSizeCap(dispInfo.width, dispInfo.height, maxSizeCapOverride, currentEdge)
                        if (consecutiveErrors < MAX_CONSECUTIVE_ERRORS && nextCap > 0) {
                            maxSizeCapOverride = nextCap
                            SystemClock.sleep(50L)
                        } else if (consecutiveErrors < MAX_CONSECUTIVE_ERRORS) {
                            SystemClock.sleep(100L)
                        } else {
                            onError(ShellProtocol.ERR_VIDEO_FAILED, "Video encoder failed: ${t.message}")
                            running.set(false)
                            break
                        }
                    }
                } finally {
                    liveCodec.set(null)
                    directSender?.stop()
                    tcpSender?.stop()
                    writer.videoBackpressureActive = false
                    try {
                        mirrorHandle?.release()
                    } catch (_: Throwable) {
                    }
                    if (started && codec != null) {
                        runCatching { codec.stop() }
                    }
                    if (codec != null) {
                        runCatching { codec.release() }
                    }
                    if (inputSurface != null) {
                        runCatching { inputSurface.release() }
                    }
                    if (mirrorHandle != null || inputSurface != null) {
                        lastMirrorTeardownMs = SystemClock.elapsedRealtime()
                    }
                }
            }
        } finally {
            unregisterDisplayWatch()
            running.set(false)
        }
    }

    @Throws(IOException::class)
    private fun drainEncoderTcp(
        codec: MediaCodec,
        sender: AsyncVideoSender,
        width: Int,
        height: Int,
        codecType: Int,
        rotation: Int,
    ): DrainOutcome {
        val info = MediaCodec.BufferInfo()
        val encodeStartMs = SystemClock.elapsedRealtime()
        var cachedConfig: ByteArray? = null
        var sentPicture = false
        var firstFrameNudgeSent = false
        var diagFrames = 0L
        var diagIdrs = 0L
        var maxCapToDeqUs = -1L

        while (running.get() && !resetPending.get()) {
            val writeErr = sender.failure
            if (writeErr != null) throw writeErr

            val outIdx = codec.dequeueOutputBuffer(info, DEQUEUE_TIMEOUT_US)
            if (outIdx == MediaCodec.INFO_TRY_AGAIN_LATER) {
                if (!sentPicture) {
                    val elapsedMs = SystemClock.elapsedRealtime() - encodeStartMs
                    val action = evaluateFirstFrameWatchdog(
                        elapsedMs = elapsedMs,
                        sentPicture = false,
                        screenInteractive = ShellServices.isScreenInteractive(0),
                        nudgeSent = firstFrameNudgeSent,
                    )
                    when (action) {
                        WatchdogAction.NUDGE -> {
                            firstFrameNudgeSent = true
                            ShellLog.w("First-frame nudge at ${elapsedMs}ms (0 frames emitted); requesting IDR + userActivity")
                            requestKeyframe()
                            ShellServices.userActivity(0, noChangeLights = true)
                        }
                        WatchdogAction.RECOVER -> {
                            return DrainOutcome.FIRST_FRAME_STALLED
                        }
                        WatchdogAction.NONE -> Unit
                    }
                }
                continue
            }
            if (outIdx == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED) {
                val outFmt = runCatching { codec.outputFormat }.getOrNull()
                if (outFmt != null) {
                    ShellLog.i("Encoder output format: $outFmt")
                }
                continue
            }
            if (outIdx < 0) {
                continue
            }

            try {
                val isEos = (info.flags and MediaCodec.BUFFER_FLAG_END_OF_STREAM) != 0
                val isConfig = (info.flags and MediaCodec.BUFFER_FLAG_CODEC_CONFIG) != 0
                val isKey = (info.flags and MediaCodec.BUFFER_FLAG_KEY_FRAME) != 0

                if (info.size > 0) {
                    val buf = codec.getOutputBuffer(outIdx)
                    if (buf != null) {
                        val copyBuf = sender.acquireBuffer(info.size)
                        buf.position(info.offset)
                        buf.limit(info.offset + info.size)
                        buf.get(copyBuf, 0, info.size)

                        if (isConfig && !isKey) {
                            cachedConfig = copyBuf.copyOf(info.size)
                            sender.recycleBuffer(copyBuf)
                        } else {
                            val hasEmbeddedConfig = isConfig || containsConfigNal(codecType, copyBuf, 0, info.size)
                            if (isConfig) {
                                cachedConfig = extractConfigNals(codecType, copyBuf, info.size) ?: cachedConfig
                            }

                            var prefix: ByteArray? = null
                            var outFlags = 0
                            if (isKey) {
                                outFlags = outFlags or ShellProtocol.VIDEO_FLAG_KEYFRAME
                                if (hasEmbeddedConfig) {
                                    outFlags = outFlags or ShellProtocol.VIDEO_FLAG_CONFIG
                                } else if (cachedConfig != null) {
                                    prefix = cachedConfig
                                    outFlags = outFlags or ShellProtocol.VIDEO_FLAG_CONFIG
                                }
                            } else if (hasEmbeddedConfig) {
                                outFlags = outFlags or ShellProtocol.VIDEO_FLAG_CONFIG
                            }

                            val monoNowUs = System.nanoTime() / 1000L
                            val bootNowUs = SystemClock.elapsedRealtimeNanos() / 1000L
                            val capToDeqUs = computeCaptureToDequeueUs(info.presentationTimeUs, monoNowUs, bootNowUs)
                            if (capToDeqUs > maxCapToDeqUs) {
                                maxCapToDeqUs = capToDeqUs
                            }

                            val ptsUs = if (bootNowUs > lastPtsUs) bootNowUs else lastPtsUs + 1L
                            lastPtsUs = ptsUs
                            val frameId = frameCounter.incrementAndGet()
                            diagFrames++
                            if (isKey) diagIdrs++

                            val offerRes = sender.offerDetailed(
                                PendingVideoFrame(
                                    frameId = frameId,
                                    ptsUs = ptsUs,
                                    width = width,
                                    height = height,
                                    codec = codecType,
                                    flags = outFlags,
                                    rotation = rotation,
                                    prefix = prefix,
                                    data = copyBuf,
                                    dataLength = info.size,
                                    isKey = isKey,
                                ),
                            )
                            val capMsStr = if (capToDeqUs >= 0L) String.format(Locale.US, "%.2f", capToDeqUs / 1000.0) else "n/a"
                            if (offerRes.purgedCount > 0) {
                                ShellLog.w(
                                    "VideoFrameQueue drop: reason=superseded_by_idr purged=${offerRes.purgedCount} " +
                                        "totalDrops=${offerRes.totalDrops} fid=$frameId bytes=${info.size} " +
                                        "qDepth=${offerRes.queueDepth} capToDeqMs=$capMsStr",
                                )
                            }
                            if (offerRes.enqueued) {
                                sentPicture = true
                                if (diagFrames == 1L || diagFrames % DIAG_LOG_FRAME_INTERVAL == 0L) {
                                    val maxCapMsStr = if (maxCapToDeqUs >= 0L) {
                                        String.format(Locale.US, "%.2f", maxCapToDeqUs / 1000.0)
                                    } else {
                                        "n/a"
                                    }
                                    ShellLog.i(
                                        "Video diag: frames=$diagFrames idrs=$diagIdrs qDrops=${offerRes.totalDrops} " +
                                            "qDepth=${offerRes.queueDepth} lastBytes=${info.size} " +
                                            "capToDeqMs=$capMsStr maxCapToDeqMs=$maxCapMsStr",
                                    )
                                    maxCapToDeqUs = -1L
                                }
                            } else {
                                ShellLog.w(
                                    "VideoFrameQueue drop: reason=${offerRes.dropReason} totalDrops=${offerRes.totalDrops} " +
                                        "fid=$frameId key=$isKey bytes=${info.size} qDepth=${offerRes.queueDepth} " +
                                        "capToDeqMs=$capMsStr",
                                )
                                // Stale delta frame was dropped under IPC backpressure; request fresh IDR (coalesced).
                                val nowMs = SystemClock.elapsedRealtime()
                                if (nowMs - lastAutoIdrRequestMs >= AUTO_IDR_COALESCE_MS) {
                                    lastAutoIdrRequestMs = nowMs
                                    requestKeyframe()
                                }
                            }
                        }
                    }
                }
                if (isEos) break
            } finally {
                codec.releaseOutputBuffer(outIdx, false)
            }
        }
        return if (sentPicture) DrainOutcome.PRODUCED_FRAMES else DrainOutcome.ENDED_WITHOUT_FRAMES
    }

    private fun drainEncoderDirect(
        codec: MediaCodec,
        sender: DirectVideoSender,
        width: Int,
        height: Int,
        codecType: Int,
    ): DrainOutcome {
        val info = MediaCodec.BufferInfo()
        val encodeStartMs = SystemClock.elapsedRealtime()
        var cachedConfig: ByteArray? = null
        var sentPicture = false
        var firstFrameNudgeSent = false
        var diagFrames = 0L
        var diagIdrs = 0L
        var maxCapToDeqUs = -1L

        while (running.get() && !resetPending.get()) {
            val outIdx = codec.dequeueOutputBuffer(info, DEQUEUE_TIMEOUT_US)
            if (outIdx == MediaCodec.INFO_TRY_AGAIN_LATER) {
                if (!sentPicture) {
                    val elapsedMs = SystemClock.elapsedRealtime() - encodeStartMs
                    val action = evaluateFirstFrameWatchdog(
                        elapsedMs = elapsedMs,
                        sentPicture = false,
                        screenInteractive = ShellServices.isScreenInteractive(0),
                        nudgeSent = firstFrameNudgeSent,
                    )
                    when (action) {
                        WatchdogAction.NUDGE -> {
                            firstFrameNudgeSent = true
                            ShellLog.w("First-frame nudge at ${elapsedMs}ms (0 frames emitted); requesting IDR + userActivity")
                            requestKeyframe()
                            ShellServices.userActivity(0, noChangeLights = true)
                        }
                        WatchdogAction.RECOVER -> {
                            return DrainOutcome.FIRST_FRAME_STALLED
                        }
                        WatchdogAction.NONE -> Unit
                    }
                }
                continue
            }
            if (outIdx == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED) {
                val outFmt = runCatching { codec.outputFormat }.getOrNull()
                if (outFmt != null) {
                    ShellLog.i("Encoder output format: $outFmt")
                }
                continue
            }
            if (outIdx < 0) {
                continue
            }

            try {
                val isEos = (info.flags and MediaCodec.BUFFER_FLAG_END_OF_STREAM) != 0
                val isConfig = (info.flags and MediaCodec.BUFFER_FLAG_CODEC_CONFIG) != 0
                val isKey = (info.flags and MediaCodec.BUFFER_FLAG_KEY_FRAME) != 0

                if (info.size > 0) {
                    val buf = codec.getOutputBuffer(outIdx)
                    if (buf != null) {
                        buf.position(info.offset)
                        buf.limit(info.offset + info.size)

                        if (isConfig && !isKey) {
                            val cfgBytes = ByteArray(info.size)
                            buf.get(cfgBytes)
                            cachedConfig = cfgBytes
                        } else {
                            var hasEmbeddedConfig = isConfig
                            if (!hasEmbeddedConfig) {
                                hasEmbeddedConfig = containsConfigNal(codecType, buf, info.offset, info.size)
                            }
                            if (isConfig) {
                                val probe = ByteArray(info.size)
                                buf.position(info.offset)
                                buf.get(probe)
                                cachedConfig = extractConfigNals(codecType, probe, info.size) ?: cachedConfig
                                buf.position(info.offset)
                                buf.limit(info.offset + info.size)
                            }

                            var prefix: ByteArray? = null
                            var outFlags = 0
                            if (isKey) {
                                outFlags = outFlags or ShellProtocol.VIDEO_FLAG_KEYFRAME
                                if (hasEmbeddedConfig) {
                                    outFlags = outFlags or ShellProtocol.VIDEO_FLAG_CONFIG
                                } else if (cachedConfig != null) {
                                    prefix = cachedConfig
                                    outFlags = outFlags or ShellProtocol.VIDEO_FLAG_CONFIG
                                }
                            } else if (hasEmbeddedConfig) {
                                outFlags = outFlags or ShellProtocol.VIDEO_FLAG_CONFIG
                            }

                            val prefixLen = prefix?.size ?: 0
                            val totalLen = prefixLen + info.size
                            val directBuf = sender.acquireBuffer(totalLen)
                            directBuf.clear()
                            if (prefix != null && prefixLen > 0) {
                                directBuf.put(prefix)
                            }
                            buf.position(info.offset)
                            buf.limit(info.offset + info.size)
                            directBuf.put(buf)
                            directBuf.flip()

                            val monoNowUs = System.nanoTime() / 1000L
                            val bootNowUs = SystemClock.elapsedRealtimeNanos() / 1000L
                            val capToDeqUs = computeCaptureToDequeueUs(info.presentationTimeUs, monoNowUs, bootNowUs)
                            if (capToDeqUs > maxCapToDeqUs) {
                                maxCapToDeqUs = capToDeqUs
                            }

                            val ptsUs = if (bootNowUs > lastPtsUs) bootNowUs else lastPtsUs + 1L
                            lastPtsUs = ptsUs
                            val frameId = frameCounter.incrementAndGet()
                            diagFrames++
                            if (isKey) diagIdrs++

                            val offerRes = sender.offerDetailed(
                                PendingDirectFrame(
                                    frameId = frameId,
                                    ptsUs = ptsUs,
                                    width = width,
                                    height = height,
                                    codec = codecType,
                                    flags = outFlags,
                                    buffer = directBuf,
                                    length = totalLen,
                                    isKey = isKey,
                                    captureEncodeUs = if (capToDeqUs > 0L) capToDeqUs.coerceAtMost(Int.MAX_VALUE.toLong()).toInt() else 0,
                                ),
                            )
                            val capMsStr = if (capToDeqUs >= 0L) String.format(Locale.US, "%.2f", capToDeqUs / 1000.0) else "n/a"
                            if (offerRes.purgedCount > 0) {
                                ShellLog.w(
                                    "DirectVideoQueue drop: reason=superseded_by_idr purged=${offerRes.purgedCount} " +
                                        "totalDrops=${offerRes.totalDrops} fid=$frameId bytes=$totalLen " +
                                        "qDepth=${offerRes.queueDepth} capToDeqMs=$capMsStr",
                                )
                            }
                            if (offerRes.enqueued) {
                                sentPicture = true
                                if (diagFrames == 1L || diagFrames % DIAG_LOG_FRAME_INTERVAL == 0L) {
                                    val maxCapMsStr = if (maxCapToDeqUs >= 0L) {
                                        String.format(Locale.US, "%.2f", maxCapToDeqUs / 1000.0)
                                    } else {
                                        "n/a"
                                    }
                                    ShellLog.i(
                                        "Video diag (direct-udp): frames=$diagFrames idrs=$diagIdrs qDrops=${offerRes.totalDrops} " +
                                            "qDepth=${offerRes.queueDepth} lastBytes=$totalLen " +
                                            "capToDeqMs=$capMsStr maxCapToDeqMs=$maxCapMsStr",
                                    )
                                    maxCapToDeqUs = -1L
                                }
                            } else {
                                ShellLog.w(
                                    "DirectVideoQueue drop: reason=${offerRes.dropReason} totalDrops=${offerRes.totalDrops} " +
                                        "fid=$frameId key=$isKey bytes=$totalLen qDepth=${offerRes.queueDepth} " +
                                        "capToDeqMs=$capMsStr",
                                )
                                val nowMs = SystemClock.elapsedRealtime()
                                if (nowMs - lastAutoIdrRequestMs >= AUTO_IDR_COALESCE_MS) {
                                    lastAutoIdrRequestMs = nowMs
                                    requestKeyframe()
                                }
                            }
                        }
                    }
                }
                if (isEos) break
            } finally {
                codec.releaseOutputBuffer(outIdx, false)
            }
        }
        return if (sentPicture) DrainOutcome.PRODUCED_FRAMES else DrainOutcome.ENDED_WITHOUT_FRAMES
    }

    private fun configureEncoderWithFallbacks(
        codec: MediaCodec,
        codecName: String,
        mime: String,
        width: Int,
        height: Int,
        bitrate: Int,
        targetFps: Int,
        operatingRate: Int,
        lowLatency: Boolean,
    ): Int {
        try {
            val fullFormat = buildFormat(
                codecName = codecName,
                mime = mime,
                width = width,
                height = height,
                bitrate = bitrate,
                targetFps = targetFps,
                operatingRate = operatingRate,
                lowLatency = lowLatency,
                includeAdvancedKeys = true,
            )
            codec.configure(fullFormat, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE)
            return operatingRate
        } catch (firstErr: Throwable) {
            if (operatingRate != targetFps) {
                ShellLog.w("Encoder rejected opRate=$operatingRate, retrying low-latency with opRate=$targetFps: ${firstErr.message}")
                runCatching { codec.reset() }
                try {
                    val targetRateFormat = buildFormat(
                        codecName = codecName,
                        mime = mime,
                        width = width,
                        height = height,
                        bitrate = bitrate,
                        targetFps = targetFps,
                        operatingRate = targetFps,
                        lowLatency = lowLatency,
                        includeAdvancedKeys = true,
                    )
                    codec.configure(targetRateFormat, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE)
                    return targetFps
                } catch (secondErr: Throwable) {
                    ShellLog.w("Encoder rejected low-latency keys, retrying safe profile: ${secondErr.message}")
                }
            } else {
                ShellLog.w("Encoder rejected low-latency keys, retrying safe profile: ${firstErr.message}")
            }
            runCatching { codec.reset() }
            val safeFormat = buildFormat(
                codecName = codecName,
                mime = mime,
                width = width,
                height = height,
                bitrate = bitrate,
                targetFps = targetFps,
                operatingRate = targetFps,
                lowLatency = false,
                includeAdvancedKeys = false,
            )
            codec.configure(safeFormat, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE)
            return targetFps
        }
    }

    private fun buildFormat(
        codecName: String,
        mime: String,
        width: Int,
        height: Int,
        bitrate: Int,
        targetFps: Int,
        operatingRate: Int,
        lowLatency: Boolean,
        includeAdvancedKeys: Boolean,
    ): MediaFormat {
        val fmt = MediaFormat.createVideoFormat(mime, width, height)
        fmt.setInteger(MediaFormat.KEY_COLOR_FORMAT, MediaCodecInfo.CodecCapabilities.COLOR_FormatSurface)
        fmt.setInteger(MediaFormat.KEY_BIT_RATE, bitrate)
        fmt.setInteger(MediaFormat.KEY_FRAME_RATE, targetFps)
        fmt.setInteger(MediaFormat.KEY_I_FRAME_INTERVAL, DEFAULT_I_FRAME_INTERVAL_SEC)
        fmt.setLong(MediaFormat.KEY_REPEAT_PREVIOUS_FRAME_AFTER, REPEAT_FRAME_DELAY_US)
        fmt.setInteger(MediaFormat.KEY_COLOR_RANGE, MediaFormat.COLOR_RANGE_LIMITED)
        fmt.setInteger(MediaFormat.KEY_COLOR_STANDARD, MediaFormat.COLOR_STANDARD_BT709)
        fmt.setInteger(MediaFormat.KEY_COLOR_TRANSFER, MediaFormat.COLOR_TRANSFER_SDR_VIDEO)
        fmt.setInteger(MediaFormat.KEY_PRIORITY, 0)
        fmt.setInteger(MediaFormat.KEY_LATENCY, 1)
        fmt.setFloat(KEY_MAX_FPS_TO_ENCODER, targetFps.toFloat())

        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
            fmt.setInteger(MediaFormat.KEY_MAX_B_FRAMES, 0)
            fmt.setInteger(MediaFormat.KEY_PREPEND_HEADER_TO_SYNC_FRAMES, 1)
        }
        if (includeAdvancedKeys) {
            fmt.setInteger(MediaFormat.KEY_OPERATING_RATE, operatingRate)
            if (lowLatency && Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
                fmt.setInteger(MediaFormat.KEY_LOW_LATENCY, 1)
            }
            if (lowLatency && codecName.startsWith("c2.qti.", ignoreCase = true)) {
                // Qualcomm Codec2 vendor low-latency switch prevents 6-frame Venus output.delay batching.
                fmt.setInteger(KEY_QTI_LOW_LATENCY, 1)
            }
        }
        return fmt
    }

    internal data class PendingVideoFrame(
        val frameId: Int,
        val ptsUs: Long,
        val width: Int,
        val height: Int,
        val codec: Int,
        val flags: Int,
        val rotation: Int,
        val prefix: ByteArray?,
        val data: ByteArray,
        val dataLength: Int,
        val isKey: Boolean,
    )

    internal data class OfferResult(
        val enqueued: Boolean,
        val dropReason: String?,
        val purgedCount: Int,
        val totalDrops: Long,
        val queueDepth: Int,
    )

    /**
     * Bounded 4-slot queue decoupling MediaCodec output drain from blocking loopback TCP writes.
     * - Under normal flow (no backpressure): 0 queued frames, immediate write on URGENT_DISPLAY thread.
     * - Under brief bursts: absorbs up to 4 frames without dropping P-frames or causing IDR storms.
     * - Under sustained backpressure: drops stale non-IDR deltas with reason/counter tracking,
     *   and purges stale queued frames immediately when a fresh IDR arrives.
     */
    internal class VideoFrameQueue(val maxPending: Int = MAX_PENDING_VIDEO_FRAMES) {
        private val queue = ArrayDeque<PendingVideoFrame>(maxPending + 1)
        private val bufferPool = ArrayDeque<ByteArray>(maxPending + 2)
        private var awaitingFreshIdr = false
        private var closed = false
        private var droppedCounter = 0L
        private val lock = ReentrantLock()
        private val notEmpty = lock.newCondition()

        fun totalDrops(): Long = lock.withLock { droppedCounter }

        fun acquireBuffer(minSize: Int): ByteArray {
            lock.withLock {
                val iter = bufferPool.iterator()
                while (iter.hasNext()) {
                    val b = iter.next()
                    if (b.size >= minSize) {
                        iter.remove()
                        return b
                    }
                }
            }
            val alloc = max(minSize, 65536)
            return ByteArray(alloc)
        }

        fun recycleBuffer(buf: ByteArray) {
            if (buf.size > 2 * 1024 * 1024) return
            lock.withLock {
                if (bufferPool.size < maxPending + 2) {
                    bufferPool.addLast(buf)
                }
            }
        }

        /**
         * Returns `true` if queued for send, or `false` if dropped due to backpressure
         * (caller should request a fresh IDR).
         */
        fun offer(frame: PendingVideoFrame): Boolean = offerDetailed(frame).enqueued

        fun offerDetailed(frame: PendingVideoFrame): OfferResult {
            lock.withLock {
                if (closed) {
                    droppedCounter++
                    recycleBufferLocked(frame.data)
                    return OfferResult(
                        enqueued = false,
                        dropReason = "queue_closed",
                        purgedCount = 0,
                        totalDrops = droppedCounter,
                        queueDepth = queue.size,
                    )
                }
                if (frame.isKey) {
                    // Fresh IDR supersedes all older queued frames so the viewer jumps straight to live.
                    var purged = 0
                    while (queue.isNotEmpty()) {
                        val dropped = queue.removeFirst()
                        recycleBufferLocked(dropped.data)
                        purged++
                    }
                    if (purged > 0) {
                        droppedCounter += purged
                    }
                    awaitingFreshIdr = false
                    queue.addLast(frame)
                    notEmpty.signalAll()
                    return OfferResult(
                        enqueued = true,
                        dropReason = null,
                        purgedCount = purged,
                        totalDrops = droppedCounter,
                        queueDepth = queue.size,
                    )
                }
                if (awaitingFreshIdr || queue.size >= maxPending) {
                    val reason = if (awaitingFreshIdr) "awaiting_idr" else "queue_full"
                    awaitingFreshIdr = true
                    droppedCounter++
                    recycleBufferLocked(frame.data)
                    return OfferResult(
                        enqueued = false,
                        dropReason = reason,
                        purgedCount = 0,
                        totalDrops = droppedCounter,
                        queueDepth = queue.size,
                    )
                }
                queue.addLast(frame)
                notEmpty.signalAll()
                return OfferResult(
                    enqueued = true,
                    dropReason = null,
                    purgedCount = 0,
                    totalDrops = droppedCounter,
                    queueDepth = queue.size,
                )
            }
        }

        fun take(): PendingVideoFrame? {
            lock.withLock {
                while (!closed && queue.isEmpty()) {
                    try {
                        notEmpty.await()
                    } catch (_: InterruptedException) {
                        return null
                    }
                }
                if (closed && queue.isEmpty()) return null
                return queue.removeFirst()
            }
        }

        fun close() {
            lock.withLock {
                closed = true
                while (queue.isNotEmpty()) {
                    recycleBufferLocked(queue.removeFirst().data)
                }
                notEmpty.signalAll()
            }
        }

        private fun recycleBufferLocked(buf: ByteArray) {
            if (buf.size <= 2 * 1024 * 1024 && bufferPool.size < maxPending + 2) {
                bufferPool.addLast(buf)
            }
        }
    }

    private class AsyncVideoSender(private val writer: ShellProtocol.FrameWriter) {
        private val queue = VideoFrameQueue(MAX_PENDING_VIDEO_FRAMES)
        @Volatile
        var failure: IOException? = null
            private set
        @Volatile
        private var txThread: Thread? = null

        fun acquireBuffer(minSize: Int): ByteArray = queue.acquireBuffer(minSize)
        fun recycleBuffer(buf: ByteArray) = queue.recycleBuffer(buf)
        fun offerDetailed(frame: PendingVideoFrame): OfferResult {
            val res = queue.offerDetailed(frame)
            writer.videoBackpressureActive = res.queueDepth >= 1
            return res
        }

        fun start() {
            val t = Thread({
                runCatching { Process.setThreadPriority(Process.THREAD_PRIORITY_URGENT_DISPLAY) }
                try {
                    while (true) {
                        val f = queue.take() ?: break
                        try {
                            writer.writeVideoFrame(
                                frameId = f.frameId,
                                ptsUs = f.ptsUs,
                                width = f.width,
                                height = f.height,
                                codec = f.codec,
                                flags = f.flags,
                                rotation = f.rotation,
                                prefix = f.prefix,
                                data = f.data,
                                dataOffset = 0,
                                dataLength = f.dataLength,
                            )
                        } finally {
                            queue.recycleBuffer(f.data)
                            writer.videoBackpressureActive = false
                        }
                    }
                } catch (ioe: IOException) {
                    failure = ioe
                    queue.close()
                }
            }, "fc-shell-vtx")
            t.priority = Thread.MAX_PRIORITY
            txThread = t
            t.start()
        }

        fun stop() {
            queue.close()
            writer.videoBackpressureActive = false
            val t = txThread
            txThread = null
            if (t != null && t !== Thread.currentThread()) {
                t.interrupt()
                runCatching { t.join(500L) }
            }
        }
    }

    internal data class PendingDirectFrame(
        val frameId: Int,
        val ptsUs: Long,
        val width: Int,
        val height: Int,
        val codec: Int,
        val flags: Int,
        val buffer: ByteBuffer,
        val length: Int,
        val isKey: Boolean,
        val captureEncodeUs: Int,
    )

    /**
     * Bounded 2-slot direct-ByteBuffer async handoff between MediaCodec dequeue and in-process
     * C17 `nativeHostSendVideoDirect` so encoder drain never blocks on UDP pacing and retains
     * 0 bytes when stopped.
     */
    private class DirectVideoSender(private val sink: DirectVideoSink) {
        private val maxPending = DIRECT_UDP_QUEUE_SLOTS
        private val queue = ArrayDeque<PendingDirectFrame>(maxPending + 1)
        private val bufferPool = ArrayDeque<ByteBuffer>(maxPending + 2)
        private var awaitingFreshIdr = false
        private var closed = false
        private var droppedCounter = 0L
        private val lock = ReentrantLock()
        private val notEmpty = lock.newCondition()

        @Volatile
        private var txThread: Thread? = null

        fun acquireBuffer(minSize: Int): ByteBuffer {
            lock.withLock {
                val iter = bufferPool.iterator()
                while (iter.hasNext()) {
                    val b = iter.next()
                    if (b.capacity() >= minSize) {
                        iter.remove()
                        b.clear()
                        return b
                    }
                }
            }
            return ByteBuffer.allocateDirect(max(minSize, 131072))
        }

        private fun recycleLocked(buf: ByteBuffer) {
            if (!closed && buf.capacity() <= 2 * 1024 * 1024 && bufferPool.size < maxPending + 2) {
                buf.clear()
                bufferPool.addLast(buf)
            }
        }

        fun offerDetailed(frame: PendingDirectFrame): OfferResult {
            lock.withLock {
                if (closed) {
                    droppedCounter++
                    return OfferResult(false, "queue_closed", 0, droppedCounter, queue.size)
                }
                if (frame.isKey) {
                    var purged = 0
                    while (queue.isNotEmpty()) {
                        recycleLocked(queue.removeFirst().buffer)
                        purged++
                    }
                    if (purged > 0) droppedCounter += purged
                    awaitingFreshIdr = false
                    queue.addLast(frame)
                    notEmpty.signalAll()
                    return OfferResult(true, null, purged, droppedCounter, queue.size)
                }
                if (awaitingFreshIdr || queue.size >= maxPending) {
                    val reason = if (awaitingFreshIdr) "awaiting_idr" else "queue_full"
                    awaitingFreshIdr = true
                    droppedCounter++
                    recycleLocked(frame.buffer)
                    return OfferResult(false, reason, 0, droppedCounter, queue.size)
                }
                queue.addLast(frame)
                notEmpty.signalAll()
                return OfferResult(true, null, 0, droppedCounter, queue.size)
            }
        }

        fun start() {
            val t = Thread({
                runCatching { Process.setThreadPriority(Process.THREAD_PRIORITY_URGENT_DISPLAY) }
                while (true) {
                    val f = lock.withLock {
                        while (!closed && queue.isEmpty()) {
                            try {
                                notEmpty.await()
                            } catch (_: InterruptedException) {
                                return@Thread
                            }
                        }
                        if (closed && queue.isEmpty()) return@Thread
                        queue.removeFirst()
                    }
                    try {
                        sink.sendVideoDirect(
                            directBuf = f.buffer,
                            offset = 0,
                            length = f.length,
                            frameId = f.frameId,
                            ptsUs = f.ptsUs,
                            codec = f.codec,
                            width = f.width,
                            height = f.height,
                            flags = f.flags,
                            captureEncodeUs = f.captureEncodeUs,
                        )
                    } catch (t: Throwable) {
                        ShellLog.w("Direct UDP video send failed: ${t.message}")
                    } finally {
                        lock.withLock { recycleLocked(f.buffer) }
                    }
                }
            }, "fc-shell-udpvtx")
            t.priority = Thread.MAX_PRIORITY
            txThread = t
            t.start()
        }

        fun stop() {
            lock.withLock {
                closed = true
                queue.clear()
                bufferPool.clear()
                notEmpty.signalAll()
            }
            val t = txThread
            txThread = null
            if (t != null && t !== Thread.currentThread()) {
                t.interrupt()
                runCatching { t.join(500L) }
            }
            lock.withLock {
                queue.clear()
                bufferPool.clear()
            }
        }
    }

    companion object {
        const val MIME_AVC = "video/avc"
        const val MIME_HEVC = "video/hevc"
        const val MIN_BITRATE_BPS = 500_000
        const val DEFAULT_BITRATE_BPS = 24_000_000
        const val MAX_BITRATE_BPS = 65_000_000
        const val MIN_TARGET_FPS = 15
        const val MAX_TARGET_FPS = 240
        internal const val MAX_PENDING_VIDEO_FRAMES = 4
        internal const val DIRECT_UDP_QUEUE_SLOTS = 2
        internal const val FIRST_FRAME_NUDGE_MS = 600L
        internal const val FIRST_FRAME_WATCHDOG_MS = 1_200L
        internal const val MAX_FIRST_FRAME_RECOVERIES = 2
        private const val MIRROR_RECREATE_MIN_GAP_MS = 50L
        private val mirrorNameCounter = AtomicInteger(0)
        private const val KEY_MAX_FPS_TO_ENCODER = "max-fps-to-encoder"
        private const val KEY_QTI_LOW_LATENCY = "vendor.qti-ext-enc-low-latency.enable"
        private const val DEFAULT_I_FRAME_INTERVAL_SEC = 10
        private const val REPEAT_FRAME_DELAY_US = 33_333L
        private const val DEQUEUE_TIMEOUT_US = 25_000L
        private const val MAX_CONSECUTIVE_ERRORS = 4
        private const val AUTO_IDR_COALESCE_MS = 120L
        private const val BITRATE_UP_MIN_INTERVAL_MS = 1_500L
        private const val BITRATE_DOWN_MIN_INTERVAL_MS = 1_000L
        private const val DIAG_LOG_FRAME_INTERVAL = 300L
        private const val MAX_PLAUSIBLE_CAPTURE_LATENCY_US = 5_000_000L
        private val SIZE_FALLBACKS = intArrayOf(7680, 5120, 3840, 2560, 1920, 1600, 1280, 1024, 800)

        fun hasHardwareEncoder(mime: String): Boolean = findBestEncoderName(mime, requireHardware = true) != null

        fun findBestEncoderName(mime: String, requireHardware: Boolean = false): String? {
            return try {
                val infos = MediaCodecList(MediaCodecList.REGULAR_CODECS).codecInfos
                var bestName: String? = null
                var bestScore = Int.MIN_VALUE
                for (info in infos) {
                    if (!info.isEncoder) continue
                    val supported = info.supportedTypes.any { it.equals(mime, ignoreCase = true) }
                    if (!supported) continue
                    val name = info.name
                    val isSw = name.startsWith("c2.android.", ignoreCase = true) ||
                        name.startsWith("OMX.google.", ignoreCase = true) ||
                        (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q && !info.isHardwareAccelerated)
                    if (requireHardware && isSw) continue

                    var score = if (isSw) 0 else 100
                    if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
                        val caps = runCatching { info.getCapabilitiesForType(mime) }.getOrNull()
                        if (caps != null && caps.isFeatureSupported(MediaCodecInfo.CodecCapabilities.FEATURE_LowLatency)) {
                            score += 20
                        }
                    }
                    if (name.startsWith("c2.", ignoreCase = true)) {
                        score += 10
                    }
                    if (score > bestScore) {
                        bestScore = score
                        bestName = name
                    }
                }
                bestName
            } catch (_: Throwable) {
                null
            }
        }

        @Throws(IOException::class)
        private fun createPreferredEncoder(mime: String): MediaCodec {
            val best = findBestEncoderName(mime, requireHardware = false)
            return if (best != null) {
                MediaCodec.createByCodecName(best)
            } else {
                MediaCodec.createEncoderByType(mime)
            }
        }

        internal fun nextMirrorDisplayName(seq: Int): String = "fastcontrol_shell_$seq"

        internal fun evaluateFirstFrameWatchdog(
            elapsedMs: Long,
            sentPicture: Boolean,
            screenInteractive: Boolean,
            nudgeSent: Boolean,
        ): WatchdogAction {
            if (sentPicture || !screenInteractive) return WatchdogAction.NONE
            if (elapsedMs >= FIRST_FRAME_WATCHDOG_MS) return WatchdogAction.RECOVER
            if (!nudgeSent && elapsedMs >= FIRST_FRAME_NUDGE_MS) return WatchdogAction.NUDGE
            return WatchdogAction.NONE
        }

        internal fun shouldFallbackFromRefreshConfig(
            usedRefreshConfig: Boolean,
            targetFps: Int,
            recoveryAttempt: Int,
        ): Boolean {
            if (!usedRefreshConfig) return false
            if (targetFps <= 60) return true
            return recoveryAttempt >= 2
        }

        internal fun selectOperatingRate(targetFps: Int, hwMaxFps: Double): Int {
            val safeTarget = targetFps.coerceIn(MIN_TARGET_FPS, MAX_TARGET_FPS)
            if (hwMaxFps <= 0.0) return safeTarget
            val hwFloor = floor(hwMaxFps).toInt().coerceIn(MIN_TARGET_FPS, MAX_TARGET_FPS)
            return max(safeTarget, hwFloor)
        }

        /**
         * Selects an encoder FPS guaranteed not to exceed the hardware VideoCapabilities
         * macroblock/pixel-rate ceiling for the chosen native size. Reserves 10% silicon
         * headroom on Qualcomm `c2.qti.*` encoders above 60 fps (snapping 90..95 -> 90 fps so
         * SM7325 `hwMax=102` runs cleanly at 90 fps without pipeline saturation), while flagship
         * chips (`hwMax >= 134`) run full 120-240 fps.
         */
        internal fun selectSupportedFps(
            requestedFps: Int,
            hwMaxFps: Double,
            sizeAndRateSupported: Boolean,
            isQtiCodec: Boolean,
        ): Int {
            var fps = requestedFps.coerceIn(MIN_TARGET_FPS, MAX_TARGET_FPS)
            if (hwMaxFps > 0.0) {
                val maxSupported = floor(hwMaxFps).toInt().coerceAtLeast(MIN_TARGET_FPS)
                val effectiveMax = if (isQtiCodec && maxSupported > 60) {
                    val safeMax = floor(maxSupported * 0.90).toInt().coerceAtLeast(60)
                    when {
                        safeMax in 90..95 -> 90
                        safeMax < 90 -> 60
                        else -> safeMax
                    }
                } else {
                    maxSupported
                }
                if (!sizeAndRateSupported || fps > effectiveMax) {
                    fps = min(fps, effectiveMax)
                }
            } else if (!sizeAndRateSupported && fps > 60) {
                fps = 60
            }
            return fps.coerceIn(MIN_TARGET_FPS, MAX_TARGET_FPS)
        }

        /**
         * Hysteresis and cooldown gate preventing ABR bitrate jitter from spamming
         * `MediaCodec.setParameters(VIDEO_BITRATE)` and triggering Qualcomm `coded.init-data` stalls.
         * Enforces >= 15% relative change and cooldown on both downward (>= 1000 ms) and upward (>= 1500 ms) steps.
         */
        internal fun shouldApplyBitrateUpdate(
            currentBps: Int,
            requestedBps: Int,
            elapsedSinceLastMs: Long,
        ): Boolean {
            if (currentBps <= 0) return true
            if (requestedBps == currentBps) return false
            val deltaRatio = abs(requestedBps - currentBps).toDouble() / currentBps.toDouble()
            if (deltaRatio < 0.15) return false
            return if (requestedBps < currentBps) {
                elapsedSinceLastMs >= BITRATE_DOWN_MIN_INTERVAL_MS
            } else {
                elapsedSinceLastMs >= BITRATE_UP_MIN_INTERVAL_MS
            }
        }

        /**
         * Computes capture-to-dequeue latency in microseconds by matching the codec's
         * `BufferInfo.presentationTimeUs` against either `CLOCK_MONOTONIC` (`nanoTime`)
         * or `CLOCK_BOOTTIME` (`elapsedRealtimeNanos`). Returns `-1` if unavailable.
         */
        internal fun computeCaptureToDequeueUs(
            codecPtsUs: Long,
            monoNowUs: Long,
            bootNowUs: Long,
        ): Long {
            if (codecPtsUs <= 0L) return -1L
            val monoDelta = monoNowUs - codecPtsUs
            if (monoDelta in 0L..MAX_PLAUSIBLE_CAPTURE_LATENCY_US) {
                return monoDelta
            }
            val bootDelta = bootNowUs - codecPtsUs
            if (bootDelta in 0L..MAX_PLAUSIBLE_CAPTURE_LATENCY_US) {
                return bootDelta
            }
            return -1L
        }

        /**
         * Preserves native portrait/landscape orientation inside an optional max bounding box
         * (with `0, 0` meaning full native physical resolution) and aligns both dimensions to
         * the encoder alignment requirements with no arbitrary ceiling.
         */
        internal fun computeEncodeSize(
            dispW: Int,
            dispH: Int,
            maxW: Int,
            maxH: Int,
            alignment: Int,
        ): Pair<Int, Int> = computeEncodeSize(dispW, dispH, maxW, maxH, alignment, alignment)

        internal fun computeEncodeSize(
            dispW: Int,
            dispH: Int,
            maxW: Int,
            maxH: Int,
            widthAlignment: Int,
            heightAlignment: Int,
        ): Pair<Int, Int> {
            val safeAlignW = max(2, widthAlignment)
            val safeAlignH = max(2, heightAlignment)
            var outW = dispW.toDouble()
            var outH = dispH.toDouble()

            if (maxW > 0 || maxH > 0) {
                val longCap = max(maxW, maxH).toDouble()
                val shortCap = min(maxW, maxH).toDouble()
                val dispLong = max(dispW, dispH).toDouble()
                val dispShort = min(dispW, dispH).toDouble()

                var scale = 1.0
                if (longCap > 0.0 && dispLong > longCap) {
                    scale = min(scale, longCap / dispLong)
                }
                if (shortCap > 0.0 && dispShort > shortCap) {
                    scale = min(scale, shortCap / dispShort)
                }
                outW *= scale
                outH *= scale
            }

            val alignedW = max(safeAlignW, (outW.roundToInt() / safeAlignW) * safeAlignW)
            val alignedH = max(safeAlignH, (outH.roundToInt() / safeAlignH) * safeAlignH)
            return alignedW to alignedH
        }

        /**
         * Clamps an encode size strictly to a hardware encoder's reported VideoCapabilities
         * upper bounds while preserving aspect ratio and alignment.
         */
        internal fun clampToHardwareLimits(
            width: Int,
            height: Int,
            hwMaxW: Int,
            hwMaxH: Int,
            widthAlignment: Int,
            heightAlignment: Int,
        ): Pair<Int, Int> {
            val safeAlignW = max(2, widthAlignment)
            val safeAlignH = max(2, heightAlignment)
            if (hwMaxW <= 0 || hwMaxH <= 0 || (width <= hwMaxW && height <= hwMaxH)) {
                return width to height
            }
            val scale = min(hwMaxW.toDouble() / width.toDouble(), hwMaxH.toDouble() / height.toDouble())
            val clampedW = max(safeAlignW, ((width * scale).roundToInt() / safeAlignW) * safeAlignW)
                .coerceAtMost((hwMaxW / safeAlignW) * safeAlignW)
            val clampedH = max(safeAlignH, ((height * scale).roundToInt() / safeAlignH) * safeAlignH)
                .coerceAtMost((hwMaxH / safeAlignH) * safeAlignH)
            return clampedW to clampedH
        }

        internal fun pickSmallerSizeCap(
            dispW: Int,
            dispH: Int,
            currentCap: Int,
            attemptedEdge: Int = 0,
        ): Int {
            val ref = when {
                currentCap > 0 -> currentCap
                attemptedEdge > 0 -> attemptedEdge
                else -> max(dispW, dispH)
            }
            for (v in SIZE_FALLBACKS) {
                if (v < ref) return v
            }
            return 0
        }

        internal fun containsConfigNal(codecType: Int, data: ByteArray, offset: Int, len: Int): Boolean {
            val end = offset + len
            var i = offset
            while (i + 3 < end) {
                if (data[i] == 0.toByte() && data[i + 1] == 0.toByte()) {
                    val nalStart = when {
                        data[i + 2] == 1.toByte() -> i + 3
                        i + 3 < end && data[i + 2] == 0.toByte() && data[i + 3] == 1.toByte() -> i + 4
                        else -> -1
                    }
                    if (nalStart in (offset + 1) until end) {
                        val b0 = data[nalStart].toInt() and 0xFF
                        if (codecType == ShellProtocol.CODEC_HEVC) {
                            val nalType = (b0 shr 1) and 0x3F
                            if (nalType == 32 || nalType == 33) return true
                        } else {
                            val nalType = b0 and 0x1F
                            if (nalType == 7) return true
                        }
                        i = nalStart + 1
                        continue
                    }
                }
                i++
            }
            return false
        }

        internal fun containsConfigNal(codecType: Int, buf: ByteBuffer, offset: Int, len: Int): Boolean {
            val end = offset + len
            var i = offset
            while (i + 3 < end) {
                if (buf.get(i) == 0.toByte() && buf.get(i + 1) == 0.toByte()) {
                    val nalStart = when {
                        buf.get(i + 2) == 1.toByte() -> i + 3
                        i + 3 < end && buf.get(i + 2) == 0.toByte() && buf.get(i + 3) == 1.toByte() -> i + 4
                        else -> -1
                    }
                    if (nalStart in (offset + 1) until end) {
                        val b0 = buf.get(nalStart).toInt() and 0xFF
                        if (codecType == ShellProtocol.CODEC_HEVC) {
                            val nalType = (b0 shr 1) and 0x3F
                            if (nalType == 32 || nalType == 33) return true
                        } else {
                            val nalType = b0 and 0x1F
                            if (nalType == 7) return true
                        }
                        i = nalStart + 1
                        continue
                    }
                }
                i++
            }
            return false
        }

        private fun extractConfigNals(codecType: Int, data: ByteArray, len: Int): ByteArray? {
            val starts = ArrayList<Pair<Int, Int>>(6)
            var i = 0
            while (i + 3 < len) {
                if (data[i] == 0.toByte() && data[i + 1] == 0.toByte()) {
                    if (data[i + 2] == 1.toByte()) {
                        starts.add(i to (i + 3))
                        i += 3
                        continue
                    } else if (i + 3 < len && data[i + 2] == 0.toByte() && data[i + 3] == 1.toByte()) {
                        starts.add(i to (i + 4))
                        i += 4
                        continue
                    }
                }
                i++
            }
            if (starts.isEmpty()) return null
            val out = java.io.ByteArrayOutputStream()
            for (idx in starts.indices) {
                val scStart = starts[idx].first
                val nalStart = starts[idx].second
                val nalEnd = if (idx + 1 < starts.size) starts[idx + 1].first else len
                if (nalStart >= nalEnd) continue
                val b0 = data[nalStart].toInt() and 0xFF
                val isParamSet = if (codecType == ShellProtocol.CODEC_HEVC) {
                    val nalType = (b0 shr 1) and 0x3F
                    nalType == 32 || nalType == 33 || nalType == 34
                } else {
                    val nalType = b0 and 0x1F
                    nalType == 7 || nalType == 8
                }
                if (isParamSet) {
                    out.write(data, scStart, nalEnd - scStart)
                }
            }
            return if (out.size() > 0) out.toByteArray() else null
        }
    }
}
