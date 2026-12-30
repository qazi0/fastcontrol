package net.siraj.fastcontrol.video

import android.content.Context
import android.media.MediaCodec
import android.media.MediaCodecInfo
import android.media.MediaCodecList
import android.media.MediaFormat
import android.os.Build
import android.os.Handler
import android.os.HandlerThread
import android.os.PerformanceHintManager
import android.os.Process
import android.util.Log
import android.view.Surface
import net.siraj.fastcontrol.bridge.MdConstants
import java.nio.ByteBuffer
import java.util.ArrayDeque
import java.util.HashMap
import java.util.concurrent.CountDownLatch
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicLong

internal data class QueuedEncodedFrame(
    val data: ByteArray,
    val ptsUs: Long,
    val codecType: Int,
    val width: Int,
    val height: Int,
    val flags: Int,
    val frameId: Int = 0,
)

internal enum class QueueInputResult {
    QUEUED,
    TRY_LATER,
    FATAL_ERROR,
}

internal enum class DrainResult {
    OK,
    FATAL_ERROR,
}

internal interface VideoDecoderBackend {
    val isConfigured: Boolean
    val isAsync: Boolean get() = false
    fun setAsyncHooks(
        onInputAvailable: () -> Unit,
        onOutputReady: (ptsUs: Long) -> Boolean,
        onFormatSizeChanged: (Int, Int) -> Unit,
        onError: () -> Unit,
    ) {}
    fun configure(
        surface: Any,
        codecType: Int,
        width: Int,
        height: Int,
        csd0: ByteArray?,
        csd1: ByteArray?,
    ): Boolean

    fun flush(): Boolean
    fun queueInput(bytes: ByteArray, ptsUs: Long, codecFlags: Int): QueueInputResult
    fun drainLatest(
        allowRender: () -> Boolean,
        onRenderedPts: (Long) -> Unit,
        onFormatSizeChanged: (Int, Int) -> Unit,
        firstDequeueTimeoutUs: Long = 0L,
    ): DrainResult

    fun release()
}

/**
 * Single-owner-thread video decoder state machine enforcing:
 * - Bounded FIFO compressed-frame queue preserving predictive P-frame dependencies
 * - CSD scoped strictly to (codecType, width, height, streamGeneration)
 * - Strict drain-error abort and reference-frame continuity guard
 * - Atomic surfaceGeneration gating so a dying Surface is never rendered to
 */
