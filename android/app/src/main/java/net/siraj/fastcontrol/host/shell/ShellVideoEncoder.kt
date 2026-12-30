package net.siraj.fastcontrol.host.shell

import android.media.MediaCodec
import android.media.MediaCodecInfo
import android.media.MediaCodecList
import android.media.MediaFormat
import android.os.Build
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.os.SystemClock
import android.view.Surface
import java.io.IOException
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicReference
import kotlin.math.max
import kotlin.math.min
import kotlin.math.roundToInt

/**
 * Zero-copy hardware `MediaCodec` Surface encoder targeting up to 120 fps.
 * Tears down VirtualDisplay and MediaCodec completely when stopped (0% idle CPU).
 */
internal class ShellVideoEncoder(
    private val writer: ShellProtocol.FrameWriter,
    private val onDisplayInfoChanged: (ShellProtocol.DisplayInfoMsg) -> Unit,
    private val onError: (Int, String) -> Unit,
) {
    private val running = AtomicBoolean(false)
    private val resetPending = AtomicBoolean(false)
    private val pendingScreenOffOnStart = AtomicBoolean(false)
    private val activeConfig = AtomicReference<ShellProtocol.VideoStartMsg?>(null)
    private val liveCodec = AtomicReference<MediaCodec?>(null)
    private val frameCounter = AtomicInteger(0)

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

    fun isRunning(): Boolean = running.get()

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
        try {
            val params = Bundle().apply {
                putInt(MediaCodec.PARAMETER_KEY_VIDEO_BITRATE, clamped)
            }
            codec.setParameters(params)
        } catch (t: Throwable) {
            ShellLog.w("setBitrate failed: ${t.message}")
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
        // Prepare a Looper on this thread to prevent OEM MediaCodec deadlocks (e.g. Meizu).
        if (Looper.myLooper() == null) {
            Looper.prepare()
        }

        var maxSizeCapOverride = 0
        var lastAttemptEdge = 0
        var consecutiveErrors = 0

        try {
            while (running.get()) {
                val wasReset = resetPending.getAndSet(false)
                if (wasReset) {
                    maxSizeCapOverride = 0
                    consecutiveErrors = 0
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
                val mime = if (codecType == ShellProtocol.CODEC_HEVC) MIME_HEVC else MIME_AVC
                val targetFps = (if (cfg.targetFps > 0) cfg.targetFps else dispInfo.maxRefreshHz).coerceIn(15, 120)
                val requestedBitrate = (if (cfg.bitrateBps > 0) cfg.bitrateBps else 8_000_000)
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
                var started = false

                try {
                    codec = createPreferredEncoder(mime)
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
                    lastAttemptEdge = max(encW, encH)

                    val bitrate = runCatching {
                        val maxHwBps = caps?.bitrateRange?.upper ?: MAX_BITRATE_BPS
                        requestedBitrate.coerceAtMost(max(MIN_BITRATE_BPS, maxHwBps))
                    }.getOrDefault(requestedBitrate)

                    configureEncoderWithFallbacks(codec, mime, encW, encH, bitrate, targetFps, lowLatency)
                    inputSurface = codec.createInputSurface()
                    mirrorHandle = ShellDisplayControl.createMirrorDisplay(
                        name = "fastcontrol_shell",
                        targetWidth = encW,
                        targetHeight = encH,
                        displayInfo = dispInfo,
                        surface = inputSurface,
                    )

                    codec.start()
                    started = true
                    liveCodec.set(codec)
                    ShellLog.i(
                        "Video started: ${encW}x${encH} @ ${targetFps}fps ${bitrate / 1000}kbps " +
                            "codec=${codec.name} dm=${mirrorHandle.usingDisplayManager}",
                    )

                    val producedFrame = drainEncoder(codec, encW, encH, codecType, dispInfo.rotation)
                    if (producedFrame) {
                        consecutiveErrors = 0
                    }
                } catch (ioe: IOException) {
                    ShellLog.w("Video socket write ended: ${ioe.message}")
                    running.set(false)
                    break
                } catch (t: Throwable) {
                    if (!running.get()) break
                    consecutiveErrors++
                    ShellLog.e("Video encode error (attempt=$consecutiveErrors)", t)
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
                } finally {
                    liveCodec.set(null)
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
                }
            }
        } finally {
            unregisterDisplayWatch()
            running.set(false)
        }
    }

    @Throws(IOException::class)
    private fun drainEncoder(
        codec: MediaCodec,
        width: Int,
        height: Int,
        codecType: Int,
        rotation: Int,
    ): Boolean {
        val info = MediaCodec.BufferInfo()
        var cachedConfig: ByteArray? = null
        var scratch = ByteArray(256 * 1024)
        var sentPicture = false

        while (running.get() && !resetPending.get()) {
            val outIdx = codec.dequeueOutputBuffer(info, DEQUEUE_TIMEOUT_US)
            if (outIdx == MediaCodec.INFO_TRY_AGAIN_LATER) {
                continue
            }
            if (outIdx == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED) {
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
                        if (scratch.size < info.size) {
                            scratch = ByteArray(max(info.size, scratch.size * 2))
                        }
                        buf.position(info.offset)
                        buf.limit(info.offset + info.size)
                        buf.get(scratch, 0, info.size)

                        if (isConfig && !isKey) {
                            cachedConfig = scratch.copyOf(info.size)
                        } else {
                            val hasEmbeddedConfig = isConfig || containsConfigNal(codecType, scratch, 0, info.size)
                            if (isConfig) {
                                cachedConfig = extractConfigNals(codecType, scratch, info.size) ?: cachedConfig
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

                            val nowUs = SystemClock.elapsedRealtimeNanos() / 1000L
                            val ptsUs = if (nowUs > lastPtsUs) nowUs else lastPtsUs + 1L
                            lastPtsUs = ptsUs
                            val frameId = frameCounter.incrementAndGet()

                            writer.writeVideoFrame(
                                frameId = frameId,
                                ptsUs = ptsUs,
                                width = width,
                                height = height,
                                codec = codecType,
                                flags = outFlags,
                                rotation = rotation,
                                prefix = prefix,
                                data = scratch,
                                dataOffset = 0,
                                dataLength = info.size,
                            )
                            sentPicture = true
                        }
                    }
                }
                if (isEos) break
            } finally {
                codec.releaseOutputBuffer(outIdx, false)
            }
        }
        return sentPicture
    }

    private fun configureEncoderWithFallbacks(
        codec: MediaCodec,
        mime: String,
        width: Int,
        height: Int,
        bitrate: Int,
        targetFps: Int,
        lowLatency: Boolean,
    ) {
        try {
            val fullFormat = buildFormat(mime, width, height, bitrate, targetFps, lowLatency, includeAdvancedKeys = true)
            codec.configure(fullFormat, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE)
        } catch (firstErr: Throwable) {
            ShellLog.w("Encoder rejected full low-latency keys, retrying safe profile: ${firstErr.message}")
            runCatching { codec.reset() }
            val safeFormat = buildFormat(mime, width, height, bitrate, targetFps, lowLatency = false, includeAdvancedKeys = false)
            codec.configure(safeFormat, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE)
        }
    }

    private fun buildFormat(
        mime: String,
        width: Int,
        height: Int,
        bitrate: Int,
        targetFps: Int,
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
        fmt.setInteger(MediaFormat.KEY_PRIORITY, 0)
        fmt.setInteger(MediaFormat.KEY_LATENCY, 1)
        fmt.setFloat(KEY_MAX_FPS_TO_ENCODER, targetFps.toFloat())

        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
            fmt.setInteger(MediaFormat.KEY_MAX_B_FRAMES, 0)
        }
        if (includeAdvancedKeys) {
            fmt.setInteger(MediaFormat.KEY_OPERATING_RATE, targetFps)
            if (lowLatency && Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
                fmt.setInteger(MediaFormat.KEY_LOW_LATENCY, 1)
            }
        }
        return fmt
    }

    companion object {
        const val MIME_AVC = "video/avc"
        const val MIME_HEVC = "video/hevc"
        const val MIN_BITRATE_BPS = 500_000
        const val MAX_BITRATE_BPS = 65_000_000
        private const val KEY_MAX_FPS_TO_ENCODER = "max-fps-to-encoder"
        private const val DEFAULT_I_FRAME_INTERVAL_SEC = 10
        private const val REPEAT_FRAME_DELAY_US = 100_000L
        private const val DEQUEUE_TIMEOUT_US = 25_000L
        private const val MAX_CONSECUTIVE_ERRORS = 4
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
