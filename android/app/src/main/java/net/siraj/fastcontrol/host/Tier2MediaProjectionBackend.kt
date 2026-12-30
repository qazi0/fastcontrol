package net.siraj.fastcontrol.host

import android.annotation.SuppressLint
import android.app.Activity
import android.app.KeyguardManager
import android.content.ClipData
import android.content.ClipboardManager
import android.content.Context
import android.content.Intent
import android.hardware.display.DisplayManager
import android.hardware.display.VirtualDisplay
import android.media.AudioAttributes
import android.media.AudioFormat
import android.media.AudioManager
import android.media.AudioPlaybackCaptureConfiguration
import android.media.AudioRecord
import android.media.MediaCodec
import android.media.MediaCodecInfo
import android.media.MediaCodecList
import android.media.MediaFormat
import android.media.projection.MediaProjection
import android.media.projection.MediaProjectionManager
import android.os.Build
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.os.PowerManager
import android.os.SystemClock
import android.util.DisplayMetrics
import android.util.Log
import android.view.KeyEvent
import android.view.Surface
import android.view.WindowManager
import net.siraj.fastcontrol.bridge.MdConstants
import java.nio.ByteBuffer
import java.util.concurrent.CountDownLatch
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicReference

/**
 * Tier 2 Pure App Mode fallback backend: uses MediaProjection + VirtualDisplay + hardware
 * MediaCodec H.264/HEVC + API 29+ AudioPlaybackCapture + FastControlAccessibilityService.
 *
 * Strictly on-demand: creates MediaProjection / MediaCodec / AudioRecord ONLY while a viewer
 * is actively streaming, and releases everything immediately on stop() for 0% idle CPU.
 */