internal class VideoDecoderCore(
    private val backend: VideoDecoderBackend,
    private val onDecodeLatencyUs: (Int) -> Unit,
    private val onVideoDimensionsChanged: (Int, Int) -> Unit,
    private val onRequestKeyframe: () -> Unit,
    private val nanoTimeProvider: () -> Long = { System.nanoTime() },
) {
    private val queueLock = Any()
    private val frameQueue = ArrayDeque<QueuedEncodedFrame>(MAX_PENDING_FRAMES)
    private var overflowRequestedKeyframe: Boolean = false

    val surfaceGeneration = AtomicLong(0L)

    private var activeSurface: Any? = null
    private var activeSurfaceGen: Long = 0L
    private var streamGeneration: Long = 0L
    private var configuredCodecType: Int = 0
    private var configuredWidth: Int = 0
    private var configuredHeight: Int = 0

    private var csdCodecType: Int = 0
    private var csdWidth: Int = 0
    private var csdHeight: Int = 0
    private var csdStreamGen: Long = 0L
    private var cachedCsd0: ByteArray? = null
    private var cachedCsd1: ByteArray? = null

    private var waitingForKeyframe: Boolean = true
    private var needsCsdResendAfterFlush: Boolean = false
    private var lastDecodedFrameId: Int = 0
    private var lastIdrRequestNs: Long = 0L
    private val submitTimesNs = HashMap<Long, Long>(32)
    var inFlightFrames: Int = 0
        private set

    init {
        if (backend.isAsync) {
            backend.setAsyncHooks(
                onInputAvailable = { processQueueOnOwner() },
                onOutputReady = { ptsUs ->
                    inFlightFrames = (inFlightFrames - 1).coerceAtLeast(0)
                    val submitNs = submitTimesNs.remove(ptsUs)
                    if (submitNs != null) {
                        val decodeUs = ((nanoTimeProvider() - submitNs) / 1_000L).toInt()
                        if (decodeUs in 0..500_000) {
                            onDecodeLatencyUs(decodeUs)
                        }
                    }
                    activeSurface != null && activeSurfaceGen == surfaceGeneration.get()
                },
                onFormatSizeChanged = { w, h ->
                    if (w > 0 && h > 0) {
                        onVideoDimensionsChanged(w, h)
                    }
                },
                onError = { recoverDecoderOnOwner() },
            )
        }
    }

    fun enqueueFrame(
        data: ByteArray,
        ptsUs: Long,
        codecType: Int,
        width: Int,
        height: Int,
        flags: Int,
        frameId: Int = 0,
    ): Boolean {
        val isKeyframe = (flags and (MdConstants.VIDEO_FLAG_KEYFRAME or MdConstants.VIDEO_FLAG_CONFIG)) != 0
        synchronized(queueLock) {
            if (isKeyframe) {
                frameQueue.clear()
                overflowRequestedKeyframe = false
                frameQueue.addLast(QueuedEncodedFrame(data, ptsUs, codecType, width, height, flags, frameId))
                return true
            }
            if (overflowRequestedKeyframe) {
                return false
            }
            if (frameQueue.size >= MAX_PENDING_FRAMES) {
                frameQueue.clear()
                overflowRequestedKeyframe = true
                return true
            }
            frameQueue.addLast(QueuedEncodedFrame(data, ptsUs, codecType, width, height, flags, frameId))
            return true
        }
    }

    fun clearQueue() {
        synchronized(queueLock) {
            frameQueue.clear()
            overflowRequestedKeyframe = false
        }
    }

    fun clearCachedCsdOnOwner() {
        csdCodecType = 0
        csdWidth = 0
        csdHeight = 0
        csdStreamGen = 0L
        cachedCsd0 = null
        cachedCsd1 = null
    }

    fun attachSurfaceOnOwner(surface: Any, gen: Long, isValid: Boolean) {
        if (!isValid || gen != surfaceGeneration.get()) return
        if (activeSurface === surface && backend.isConfigured) {
            activeSurfaceGen = gen
            return
        }
        activeSurface = surface
        activeSurfaceGen = gen
        streamGeneration++
        releaseBackendOnOwner()
        clearCachedCsdOnOwner()
        clearQueue()
        waitingForKeyframe = true
        onRequestKeyframe()
    }

    fun detachSurfaceOnOwner() {
        activeSurface = null
        streamGeneration++
        releaseBackendOnOwner()
        clearCachedCsdOnOwner()
        clearQueue()
        waitingForKeyframe = true
    }

    fun resetForResumeOnOwner() {
        streamGeneration++
        clearQueue()
        clearCachedCsdOnOwner()
        if (backend.isConfigured) {
            releaseBackendOnOwner()
        }
        waitingForKeyframe = true
        lastDecodedFrameId = 0
        lastIdrRequestNs = 0L
        submitTimesNs.clear()
        inFlightFrames = 0
    }

    fun processQueueOnOwner() {
        while (true) {
            var didOverflow = false
            val frame: QueuedEncodedFrame? = synchronized(queueLock) {
                if (overflowRequestedKeyframe) {
                    overflowRequestedKeyframe = false
                    didOverflow = true
                    null
                } else {
                    frameQueue.pollFirst()
                }
            }

            if (didOverflow) {
                waitingForKeyframe = true
                onRequestKeyframe()
                return
            }
            if (frame == null) {
                return
            }

            val surface = activeSurface ?: return
            if (activeSurfaceGen != surfaceGeneration.get()) {
                return
            }

            if (!processSingleFrameOnOwner(surface, frame)) {
                return
            }
        }
    }

    private fun processSingleFrameOnOwner(surface: Any, frame: QueuedEncodedFrame): Boolean {
        val csdScopeMismatch = csdCodecType != 0 && (
            csdCodecType != frame.codecType ||
                csdWidth != frame.width ||
                csdHeight != frame.height ||
                csdStreamGen != streamGeneration
            )
        if (csdScopeMismatch) {
            clearCachedCsdOnOwner()
        }

        val parsed = AnnexBConfigParser.parse(frame.codecType, frame.data, frame.data.size)
        val csdChanged = parsed.hasConfig && (
            !parsed.csd0.contentEquals(cachedCsd0) ||
                !parsed.csd1.contentEquals(cachedCsd1)
            )
        if (parsed.hasConfig) {
            csdCodecType = frame.codecType
            csdWidth = frame.width
            csdHeight = frame.height
            csdStreamGen = streamGeneration
            cachedCsd0 = parsed.csd0
            cachedCsd1 = if (frame.codecType == MdConstants.CODEC_H264) parsed.csd1 else null
        }

        val isKeyframe = parsed.hasIdr || ((frame.flags and MdConstants.VIDEO_FLAG_KEYFRAME) != 0)
        val hasCompleteCsdForFrame = csdCodecType == frame.codecType &&
            csdWidth == frame.width &&
            csdHeight == frame.height &&
            csdStreamGen == streamGeneration &&
            cachedCsd0 != null &&
            (frame.codecType == MdConstants.CODEC_HEVC || cachedCsd1 != null)

        val needsReconfigure = !backend.isConfigured ||
            configuredCodecType != frame.codecType ||
            configuredWidth != frame.width ||
            configuredHeight != frame.height ||
            (csdChanged && isKeyframe)

        if (needsReconfigure) {
            if (!hasCompleteCsdForFrame) {
                if (backend.isConfigured &&
                    (configuredCodecType != frame.codecType ||
                        configuredWidth != frame.width ||
                        configuredHeight != frame.height)
                ) {
                    releaseBackendOnOwner()
                }
                waitingForKeyframe = true
                onRequestKeyframe()
                return false
            }
            if (!isKeyframe && !parsed.hasConfig) {
                if (!waitingForKeyframe) {
                    waitingForKeyframe = true
                    onRequestKeyframe()
                }
                return true
            }
            val c1ForConfigure = if (frame.codecType == MdConstants.CODEC_H264) cachedCsd1 else null
            releaseBackendOnOwner()
            if (!backend.configure(surface, frame.codecType, frame.width, frame.height, cachedCsd0, c1ForConfigure)) {
                waitingForKeyframe = true
                onRequestKeyframe()
                return false
            }
            configuredCodecType = frame.codecType
            configuredWidth = frame.width
            configuredHeight = frame.height
            needsCsdResendAfterFlush = false
            inFlightFrames = 0
            submitTimesNs.clear()
            onVideoDimensionsChanged(frame.width, frame.height)
        }

        if (!backend.isConfigured) {
            return false
        }

        if (!drainOutputsOnOwner()) {
            return false
        }

        if (needsCsdResendAfterFlush) {
            if (!hasCompleteCsdForFrame) {
                waitingForKeyframe = true
                onRequestKeyframe()
                return false
            }
            if (!resendCachedCsdOnOwner(frame.codecType)) {
                recoverDecoderOnOwner()
                return false
            }
            needsCsdResendAfterFlush = false
        }

        if (waitingForKeyframe && !isKeyframe) {
            return true
        }

        if (!isKeyframe && lastDecodedFrameId != 0 && frame.frameId != 0 &&
            !isConsecutiveFrameId(lastDecodedFrameId, frame.frameId)
        ) {
            waitingForKeyframe = true
            requestKeyframeRateLimitedOnOwner()
            return true
        }

        val payload = if (isKeyframe && parsed.hasIdr) {
            frame.data
        } else if (parsed.pictureData.isNotEmpty()) {
            parsed.pictureData
        } else if (parsed.hasConfig) {
            return true
        } else {
            frame.data
        }

        val codecFlags = if (isKeyframe) MediaCodec.BUFFER_FLAG_KEY_FRAME else 0
        when (backend.queueInput(payload, frame.ptsUs, codecFlags)) {
            QueueInputResult.QUEUED -> {
                if (submitTimesNs.size > 64) {
                    submitTimesNs.clear()
                }
                submitTimesNs[frame.ptsUs] = nanoTimeProvider()
                inFlightFrames++
                if (frame.frameId != 0) {
                    lastDecodedFrameId = frame.frameId
                }
                if (isKeyframe) {
                    waitingForKeyframe = false
                }
                return if (backend.isAsync) true else drainOutputsOnOwner(waitForFirstUs = 1500L)
            }
            QueueInputResult.TRY_LATER -> {
                if (backend.isAsync) {
                    // Put frame back at the head until onInputBufferAvailable fires (~0.5 ms later).
                    val requeued = synchronized(queueLock) {
                        if (frameQueue.size < MAX_PENDING_FRAMES) {
                            frameQueue.addFirst(frame)
                            true
                        } else {
                            false
                        }
                    }
                    if (requeued) {
                        return false
                    }
                }
                waitingForKeyframe = true
                requestKeyframeRateLimitedOnOwner(force = true)
                return false
            }
            QueueInputResult.FATAL_ERROR -> {
                recoverDecoderOnOwner()
                return false
            }
        }
    }

    private fun resendCachedCsdOnOwner(codecType: Int): Boolean {
        if (csdCodecType != codecType || csdStreamGen != streamGeneration) return false
        val c0 = cachedCsd0 ?: return false
        if (backend.queueInput(c0, 0L, MediaCodec.BUFFER_FLAG_CODEC_CONFIG) != QueueInputResult.QUEUED) {
            return false
        }
        if (codecType == MdConstants.CODEC_H264) {
            val c1 = cachedCsd1 ?: return false
            if (backend.queueInput(c1, 0L, MediaCodec.BUFFER_FLAG_CODEC_CONFIG) != QueueInputResult.QUEUED) {
                return false
            }
        }
        return true
    }

    fun drainOutputsOnOwner(waitForFirstUs: Long = 0L): Boolean {
        if (!backend.isConfigured) return false
        val mySurfaceGen = activeSurfaceGen
        val result = backend.drainLatest(
            allowRender = { activeSurface != null && mySurfaceGen == surfaceGeneration.get() },
            onRenderedPts = { ptsUs ->
                inFlightFrames = (inFlightFrames - 1).coerceAtLeast(0)
                val submitNs = submitTimesNs.remove(ptsUs)
                if (submitNs != null) {
                    val decodeUs = ((nanoTimeProvider() - submitNs) / 1_000L).toInt()
                    if (decodeUs in 0..500_000) {
                        onDecodeLatencyUs(decodeUs)
                    }
                }
            },
            onFormatSizeChanged = { w, h ->
                if (w > 0 && h > 0) {
                    onVideoDimensionsChanged(w, h)
                }
            },
            firstDequeueTimeoutUs = waitForFirstUs,
        )
        if (result == DrainResult.FATAL_ERROR) {
            recoverDecoderOnOwner()
            return false
        }
        return true
    }

    private fun isConsecutiveFrameId(prev: Int, curr: Int): Boolean {
        if (prev == 0 || curr == 0) return true
        val expected = if (prev == -1) 1 else prev + 1
        return curr == expected
    }

    private fun requestKeyframeRateLimitedOnOwner(force: Boolean = false) {
        val nowNs = nanoTimeProvider()
        if (force || lastIdrRequestNs == 0L || (nowNs - lastIdrRequestNs) >= IDR_REQUEST_COOLDOWN_NS) {
            lastIdrRequestNs = nowNs
            onRequestKeyframe()
        }
    }

    private fun recoverDecoderOnOwner() {
        releaseBackendOnOwner()
        waitingForKeyframe = true
        requestKeyframeRateLimitedOnOwner(force = true)
    }

    fun releaseBackendOnOwner() {
        backend.release()
        configuredCodecType = 0
        configuredWidth = 0
        configuredHeight = 0
        inFlightFrames = 0
        needsCsdResendAfterFlush = false
        lastDecodedFrameId = 0
        submitTimesNs.clear()
    }

    companion object {
        const val MAX_PENDING_FRAMES = 12
        internal const val IDR_REQUEST_COOLDOWN_NS = 600_000_000L

        /**
         * Returns the single output buffer index that should be rendered for latest-frame drain
         * (dropping all older ready frames so the decoder never builds visual backlog), or -1
         * if rendering is disallowed or no frames are ready.
         */
        internal fun selectRenderIndexForLatestDrain(readyCount: Int, allowRender: Boolean): Int {
            if (!allowRender || readyCount <= 0) return -1
            return readyCount - 1
        }
    }
}

private class AndroidMediaCodecBackend(
    private val ownerHandler: Handler,
    private val onFirstFrameRendered: () -> Unit,
) : VideoDecoderBackend {
    private var codec: MediaCodec? = null
    private var notifiedFirstFrame: Boolean = false
    private val availableInputIndices = ArrayDeque<Int>()
    private var asyncInputCb: (() -> Unit)? = null
    private var asyncOutputCb: ((Long) -> Boolean)? = null
    private var asyncFormatCb: ((Int, Int) -> Unit)? = null
    private var asyncErrorCb: (() -> Unit)? = null

    override val isConfigured: Boolean get() = codec != null
    override val isAsync: Boolean get() = true

    override fun setAsyncHooks(
        onInputAvailable: () -> Unit,
        onOutputReady: (ptsUs: Long) -> Boolean,
        onFormatSizeChanged: (Int, Int) -> Unit,
        onError: () -> Unit,
    ) {
        asyncInputCb = onInputAvailable
        asyncOutputCb = onOutputReady
        asyncFormatCb = onFormatSizeChanged
        asyncErrorCb = onError
    }

    private fun createDecoder(mime: String, codecName: String?): MediaCodec {
        return if (codecName != null) {
            MediaCodec.createByCodecName(codecName)
        } else {
            MediaCodec.createDecoderByType(mime)
        }
    }

    override fun configure(
        surface: Any,
        codecType: Int,
        width: Int,
        height: Int,
        csd0: ByteArray?,
        csd1: ByteArray?,
    ): Boolean {
        val targetSurface = surface as? Surface ?: return false
        if (!targetSurface.isValid) return false
        release()
        notifiedFirstFrame = false

        val mime = when (codecType) {
            MdConstants.CODEC_HEVC -> MediaFormat.MIMETYPE_VIDEO_HEVC
            MdConstants.CODEC_H264 -> MediaFormat.MIMETYPE_VIDEO_AVC
            else -> MediaFormat.MIMETYPE_VIDEO_HEVC
        }
        val codecName = selectBestHardwareDecoder(mime)
        data class Attempt(val name: String?, val includeVendorKeys: Boolean, val includeLowLatencyKeys: Boolean)
        val attempts = buildList {
            add(Attempt(codecName, includeVendorKeys = true, includeLowLatencyKeys = true))
            add(Attempt(codecName, includeVendorKeys = false, includeLowLatencyKeys = true))
            add(Attempt(null, includeVendorKeys = false, includeLowLatencyKeys = false))
        }
        for ((idx, attempt) in attempts.withIndex()) {
            var created: MediaCodec? = null
            try {
                created = createDecoder(mime, attempt.name)
                val activeCodec = created
                val format = buildLowLatencyFormat(
                    mime = mime,
                    width = width,
                    height = height,
                    csd0 = csd0,
                    csd1 = csd1,
                    includeVendorKeys = attempt.includeVendorKeys,
                    includeLowLatencyKeys = attempt.includeLowLatencyKeys,
                )
                activeCodec.setCallback(
                    object : MediaCodec.Callback() {
                        override fun onInputBufferAvailable(mc: MediaCodec, index: Int) {
                            if (codec !== mc || index < 0) return
                            availableInputIndices.addLast(index)
                            asyncInputCb?.invoke()
                        }

                        override fun onOutputBufferAvailable(
                            mc: MediaCodec,
                            index: Int,
                            info: MediaCodec.BufferInfo,
                        ) {
                            if (codec !== mc || index < 0) return
                            val allowRender = asyncOutputCb?.invoke(info.presentationTimeUs) ?: false
                            runCatching { mc.releaseOutputBuffer(index, allowRender) }
                        }

                        override fun onError(mc: MediaCodec, e: MediaCodec.CodecException) {
                            if (codec !== mc) return
                            Log.w(TAG, "Async MediaCodec error", e)
                            asyncErrorCb?.invoke()
                        }

                        override fun onOutputFormatChanged(mc: MediaCodec, fmt: MediaFormat) {
                            if (codec !== mc) return
                            runCatching {
                                asyncFormatCb?.invoke(
                                    fmt.getInteger(MediaFormat.KEY_WIDTH),
                                    fmt.getInteger(MediaFormat.KEY_HEIGHT),
                                )
                            }
                        }
                    },
                    ownerHandler,
                )
                activeCodec.configure(format, targetSurface, null, 0)
                runCatching {
                    activeCodec.setOnFrameRenderedListener(
                        { _, _, _ ->
                            if (codec === activeCodec && !notifiedFirstFrame) {
                                notifiedFirstFrame = true
                                onFirstFrameRendered()
                            }
                        },
                        ownerHandler,
                    )
                }
                availableInputIndices.clear()
                codec = activeCodec
                activeCodec.start()
                Log.i(
                    TAG,
                    "Hardware decoder ready (async): ${activeCodec.name} ${width}x${height} ($mime, attempt=${idx + 1})",
                )
                return true
            } catch (ex: Exception) {
                Log.w(
                    TAG,
                    "Decoder start attempt ${idx + 1}/${attempts.size} failed for $mime ${width}x${height} (codec=${attempt.name ?: "default"})",
                    ex,
                )
                codec = null
                availableInputIndices.clear()
                runCatching { created?.setOnFrameRenderedListener(null, null) }
                runCatching { created?.release() }
            }
        }
        Log.e(TAG, "All decoder attempts failed for $mime ${width}x${height}")
        codec = null
        return false
    }

    override fun flush(): Boolean {
        val active = codec ?: return false
        availableInputIndices.clear()
        return runCatching {
            active.flush()
            active.start()
            true
        }.getOrDefault(false)
    }

    override fun queueInput(bytes: ByteArray, ptsUs: Long, codecFlags: Int): QueueInputResult {
        val active = codec ?: return QueueInputResult.FATAL_ERROR
        val inIdx = availableInputIndices.pollFirst() ?: return QueueInputResult.TRY_LATER
        return try {
            val inputBuf = active.getInputBuffer(inIdx)
            if (inputBuf == null || inputBuf.capacity() < bytes.size) {
                Log.w(TAG, "Input buffer missing or undersized (${inputBuf?.capacity()} < ${bytes.size})")
                availableInputIndices.addFirst(inIdx)
                return QueueInputResult.FATAL_ERROR
            }
            inputBuf.clear()
            inputBuf.put(bytes)
            active.queueInputBuffer(inIdx, 0, bytes.size, ptsUs, codecFlags)
            QueueInputResult.QUEUED
        } catch (ex: Exception) {
            Log.w(TAG, "queueInput failed", ex)
            QueueInputResult.FATAL_ERROR
        }
    }

    override fun drainLatest(
        allowRender: () -> Boolean,
        onRenderedPts: (Long) -> Unit,
        onFormatSizeChanged: (Int, Int) -> Unit,
        firstDequeueTimeoutUs: Long,
    ): DrainResult {
        // Async MediaCodec.Callback pushes decoded outputs directly on ownerHandler with 0 ms poll lag.
        return if (codec != null) DrainResult.OK else DrainResult.FATAL_ERROR
    }

    override fun release() {
        val old = codec
        codec = null
        availableInputIndices.clear()
        notifiedFirstFrame = false
        if (old != null) {
            runCatching { old.setOnFrameRenderedListener(null, null) }
            runCatching { old.stop() }
            runCatching { old.release() }
        }
    }

    private fun buildLowLatencyFormat(
        mime: String,
        width: Int,
        height: Int,
        csd0: ByteArray?,
        csd1: ByteArray?,
        includeVendorKeys: Boolean,
        includeLowLatencyKeys: Boolean = true,
    ): MediaFormat {
        return MediaFormat.createVideoFormat(mime, width, height).apply {
            setInteger(MediaFormat.KEY_PRIORITY, 0)
            // Never set KEY_FRAME_RATE=120 here: Qualcomm c2.qti.hevc.decoder.low_latency rejects
            // 2048x1328@120fps on MediaCodec.start() with err 0xfffffff4/NO_MEMORY. Use a concrete
            // high KEY_OPERATING_RATE (240) so Qualcomm CCodec accepts and keeps Venus clocks high.
            if (includeLowLatencyKeys) {
                setInteger(MediaFormat.KEY_OPERATING_RATE, 240)
                val maxInput = (width.toLong() * height.toLong() * 3L / 2L)
                    .coerceIn(4L * 1024L * 1024L, 32L * 1024L * 1024L)
                    .toInt()
                setInteger(MediaFormat.KEY_MAX_INPUT_SIZE, maxInput)
                if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
                    setInteger(MediaFormat.KEY_MAX_B_FRAMES, 0)
                }
                if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
                    setInteger(MediaFormat.KEY_LOW_LATENCY, 1)
                }
            }
            if (includeVendorKeys) {
                setInteger("vendor.qti-ext-dec-picture-order.enable", 1)
                setInteger("vendor.qti-ext-dec-low-latency.enable", 1)
            }
            if (csd0 != null && csd0.isNotEmpty()) {
                setByteBuffer("csd-0", ByteBuffer.wrap(csd0))
            }
            if (csd1 != null && csd1.isNotEmpty()) {
                setByteBuffer("csd-1", ByteBuffer.wrap(csd1))
            }
        }
    }

    private fun selectBestHardwareDecoder(mime: String): String? {
        val list = MediaCodecList(MediaCodecList.REGULAR_CODECS).codecInfos
        var bestName: String? = null
        var bestScore = -1
        for (info in list) {
            if (info.isEncoder) continue
            if (!info.supportedTypes.any { it.equals(mime, ignoreCase = true) }) continue
            val isHw = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
                info.isHardwareAccelerated && !info.isSoftwareOnly
            } else {
                val n = info.name.lowercase()
                !n.startsWith("omx.google.") && !n.startsWith("c2.android.")
            }
            var score = if (isHw) 100 else 10
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
                runCatching {
                    val caps = info.getCapabilitiesForType(mime)
                    if (caps.isFeatureSupported(MediaCodecInfo.CodecCapabilities.FEATURE_LowLatency)) {
                        score += 50
                    }
                }
            }
            if (score > bestScore) {
                bestScore = score
                bestName = info.name
            }
        }
        return bestName
    }

    companion object {
        private const val TAG = "FastControlDecoder"
    }
}