internal class Tier2MediaProjectionBackend(
    context: Context,
    private val consumeProjectionGrant: () -> Pair<Int, Intent>?,
    private val onRequireMediaProjectionFgs: (active: Boolean) -> Boolean,
    private val onProjectionInvalidated: () -> Unit = {},
) : HostCaptureBackend {

    private val appContext = context.applicationContext
    private val mainHandler = Handler(Looper.getMainLooper())
    private val running = AtomicBoolean(false)
    private val audioRunning = AtomicBoolean(false)
    private val audioReleaseLock = Any()
    private val frameCounter = AtomicInteger(0)
    private val audioSeq = AtomicInteger(0)

    @Volatile private var mediaProjection: MediaProjection? = null
    @Volatile private var virtualDisplay: VirtualDisplay? = null
    @Volatile private var codec: MediaCodec? = null
    @Volatile private var inputSurface: Surface? = null
    @Volatile private var videoThread: Thread? = null
    @Volatile private var audioThread: Thread? = null
    @Volatile private var audioRecord: AudioRecord? = null
    @Volatile private var callbacks: HostBackendCallbacks? = null
    @Volatile private var currentRequest = HostStreamRequest()
    @Volatile private var cachedConfig: ByteArray? = null
    @Volatile private var lastNormX = 32768
    @Volatile private var lastNormY = 32768
    @Volatile private var leftMouseDown = false

    @Volatile override var displayWidth: Int = 1080
        private set
    @Volatile override var displayHeight: Int = 2400
        private set
    @Volatile override var maxRefreshHz: Int = 60
        private set
    @Volatile override var activeCodec: Int = MdConstants.CODEC_H264
        private set
    override val isScreenOff: Boolean = false
    override val isLocked: Boolean
        get() = runCatching {
            appContext.getSystemService(KeyguardManager::class.java)?.isKeyguardLocked == true
        }.getOrDefault(false)

    override val mode: HostCaptureMode = HostCaptureMode.TIER2
    override val isActive: Boolean get() = running.get()

    override fun start(request: HostStreamRequest, callbacks: HostBackendCallbacks): Boolean {
        stop()
        val grant = consumeProjectionGrant() ?: return false
        if (grant.first != Activity.RESULT_OK) {
            onProjectionInvalidated()
            return false
        }

        this.callbacks = callbacks
        this.currentRequest = request
        refreshPhysicalDisplayMetrics()

        // Android 14+ requires FOREGROUND_SERVICE_TYPE_MEDIA_PROJECTION before getMediaProjection().
        if (!onRequireMediaProjectionFgs(true)) {
            onProjectionInvalidated()
            return false
        }

        val mpm = appContext.getSystemService(MediaProjectionManager::class.java)
        val projection = runCatching {
            mpm?.getMediaProjection(grant.first, Intent(grant.second))
        }.getOrNull()
        if (projection == null) {
            onRequireMediaProjectionFgs(false)
            onProjectionInvalidated()
            return false
        }

        projection.registerCallback(
            object : MediaProjection.Callback() {
                override fun onStop() {
                    onProjectionInvalidated()
                    if (running.get()) {
                        stop()
                        callbacks.onBackendError("Screen Capture Ended", fatal = true)
                    }
                }
            },
            mainHandler,
        )

        val wantHevc = request.codec == MdConstants.CODEC_HEVC
        val configured: ConfiguredEncoder? = if (wantHevc) {
            configureEncoderForDisplay(
                MediaFormat.MIMETYPE_VIDEO_HEVC,
                MdConstants.CODEC_HEVC,
                displayWidth,
                displayHeight,
                request.maxWidth,
                request.maxHeight,
                request.targetFps,
                request.bitrateBps,
            ) ?: configureEncoderForDisplay(
                MediaFormat.MIMETYPE_VIDEO_AVC,
                MdConstants.CODEC_H264,
                displayWidth,
                displayHeight,
                request.maxWidth,
                request.maxHeight,
                request.targetFps,
                request.bitrateBps,
            )
        } else {
            configureEncoderForDisplay(
                MediaFormat.MIMETYPE_VIDEO_AVC,
                MdConstants.CODEC_H264,
                displayWidth,
                displayHeight,
                request.maxWidth,
                request.maxHeight,
                request.targetFps,
                request.bitrateBps,
            )
        }
        if (configured == null) {
            runCatching { projection.stop() }
            onRequireMediaProjectionFgs(false)
            return false
        }
        val encoder = configured.codec
        val actualCodecId = configured.codecId
        val encW = configured.width
        val encH = configured.height
        activeCodec = actualCodecId

        val surface = encoder.createInputSurface()
        val dpi = appContext.resources.displayMetrics.densityDpi.coerceAtLeast(160)
        val vd = runCatching {
            projection.createVirtualDisplay(
                "FastControlHost",
                encW,
                encH,
                dpi,
                DisplayManager.VIRTUAL_DISPLAY_FLAG_AUTO_MIRROR,
                surface,
                null,
                mainHandler,
            )
        }.getOrNull()
        if (vd == null) {
            runCatching { surface.release() }
            runCatching { encoder.release() }
            runCatching { projection.stop() }
            onRequireMediaProjectionFgs(false)
            return false
        }

        mediaProjection = projection
        virtualDisplay = vd
        codec = encoder
        inputSurface = surface
        cachedConfig = null
        running.set(true)

        val vt = Thread(
            { drainVideoLoop(encoder, actualCodecId, encW, encH) },
            "FastControl-Tier2Video",
        ).apply { isDaemon = true }
        videoThread = vt
        vt.start()

        if (request.streamAudio && Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
            startAudioCapture(projection)
        }

        callbacks.onDisplayStateChanged(displayWidth, displayHeight, false, isLocked, maxRefreshHz)
        return true
    }

    override fun reconfigure(request: HostStreamRequest) {
        val prev = currentRequest
        currentRequest = request
        if (!running.get()) return
        if (prev.bitrateBps != request.bitrateBps) {
            setBitrate(request.bitrateBps)
        }
        if (request.streamAudio && audioThread == null && Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
            mediaProjection?.let { startAudioCapture(it) }
        } else if (!request.streamAudio && audioThread != null) {
            stopAudioCapture()
        }
    }

    override fun stop() {
        val wasRunning = running.getAndSet(false)
        leftMouseDown = false
        stopAudioCapture()

        val vt = videoThread
        videoThread = null
        runCatching { virtualDisplay?.release() }
        virtualDisplay = null
        runCatching { codec?.signalEndOfInputStream() }
        vt?.interrupt()
        if (vt != null && vt !== Thread.currentThread()) {
            runCatching { vt.join(400) }
        }
        runCatching { codec?.stop() }
        runCatching { codec?.release() }
        codec = null
        runCatching { inputSurface?.release() }
        inputSurface = null
        runCatching { mediaProjection?.stop() }
        mediaProjection = null
        cachedConfig = null
        callbacks = null
        if (wasRunning) {
            onRequireMediaProjectionFgs(false)
            if (Build.VERSION.SDK_INT >= 34) {
                onProjectionInvalidated()
            }
        }
    }

    override fun requestKeyframe() {
        val enc = codec ?: return
        if (!running.get()) return
        val params = Bundle().apply { putInt(MediaCodec.PARAMETER_KEY_REQUEST_SYNC_FRAME, 0) }
        runCatching { enc.setParameters(params) }
    }

    override fun setBitrate(bitrateBps: Int) {
        val enc = codec ?: return
        if (!running.get()) return
        val params = Bundle().apply {
            putInt(MediaCodec.PARAMETER_KEY_VIDEO_BITRATE, bitrateBps.coerceIn(500_000, 65_000_000))
        }
        runCatching { enc.setParameters(params) }
    }

    override fun injectMouse(action: Int, button: Int, normX: Int, normY: Int) {
        val acc = FastControlAccessibilityService.instance ?: return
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
                acc.performAndroidAction(ShellIpcWire.ACTION_BACK)
            }
            return
        }
        when (action) {
            MdConstants.MOUSE_DOWN, MdConstants.MOUSE_DOWN_AT_CURSOR -> {
                leftMouseDown = true
                acc.dispatchTouch(ShellIpcWire.TOUCH_DOWN, nx, ny, displayWidth, displayHeight)
            }
            MdConstants.MOUSE_MOVE_ABS, MdConstants.MOUSE_MOVE_REL -> {
                if (leftMouseDown || button == MdConstants.BTN_LEFT) {
                    acc.dispatchTouch(ShellIpcWire.TOUCH_MOVE, nx, ny, displayWidth, displayHeight)
                }
            }
            MdConstants.MOUSE_UP, MdConstants.MOUSE_UP_AT_CURSOR -> {
                if (leftMouseDown || button == MdConstants.BTN_LEFT || button == MdConstants.BTN_NONE) {
                    leftMouseDown = false
                    acc.dispatchTouch(ShellIpcWire.TOUCH_UP, nx, ny, displayWidth, displayHeight)
                }
            }
        }
    }

    override fun injectScroll(dxPx: Int, dyPx: Int, phase: Int) {
        val acc = FastControlAccessibilityService.instance ?: return
        if (phase == MdConstants.SCROLL_PHASE_ENDED) return
        acc.dispatchScroll(lastNormX, lastNormY, dxPx, dyPx, displayWidth, displayHeight)
    }

    override fun injectKey(macKeycode: Int, isDown: Boolean, modifiers: Int) {
        if (!isDown) return
        val acc = FastControlAccessibilityService.instance ?: return
        val mapped = MacKeycodeToAndroid.map(macKeycode, modifiers) ?: return
        when (mapped.keyCode) {
            KeyEvent.KEYCODE_BACK -> acc.performAndroidAction(ShellIpcWire.ACTION_BACK)
            KeyEvent.KEYCODE_DEL -> acc.injectBackspace()
            KeyEvent.KEYCODE_SPACE -> acc.injectText(" ")
            KeyEvent.KEYCODE_ENTER -> acc.injectText("\n")
            else -> {
                if ((modifiers and (MdConstants.MOD_CTRL or MdConstants.MOD_OPT or MdConstants.MOD_CMD)) == 0) {
                    val ch = macKeyToPrintableChar(macKeycode, (modifiers and MdConstants.MOD_SHIFT) != 0)
                    if (ch != null) acc.injectText(ch.toString())
                }
            }
        }
    }

    override fun injectText(text: String) {
        FastControlAccessibilityService.instance?.injectText(text)
    }

    override fun performAction(actionId: Int, arg: Int): Boolean {
        when (actionId) {
            ShellIpcWire.ACTION_WAKE -> {
                wakeScreenBestEffort()
                return true
            }
            ShellIpcWire.ACTION_VOLUME_UP -> {
                val am = appContext.getSystemService(AudioManager::class.java)
                am?.adjustStreamVolume(AudioManager.STREAM_MUSIC, AudioManager.ADJUST_RAISE, AudioManager.FLAG_SHOW_UI)
                return true
            }
            ShellIpcWire.ACTION_VOLUME_DOWN -> {
                val am = appContext.getSystemService(AudioManager::class.java)
                am?.adjustStreamVolume(AudioManager.STREAM_MUSIC, AudioManager.ADJUST_LOWER, AudioManager.FLAG_SHOW_UI)
                return true
            }
            ShellIpcWire.ACTION_SCREEN_OFF -> return false // Requires UID-2000 Turbo mode
            else -> return FastControlAccessibilityService.instance?.performAndroidAction(actionId) == true
        }
    }

    override fun setClipboardText(text: String, paste: Boolean): Boolean {
        val ok = runOnMainThreadSync(defaultValue = false) {
            val cm = appContext.getSystemService(ClipboardManager::class.java) ?: return@runOnMainThreadSync false
            cm.setPrimaryClip(ClipData.newPlainText("fastcontrol", text))
            true
        }
        if (ok && paste) {
            FastControlAccessibilityService.instance?.injectText(text)
        }
        return ok
    }

    override fun getClipboardText(): String? = runOnMainThreadSync(defaultValue = null) {
        val cm = appContext.getSystemService(ClipboardManager::class.java) ?: return@runOnMainThreadSync null
        cm.primaryClip?.takeIf { it.itemCount > 0 }?.getItemAt(0)?.coerceToText(appContext)?.toString()
    }

    private fun <T> runOnMainThreadSync(defaultValue: T, block: () -> T): T {
        if (Looper.myLooper() == Looper.getMainLooper()) {
            return runCatching(block).getOrDefault(defaultValue)
        }
        val ref = AtomicReference(defaultValue)
        val latch = CountDownLatch(1)
        mainHandler.post {
            try {
                ref.set(runCatching(block).getOrDefault(defaultValue))
            } finally {
                latch.countDown()
            }
        }
        runCatching { latch.await(1_000L, TimeUnit.MILLISECONDS) }
        return ref.get()
    }

    private fun wakeScreenBestEffort() {
        runCatching {
            val pm = appContext.getSystemService(PowerManager::class.java) ?: return
            @Suppress("DEPRECATION")
            val wl = pm.newWakeLock(
                PowerManager.SCREEN_BRIGHT_WAKE_LOCK or PowerManager.ACQUIRE_CAUSES_WAKEUP,
                "fastcontrol:hostwake",
            )
            wl.acquire(1_500L)
        }
    }

    private data class ConfiguredEncoder(
        val codec: MediaCodec,
        val codecId: Int,
        val width: Int,
        val height: Int,
    )

    private fun queryHardwareEncoderCaps(mime: String): MediaCodecInfo.VideoCapabilities? {
        return runCatching {
            val list = MediaCodecList(MediaCodecList.REGULAR_CODECS).codecInfos
            var bestCaps: MediaCodecInfo.VideoCapabilities? = null
            var bestScore = -1
            for (info in list) {
                if (!info.isEncoder) continue
                if (!info.supportedTypes.any { it.equals(mime, ignoreCase = true) }) continue
                val isHw = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
                    info.isHardwareAccelerated && !info.isSoftwareOnly
                } else {
                    val n = info.name.lowercase()
                    !n.startsWith("omx.google.") && !n.startsWith("c2.android.")
                }
                val caps = runCatching { info.getCapabilitiesForType(mime).videoCapabilities }.getOrNull() ?: continue
                val score = if (isHw) 100 else 10
                if (score > bestScore) {
                    bestScore = score
                    bestCaps = caps
                }
            }
            bestCaps
        }.getOrNull()
    }

    private fun configureEncoderForDisplay(
        mime: String,
        codecId: Int,
        srcW: Int,
        srcH: Int,
        reqMaxW: Int,
        reqMaxH: Int,
        fps: Int,
        bitrateBps: Int,
    ): ConfiguredEncoder? {
        val caps = queryHardwareEncoderCaps(mime)
        val alignW = (caps?.widthAlignment ?: 2).coerceIn(2, 64)
        val alignH = (caps?.heightAlignment ?: 2).coerceIn(2, 64)
        val capUpperW = caps?.supportedWidths?.upper ?: 0
        val capUpperH = caps?.supportedHeights?.upper ?: 0
        val (hwMaxW, hwMaxH) = if (caps != null && capUpperW > 0 && capUpperH > 0) {
            if (srcH > srcW) {
                val alignedSrcW = alignDown(srcW, alignW)
                val alignedSrcH = alignDown(srcH, alignH)
                if (runCatching { caps.isSizeSupported(alignedSrcW, alignedSrcH) }.getOrDefault(false)) {
                    alignedSrcW to alignedSrcH
                } else {
                    val hCap = capUpperH
                    val wCap = runCatching { caps.getSupportedWidthsFor(hCap).upper }
                        .getOrNull()
                        ?.coerceIn(alignW, capUpperW)
                        ?: capUpperW
                    wCap to hCap
                }
            } else {
                val wCap = capUpperW
                val hCap = if (runCatching { caps.isSizeSupported(wCap, capUpperH) }.getOrDefault(false)) {
                    capUpperH
                } else {
                    runCatching { caps.getSupportedHeightsFor(wCap).upper }
                        .getOrNull()
                        ?.coerceIn(alignH, capUpperH)
                        ?: capUpperH
                }
                wCap to hCap
            }
        } else {
            capUpperW to capUpperH
        }
        val (baseW, baseH) = fitAspectBoundingBox(
            srcW = srcW,
            srcH = srcH,
            maxW = reqMaxW,
            maxH = reqMaxH,
            hwMaxW = hwMaxW,
            hwMaxH = hwMaxH,
            widthAlign = alignW,
            heightAlign = alignH,
        )
        val maxBitrate = caps?.bitrateRange?.upper?.coerceIn(1_000_000, 65_000_000) ?: 65_000_000
        val clampedBitrate = bitrateBps.coerceIn(500_000, maxBitrate)
        val scales = doubleArrayOf(1.0, 0.85, 0.75, 0.625, 0.5)
        for (scale in scales) {
            val tryW = alignDown((baseW * scale).toInt(), alignW).coerceAtLeast(256)
            val tryH = alignDown((baseH * scale).toInt(), alignH).coerceAtLeast(256)
            if (caps != null && scale < 1.0 &&
                !runCatching { caps.isSizeSupported(tryW, tryH) }.getOrDefault(true)
            ) {
                continue
            }
            val enc = configureEncoder(mime, tryW, tryH, fps, clampedBitrate)
            if (enc != null) {
                return ConfiguredEncoder(enc, codecId, tryW, tryH)
            }
        }
        return null
    }

    private fun configureEncoder(mime: String, width: Int, height: Int, fps: Int, bitrateBps: Int): MediaCodec? {
        val safeFps = fps.coerceIn(15, 120)
        val safeBitrate = bitrateBps.coerceIn(500_000, 65_000_000)
        for (tryLowLatency in listOf(true, false)) {
            val enc = runCatching { MediaCodec.createEncoderByType(mime) }.getOrNull() ?: return null
            try {
                val fmt = MediaFormat.createVideoFormat(mime, width, height).apply {
                    setInteger(MediaFormat.KEY_COLOR_FORMAT, MediaCodecInfo.CodecCapabilities.COLOR_FormatSurface)
                    setInteger(MediaFormat.KEY_BIT_RATE, safeBitrate)
                    setInteger(MediaFormat.KEY_FRAME_RATE, safeFps)
                    setInteger(MediaFormat.KEY_I_FRAME_INTERVAL, 5)
                    setLong(MediaFormat.KEY_REPEAT_PREVIOUS_FRAME_AFTER, 100_000L)
                    if (tryLowLatency) {
                        setInteger(MediaFormat.KEY_PRIORITY, 0)
                        setInteger(MediaFormat.KEY_OPERATING_RATE, safeFps)
                        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
                            setInteger(MediaFormat.KEY_LOW_LATENCY, 1)
                        }
                        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
                            setInteger(MediaFormat.KEY_MAX_B_FRAMES, 0)
                        }
                    }
                }
                enc.configure(fmt, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE)
                return enc
            } catch (ex: Throwable) {
                runCatching { enc.release() }
                if (!tryLowLatency) {
                    Log.w(TAG, "Tier2 encoder configure failed for $mime ${width}x${height}: ${ex.message}")
                }
            }
        }
        return null
    }

    private fun drainVideoLoop(enc: MediaCodec, codecId: Int, width: Int, height: Int) {
        val info = MediaCodec.BufferInfo()
        try {
            enc.start()
            while (running.get()) {
                val idx = enc.dequeueOutputBuffer(info, 20_000L)
                if (idx < 0) continue
                try {
                    val buf: ByteBuffer = enc.getOutputBuffer(idx) ?: continue
                    if (info.size <= 0) continue
                    buf.position(info.offset)
                    buf.limit(info.offset + info.size)
                    val raw = ByteArray(info.size)
                    buf.get(raw)

                    val isConfig = (info.flags and MediaCodec.BUFFER_FLAG_CODEC_CONFIG) != 0
                    if (isConfig) {
                        cachedConfig = raw
                        continue
                    }

                    val isKey = (info.flags and MediaCodec.BUFFER_FLAG_KEY_FRAME) != 0
                    val cfg = cachedConfig
                    val payload: ByteArray
                    var mdFlags = 0
                    if (isKey && cfg != null && cfg.isNotEmpty()) {
                        payload = ByteArray(cfg.size + raw.size)
                        System.arraycopy(cfg, 0, payload, 0, cfg.size)
                        System.arraycopy(raw, 0, payload, cfg.size, raw.size)
                        mdFlags = MdConstants.VIDEO_FLAG_KEYFRAME or MdConstants.VIDEO_FLAG_CONFIG
                    } else {
                        payload = raw
                        if (isKey) mdFlags = MdConstants.VIDEO_FLAG_KEYFRAME
                    }

                    val ptsUs = SystemClock.elapsedRealtimeNanos() / 1_000L
                    val fid = frameCounter.incrementAndGet()
                    callbacks?.onVideoFrame(payload, payload.size, fid, ptsUs, codecId, width, height, mdFlags)
                } finally {
                    runCatching { enc.releaseOutputBuffer(idx, false) }
                }
            }
        } catch (ex: Throwable) {
            if (running.get()) {
                Log.w(TAG, "Tier2 video drain stopped: ${ex.message}")
            }
        }
    }

    @SuppressLint("MissingPermission")
    private fun startAudioCapture(projection: MediaProjection) {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.Q) return
        stopAudioCapture()
        val sampleRate = 48_000
        val frameSamples = 240
        val chunkBytes = frameSamples * 2 * 2 // 960 bytes stereo PCM16
        val config = AudioPlaybackCaptureConfiguration.Builder(projection)
            .addMatchingUsage(AudioAttributes.USAGE_MEDIA)
            .addMatchingUsage(AudioAttributes.USAGE_GAME)
            .addMatchingUsage(AudioAttributes.USAGE_UNKNOWN)
            .build()
        val fmt = AudioFormat.Builder()
            .setEncoding(AudioFormat.ENCODING_PCM_16BIT)
            .setSampleRate(sampleRate)
            .setChannelMask(AudioFormat.CHANNEL_IN_STEREO)
            .build()
        val minBuf = AudioRecord.getMinBufferSize(sampleRate, AudioFormat.CHANNEL_IN_STEREO, AudioFormat.ENCODING_PCM_16BIT)
            .coerceAtLeast(chunkBytes * 4)
        val rec = runCatching {
            AudioRecord.Builder()
                .setAudioFormat(fmt)
                .setBufferSizeInBytes(minBuf)
                .setAudioPlaybackCaptureConfig(config)
                .build()
        }.getOrNull() ?: return
        if (rec.state != AudioRecord.STATE_INITIALIZED) {
            runCatching { rec.release() }
            return
        }
        audioRecord = rec
        audioRunning.set(true)
        val released = AtomicBoolean(false)
        fun releaseRecorderOnce() {
            synchronized(audioReleaseLock) {
                if (released.compareAndSet(false, true)) {
                    runCatching { rec.stop() }
                    runCatching { rec.release() }
                    if (audioRecord === rec) audioRecord = null
                }
            }
        }
        val t = Thread({
            val buf = ByteArray(chunkBytes)
            try {
                rec.startRecording()
                while (running.get() && audioRunning.get() && audioRecord === rec) {
                    val n = rec.read(buf, 0, chunkBytes)
                    if (n <= 0) {
                        if (!running.get() || !audioRunning.get()) break
                        continue
                    }
                    val copy = if (n == chunkBytes) buf.copyOf() else buf.copyOf(n)
                    val ptsUs = SystemClock.elapsedRealtimeNanos() / 1_000L
                    val seq = audioSeq.incrementAndGet()
                    callbacks?.onAudioFrame(copy, copy.size, seq, ptsUs, sampleRate, 2, 1, copy.size / 4)
                }
            } catch (_: Throwable) {
            } finally {
                releaseRecorderOnce()
            }
        }, "FastControl-Tier2Audio").apply { isDaemon = true }
        audioThread = t
        t.start()
    }

    private fun stopAudioCapture() {
        audioRunning.set(false)
        val rec = audioRecord
        val t = audioThread
        audioThread = null
        // Call stop() only to unblock rec.read(); the audio worker owns release() in finally.
        runCatching { rec?.stop() }
        t?.interrupt()
        if (t != null && t !== Thread.currentThread()) {
            runCatching { t.join(1_500L) }
        }
        if (t == null || !t.isAlive) {
            synchronized(audioReleaseLock) {
                if (audioRecord === rec && rec != null) {
                    audioRecord = null
                    runCatching { rec.release() }
                }
            }
        }
    }

    private fun refreshPhysicalDisplayMetrics() {
        runCatching {
            val wm = appContext.getSystemService(WindowManager::class.java)
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R && wm != null) {
                val b = wm.maximumWindowMetrics.bounds
                if (b.width() > 0 && b.height() > 0) {
                    displayWidth = b.width()
                    displayHeight = b.height()
                }
            } else {
                val dm = DisplayMetrics()
                @Suppress("DEPRECATION")
                wm?.defaultDisplay?.getRealMetrics(dm)
                if (dm.widthPixels > 0 && dm.heightPixels > 0) {
                    displayWidth = dm.widthPixels
                    displayHeight = dm.heightPixels
                }
            }
            val dm = appContext.getSystemService(DisplayManager::class.java)
            val refresh = dm?.getDisplay(android.view.Display.DEFAULT_DISPLAY)?.refreshRate?.toInt() ?: 60
            maxRefreshHz = refresh.coerceIn(60, 120)
        }
    }

    private fun macKeyToPrintableChar(macKeycode: Int, shift: Boolean): Char? {
        for (c in ' '..'~') {
            val mapped = net.siraj.fastcontrol.input.MacKeyMap.charToMacKey(c) ?: continue
            if (mapped.first == macKeycode && ((mapped.second and MdConstants.MOD_SHIFT) != 0) == shift) {
                return c
            }
        }
        return null
    }

    companion object {
        private const val TAG = "FastControlTier2"

        internal fun alignDown(value: Int, align: Int): Int {
            val a = align.coerceAtLeast(2)
            return (value / a) * a
        }

        /**
         * Preserves native portrait/landscape orientation.
         * - When [maxW] <= 0 && [maxH] <= 0 ("Native"), captures full native physical display
         *   pixels bounded ONLY by hardware encoder capabilities ([hwMaxW], [hwMaxH]) when > 0.
         * - When [maxW] > 0 or [maxH] > 0, fits cleanly inside the requested bounding box
         *   (and hardware bounds when > 0) without upscaling past native pixels.
         */
        internal fun fitAspectBoundingBox(
            srcW: Int,
            srcH: Int,
            maxW: Int,
            maxH: Int,
            hwMaxW: Int = 0,
            hwMaxH: Int = 0,
            widthAlign: Int = 2,
            heightAlign: Int = 2,
        ): Pair<Int, Int> {
            val sw = srcW.coerceAtLeast(64)
            val sh = srcH.coerceAtLeast(64)
            val aW = widthAlign.coerceAtLeast(2)
            val aH = heightAlign.coerceAtLeast(2)

            var scale = 1.0
            if (maxW > 0 && maxH > 0) {
                // Orientation-aware requested bounding box (matches ShellVideoEncoder):
                // e.g. landscape 1920x1080 cap on portrait 1080x2400 -> 864x1920 (not 486x1080).
                val reqW = if (sw >= sh) maxOf(maxW, maxH) else minOf(maxW, maxH)
                val reqH = if (sw >= sh) minOf(maxW, maxH) else maxOf(maxW, maxH)
                if (sw > reqW) scale = minOf(scale, reqW.toDouble() / sw.toDouble())
                if (sh > reqH) scale = minOf(scale, reqH.toDouble() / sh.toDouble())
            } else {
                if (maxW > 0 && sw > maxW) {
                    scale = minOf(scale, maxW.toDouble() / sw.toDouble())
                }
                if (maxH > 0 && sh > maxH) {
                    scale = minOf(scale, maxH.toDouble() / sh.toDouble())
                }
            }
            if (hwMaxW > 0 && sw * scale > hwMaxW) {
                scale = minOf(scale, hwMaxW.toDouble() / sw.toDouble())
            }
            if (hwMaxH > 0 && sh * scale > hwMaxH) {
                scale = minOf(scale, hwMaxH.toDouble() / sh.toDouble())
            }
            val rawW = (sw * scale).toInt()
            val rawH = (sh * scale).toInt()
            val outW = alignDown(rawW, aW).coerceAtLeast(aW)
            val outH = alignDown(rawH, aH).coerceAtLeast(aH)
            return outW to outH
        }
    }
}