/**
 * On-demand single-owner-thread hardware MediaCodec low-latency decoder.
 * Instantiated ONLY while Live Mac Screen is open and destroyed synchronously
 * (joining ownerThread and closing ADPF) when returning to Chat or Swarm.
 */
class LowLatencyDecoder(
    onDecodeLatencyUs: (Int) -> Unit,
    onVideoDimensionsChanged: (width: Int, height: Int) -> Unit,
    onRequestKeyframe: () -> Unit,
    onFirstFrameRendered: () -> Unit = {},
    context: Context? = null,
) {
    private val appContext = context?.applicationContext
    private val ownerThread = HandlerThread(
        "FastControl-MediaCodecOwner",
        Process.THREAD_PRIORITY_URGENT_DISPLAY,
    ).apply { start() }
    private val ownerHandler = Handler(ownerThread.looper)
    private val released = AtomicBoolean(false)
    private val workScheduled = AtomicBoolean(false)
    private var drainScheduled = false
    private var adpfSession: PerformanceHintManager.Session? = null

    init {
        val ctx = appContext
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S && ctx != null) {
            ownerHandler.post {
                if (released.get()) return@post
                runCatching {
                    val mgr = ctx.getSystemService(PerformanceHintManager::class.java)
                    adpfSession = mgr?.createHintSession(
                        intArrayOf(Process.myTid()),
                        TARGET_FRAME_BUDGET_NS,
                    )
                }
            }
        }
    }

    private val core = VideoDecoderCore(
        backend = AndroidMediaCodecBackend(
            ownerHandler = ownerHandler,
            onFirstFrameRendered = onFirstFrameRendered,
        ),
        onDecodeLatencyUs = onDecodeLatencyUs,
        onVideoDimensionsChanged = onVideoDimensionsChanged,
        onRequestKeyframe = onRequestKeyframe,
    )

    private val processRunnable = Runnable {
        workScheduled.set(false)
        if (released.get()) return@Runnable
        val startNs = System.nanoTime()
        core.processQueueOnOwner()
        reportAdpfWorkOnOwner(System.nanoTime() - startNs)
    }

    private val drainRunnable = Runnable {
        drainScheduled = false
        if (released.get()) return@Runnable
        val startNs = System.nanoTime()
        val ok = core.drainOutputsOnOwner()
        reportAdpfWorkOnOwner(System.nanoTime() - startNs)
        if (ok && core.inFlightFrames > 0) {
            scheduleDrainOnOwner()
        }
    }

    private fun reportAdpfWorkOnOwner(durationNs: Long) {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S && durationNs > 0L) {
            runCatching { adpfSession?.reportActualWorkDuration(durationNs) }
        }
    }

    fun attachSurface(newSurface: Surface) {
        if (released.get()) return
        val gen = core.surfaceGeneration.incrementAndGet()
        ownerHandler.post {
            if (released.get()) return@post
            if (newSurface.isValid) {
                runCatching {
                    if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
                        newSurface.setFrameRate(
                            120f,
                            Surface.FRAME_RATE_COMPATIBILITY_FIXED_SOURCE,
                            Surface.CHANGE_FRAME_RATE_ALWAYS,
                        )
                    } else if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
                        newSurface.setFrameRate(
                            120f,
                            Surface.FRAME_RATE_COMPATIBILITY_FIXED_SOURCE,
                        )
                    }
                }
            }
            core.attachSurfaceOnOwner(newSurface, gen, newSurface.isValid)
        }
    }

    fun detachSurface() {
        core.surfaceGeneration.incrementAndGet()
        if (released.get()) return
        runOnOwnerSyncUnconditional {
            ownerHandler.removeCallbacks(drainRunnable)
            drainScheduled = false
            core.detachSurfaceOnOwner()
        }
    }

    fun resetForResume() {
        if (released.get()) return
        runOnOwnerSyncUnconditional {
            if (released.get()) return@runOnOwnerSyncUnconditional
            ownerHandler.removeCallbacks(drainRunnable)
            drainScheduled = false
            core.resetForResumeOnOwner()
        }
    }

    fun release() {
        core.surfaceGeneration.incrementAndGet()
        if (!released.compareAndSet(false, true)) return
        runOnOwnerSyncUnconditional {
            ownerHandler.removeCallbacksAndMessages(null)
            drainScheduled = false
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
                runCatching { adpfSession?.close() }
                adpfSession = null
            }
            core.detachSurfaceOnOwner()
        }
        ownerThread.quitSafely()
        if (Thread.currentThread() !== ownerThread) {
            runCatching { ownerThread.join(1_000L) }
        }
    }

    fun submitFrame(
        frameData: ByteBuffer,
        ptsUs: Long,
        codecType: Int,
        width: Int,
        height: Int,
        flags: Int,
        frameId: Int = 0,
    ) {
        if (released.get() || width <= 0 || height <= 0 || frameData.remaining() <= 0) {
            return
        }
        val copy = ByteArray(frameData.remaining())
        frameData.get(copy)
        if (core.enqueueFrame(copy, ptsUs, codecType, width, height, flags, frameId)) {
            if (workScheduled.compareAndSet(false, true)) {
                ownerHandler.post(processRunnable)
            }
        }
    }

    private fun scheduleDrainOnOwner() {
        if (!drainScheduled) {
            drainScheduled = true
            ownerHandler.postDelayed(drainRunnable, 1L)
        }
    }

    companion object {
        private const val TARGET_FRAME_BUDGET_NS = 8_333_333L

        /**
         * Resolves a real supported landscape upper bound from VideoCapabilities.
         * Dual-orientation 4K decoders (such as Qualcomm Snapdragon) report supportedWidths.upper == 4096
         * AND supportedHeights.upper == 4096 even though 4096x4096 is unsupported and the real
         * paired landscape ceiling via getSupportedHeightsFor(4096).upper is 2160.
         */
        internal fun resolveSupportedDecoderUpperBound(
            rawMaxW: Int,
            rawMaxH: Int,
            isRawPairSupported: Boolean,
            supportedMaxHeightForMaxW: Int?,
        ): Pair<Int, Int>? {
            if (rawMaxW <= 0 || rawMaxH <= 0) return null
            val resolvedH = if (isRawPairSupported) {
                rawMaxH
            } else {
                supportedMaxHeightForMaxW?.coerceIn(1, rawMaxH) ?: rawMaxH
            }
            return rawMaxW to resolvedH
        }

        /**
         * Queries the best hardware MediaCodec decoder's real supported landscape width/height
         * VideoCapabilities upper bound for [codecType], or returns null when unavailable.
         */
        fun queryMaxHardwareDecoderSize(codecType: Int): Pair<Int, Int>? {
            val mime = if (codecType == MdConstants.CODEC_H264) {
                MediaFormat.MIMETYPE_VIDEO_AVC
            } else {
                MediaFormat.MIMETYPE_VIDEO_HEVC
            }
            return runCatching {
                val list = MediaCodecList(MediaCodecList.REGULAR_CODECS).codecInfos
                var bestSize: Pair<Int, Int>? = null
                var bestScore = -1
                for (info in list) {
                    if (info.isEncoder) continue
                    if (!info.supportedTypes.any { it.equals(mime, ignoreCase = true) }) continue
                    val isHw = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
                        info.isHardwareAccelerated && !info.isSoftwareOnly
                    } else {
                        val n = info.name.lowercase()
                        !n.startsWith("omx.google.") && !n.startsWith("c2.android.")
                    }
                    val vcaps = runCatching { info.getCapabilitiesForType(mime).videoCapabilities }.getOrNull()
                        ?: continue
                    val rawMaxW = vcaps.supportedWidths?.upper ?: continue
                    val rawMaxH = vcaps.supportedHeights?.upper ?: continue
                    val rawSupported = runCatching { vcaps.isSizeSupported(rawMaxW, rawMaxH) }.getOrDefault(false)
                    val pairedMaxH = if (rawSupported) {
                        rawMaxH
                    } else {
                        runCatching { vcaps.getSupportedHeightsFor(rawMaxW).upper }.getOrNull()
                    }
                    val resolved = resolveSupportedDecoderUpperBound(rawMaxW, rawMaxH, rawSupported, pairedMaxH)
                        ?: continue
                    var score = if (isHw) 100 else 10
                    if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
                        runCatching {
                            if (info.getCapabilitiesForType(mime)
                                    .isFeatureSupported(MediaCodecInfo.CodecCapabilities.FEATURE_LowLatency)
                            ) {
                                score += 50
                            }
                        }
                    }
                    if (score > bestScore) {
                        bestScore = score
                        bestSize = resolved
                    }
                }
                bestSize
            }.getOrNull()
        }
    }

    private fun runOnOwnerSyncUnconditional(action: () -> Unit) {
        if (Thread.currentThread() === ownerThread) {
            action()
            return
        }
        val latch = CountDownLatch(1)
        val posted = ownerHandler.post {
            try {
                action()
            } finally {
                latch.countDown()
            }
        }
        if (!posted) return
        var interrupted = false
        while (true) {
            try {
                latch.await()
                break
            } catch (_: InterruptedException) {
                interrupted = true
            }
        }
        if (interrupted) {
            Thread.currentThread().interrupt()
        }
    }
}
