package net.siraj.fastcontrol.host

import net.siraj.fastcontrol.bridge.MdConstants
import java.nio.ByteBuffer
import java.util.concurrent.Executor

internal enum class HostCaptureMode(val wireCode: Int, val jsonValue: String) {
    NONE(0, "none"),
    TURBO(1, "turbo"),
    TIER2(2, "tier2"),
}

internal data class HostStreamRequest(
    val maxWidth: Int = 0,
    val maxHeight: Int = 0,
    val targetFps: Int = 120,
    val bitrateBps: Int = 24_000_000,
    val codec: Int = MdConstants.CODEC_HEVC,
    val streamAudio: Boolean = false,
)

internal interface HostBackendCallbacks {
    fun onVideoFrame(
        annexB: ByteArray,
        length: Int,
        frameId: Int,
        ptsUs: Long,
        codec: Int,
        width: Int,
        height: Int,
        flags: Int,
    )

    fun onVideoFrameDirect(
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
        val copy = ByteArray(length)
        val dup = directBuf.duplicate()
        dup.position(offset)
        dup.limit(offset + length)
        dup.get(copy)
        onVideoFrame(copy, length, frameId, ptsUs, codec, width, height, flags)
    }

    fun onAudioFrame(
        pcm16: ByteArray,
        length: Int,
        seq: Int,
        ptsUs: Long,
        sampleRate: Int,
        channels: Int,
        format: Int,
        frameSamples: Int,
    )

    fun onDisplayStateChanged(
        width: Int,
        height: Int,
        screenOff: Boolean,
        locked: Boolean,
        maxRefreshHz: Int,
    )

    fun onClipboardChanged(text: String)

    fun onBackendError(message: String, fatal: Boolean)
}

internal interface HostCaptureBackend {
    val mode: HostCaptureMode
    val isActive: Boolean
    val activeCodec: Int
    val isScreenOn: Boolean
        get() = true
    val isScreenOff: Boolean
    val isLocked: Boolean
    val displayWidth: Int
    val displayHeight: Int
    val maxRefreshHz: Int

    fun start(request: HostStreamRequest, callbacks: HostBackendCallbacks): Boolean
    fun reconfigure(request: HostStreamRequest)
    fun stop()
    fun requestKeyframe()
    fun setBitrate(bitrateBps: Int)
    fun injectMouse(action: Int, button: Int, normX: Int, normY: Int)
    fun injectScroll(dxPx: Int, dyPx: Int, phase: Int)
    fun injectKey(macKeycode: Int, isDown: Boolean, modifiers: Int)
    fun injectText(text: String)
    fun performAction(actionId: Int, arg: Int): Boolean
    fun setClipboardText(text: String, paste: Boolean): Boolean
    fun getClipboardText(): String?
}

/**
 * Turbo Mode backend backed by @android-shell-eng's UID-2000 ShellHostMain daemon over
 * @fastcontrol_shell_v1: up to 120 fps zero-copy capture, zero consent popups, lockscreen
 * unlock via InputManager.injectInputEvent, physical screen-off mode, background clipboard,
 * and internal audio capture.
 */
internal class TurboShellHostBackend(
    private val secretProvider: () -> ByteArray?,
) : HostCaptureBackend {

    private val client = ShellDaemonClient()
    @Volatile private var active = false
    @Volatile private var callbacks: HostBackendCallbacks? = null
    @Volatile private var currentRequest = HostStreamRequest()
    @Volatile private var audioRunning = false
    @Volatile private var lastNormX = 32768
    @Volatile private var lastNormY = 32768
    @Volatile private var leftMouseDown = false

    @Volatile override var displayWidth: Int = 1080
        private set
    @Volatile override var displayHeight: Int = 2400
        private set
    @Volatile override var maxRefreshHz: Int = 120
        private set
    @Volatile override var activeCodec: Int = MdConstants.CODEC_H264
        private set
    @Volatile override var isScreenOn: Boolean = true
        private set
    @Volatile override var isScreenOff: Boolean = false
        private set
    @Volatile override var isLocked: Boolean = false
        private set

    override val mode: HostCaptureMode = HostCaptureMode.TURBO
    override val isActive: Boolean get() = active && client.isConnected

    private val daemonListener = object : ShellDaemonListener {
        override fun onVideoFrame(frame: ShellVideoFrame) {
            if (!active) return
            if (frame.width > 0 && frame.height > 0) {
                displayWidth = frame.width
                displayHeight = frame.height
            }
            val mdFlags = mapShellVideoFlags(frame.flags)
            callbacks?.onVideoFrame(
                annexB = frame.annexB,
                length = frame.annexB.size,
                frameId = frame.frameId,
                ptsUs = frame.ptsUs,
                codec = frame.codec,
                width = frame.width,
                height = frame.height,
                flags = mdFlags,
            )
        }

        override fun onVideoFrameDirect(
            directBuf: ByteBuffer,
            offset: Int,
            length: Int,
            frameId: Int,
            ptsUs: Long,
            width: Int,
            height: Int,
            codec: Int,
            flags: Int,
            rotation: Int,
        ) {
            if (!active) return
            if (width > 0 && height > 0) {
                displayWidth = width
                displayHeight = height
            }
            val mdFlags = mapShellVideoFlags(flags)
            callbacks?.onVideoFrameDirect(
                directBuf = directBuf,
                offset = offset,
                length = length,
                frameId = frameId,
                ptsUs = ptsUs,
                codec = codec,
                width = width,
                height = height,
                flags = mdFlags,
            )
        }

        override fun onAudioFrame(frame: ShellAudioFrame) {
            if (!active) return
            callbacks?.onAudioFrame(
                pcm16 = frame.pcm16,
                length = frame.pcm16.size,
                seq = frame.seq,
                ptsUs = frame.ptsUs,
                sampleRate = frame.sampleRate,
                channels = frame.channels,
                format = frame.format,
                frameSamples = frame.frameSamples,
            )
        }

        override fun onDisplayInfo(info: ShellDisplayInfo) {
            if (info.dispW > 0 && info.dispH > 0) {
                displayWidth = info.dispW
                displayHeight = info.dispH
            }
            if (info.maxRefreshHz > 0) maxRefreshHz = info.maxRefreshHz
            isScreenOn = info.screenIsOn
            isScreenOff = info.physicalScreenOff
            isLocked = info.locked
            callbacks?.onDisplayStateChanged(displayWidth, displayHeight, isScreenOff, isLocked, maxRefreshHz)
        }

        override fun onClipboardData(source: Int, text: String) {
            if (source == 1 && text.isNotEmpty()) {
                callbacks?.onClipboardChanged(text)
            }
        }

        override fun onError(code: Int, message: String) {
            if (code == ShellIpcWire.ERR_AUDIO_FAILED) {
                audioRunning = false
            }
            val fatal = code == ShellIpcWire.ERR_AUTH || code == ShellIpcWire.ERR_VIDEO_FAILED
            callbacks?.onBackendError("Shell daemon error ($code): $message", fatal = fatal)
        }

        override fun onDisconnected() {
            active = false
            audioRunning = false
            leftMouseDown = false
            isScreenOff = false
            callbacks?.onBackendError("Turbo daemon disconnected", fatal = true)
        }
    }

    override fun start(request: HostStreamRequest, callbacks: HostBackendCallbacks): Boolean {
        val secret = secretProvider() ?: return false
        this.callbacks = callbacks
        this.currentRequest = request
        val ack = client.connect(secret, daemonListener) ?: return false
        if (ack.dispW > 0 && ack.dispH > 0) {
            displayWidth = ack.dispW
            displayHeight = ack.dispH
        }
        if (ack.maxRefreshHz > 0) maxRefreshHz = ack.maxRefreshHz
        isScreenOn = ack.screenIsOn
        isScreenOff = ack.physicalScreenOff
        isLocked = ack.locked
        active = true
        leftMouseDown = false

        // Auto-wake asleep displays on cold connect so SurfaceFlinger emits frame 0 immediately.
        if (!ack.screenIsOn) {
            client.sendAction(ShellIpcWire.ACTION_WAKE)
        }

        val codec = resolveSupportedCodec(request.codec, ack)
        activeCodec = codec
        val ok = client.startVideo(
            maxWidth = request.maxWidth,
            maxHeight = request.maxHeight,
            targetFps = request.targetFps.coerceIn(15, maxRefreshHz.coerceIn(60, 240)),
            bitrateBps = request.bitrateBps,
            codec = codec,
            screenOffOnStart = false,
        )
        if (!ok) {
            stop()
            return false
        }
        if (request.streamAudio && ack.supportsAudio) {
            audioRunning = client.startAudio(48_000, 2, mode = 0, frameSamples = 240)
        }
        callbacks.onDisplayStateChanged(displayWidth, displayHeight, isScreenOff, isLocked, maxRefreshHz)
        return true
    }

    override fun reconfigure(request: HostStreamRequest) {
        val prev = currentRequest
        currentRequest = request
        if (!isActive) return
        val ack = client.lastAck
        val codec = if (ack != null) resolveSupportedCodec(request.codec, ack) else request.codec
        val videoChanged = prev.maxWidth != request.maxWidth ||
            prev.maxHeight != request.maxHeight ||
            prev.targetFps != request.targetFps ||
            prev.codec != request.codec
        if (videoChanged) {
            activeCodec = codec
            client.startVideo(
                maxWidth = request.maxWidth,
                maxHeight = request.maxHeight,
                targetFps = request.targetFps.coerceIn(15, maxRefreshHz.coerceIn(60, 240)),
                bitrateBps = request.bitrateBps,
                codec = codec,
            )
        } else if (prev.bitrateBps != request.bitrateBps) {
            client.setBitrate(request.bitrateBps)
        }
        if (request.streamAudio && !audioRunning) {
            if (ack == null || ack.supportsAudio) {
                audioRunning = client.startAudio(48_000, 2, mode = 0, frameSamples = 240)
            }
        } else if (!request.streamAudio && audioRunning) {
            client.stopAudio()
            audioRunning = false
        }
    }

    override fun stop() {
        active = false
        leftMouseDown = false
        if (isScreenOff) {
            client.setScreenOff(false)
            isScreenOff = false
        }
        if (audioRunning) {
            client.stopAudio()
            audioRunning = false
        }
        client.stopVideo()
        client.disconnect()
        callbacks = null
    }

    override fun requestKeyframe() {
        if (isActive) client.requestKeyframe()
    }

    override fun setBitrate(bitrateBps: Int) {
        if (isActive) client.setBitrate(bitrateBps)
    }

    override fun injectMouse(action: Int, button: Int, normX: Int, normY: Int) {
        if (!isActive) return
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

        // Right-click triggers Android Back cleanly.
        if (button == MdConstants.BTN_RIGHT) {
            if (action == MdConstants.MOUSE_DOWN || action == MdConstants.MOUSE_DOWN_AT_CURSOR) {
                client.sendAction(ShellIpcWire.ACTION_BACK)
            }
            return
        }

        when (action) {
            MdConstants.MOUSE_DOWN, MdConstants.MOUSE_DOWN_AT_CURSOR -> {
                if (button == MdConstants.BTN_LEFT || button == MdConstants.BTN_NONE) {
                    leftMouseDown = true
                    client.sendTouch(ShellIpcWire.TOUCH_DOWN, 0, nx, ny)
                }
            }
            MdConstants.MOUSE_MOVE_ABS, MdConstants.MOUSE_MOVE_REL -> {
                if (leftMouseDown || button == MdConstants.BTN_LEFT) {
                    leftMouseDown = true
                    client.sendTouch(ShellIpcWire.TOUCH_MOVE, 0, nx, ny)
                }
            }
            MdConstants.MOUSE_UP, MdConstants.MOUSE_UP_AT_CURSOR -> {
                if (leftMouseDown || button == MdConstants.BTN_LEFT || button == MdConstants.BTN_NONE) {
                    leftMouseDown = false
                    client.sendTouch(ShellIpcWire.TOUCH_UP, 0, nx, ny, pressure = 0)
                }
            }
        }
    }

    override fun injectScroll(dxPx: Int, dyPx: Int, phase: Int) {
        if (!isActive) return
        client.sendScroll(lastNormX, lastNormY, dxPx, dyPx, phase)
    }

    override fun injectKey(macKeycode: Int, isDown: Boolean, modifiers: Int) {
        if (!isActive) return
        val mapped = MacKeycodeToAndroid.map(macKeycode, modifiers) ?: return
        val keyAction = if (isDown) ShellIpcWire.KEY_DOWN else ShellIpcWire.KEY_UP
        client.sendKey(keyAction, mapped.keyCode, mapped.metaState)
    }

    override fun injectText(text: String) {
        if (!isActive || text.isEmpty()) return
        client.sendText(text)
    }

    override fun performAction(actionId: Int, arg: Int): Boolean {
        if (actionId == ShellIpcWire.ACTION_SCREEN_OFF) {
            val targetOff = when (arg) {
                0 -> false
                1 -> true
                else -> !isScreenOff
            }
            if (isActive) {
                // Wait for S2C_DISPLAY_INFO from daemon to confirm actual display power state.
                return client.setScreenOff(targetOff)
            }
            val sec = secretProvider() ?: return false
            val ok = client.runOneShot(sec) { out ->
                ShellIpcWire.writeFrame(out, ShellIpcWire.C2S_SET_SCREEN_OFF, ShellIpcWire.encodeScreenOff(targetOff))
            }
            if (ok) {
                isScreenOff = targetOff
                callbacks?.onDisplayStateChanged(displayWidth, displayHeight, isScreenOff, isLocked, maxRefreshHz)
            }
            return ok
        }
        return if (isActive) {
            client.sendAction(actionId, arg)
        } else {
            val sec = secretProvider() ?: return false
            client.runOneShot(sec) { out ->
                ShellIpcWire.writeFrame(out, ShellIpcWire.C2S_INPUT_ACTION, ShellIpcWire.encodeAction(actionId, arg))
            }
        }
    }

    override fun setClipboardText(text: String, paste: Boolean): Boolean {
        if (isActive) return client.setClipboardText(text, paste)
        val sec = secretProvider() ?: return false
        return client.runOneShot(sec) { out ->
            ShellIpcWire.writeFrame(out, ShellIpcWire.C2S_CLIPBOARD_SET, ShellIpcWire.encodeClipboardSet(text, paste))
        }
    }

    override fun getClipboardText(): String? {
        val sec = secretProvider() ?: return null
        return client.readClipboardOneShot(sec)
    }

    private fun resolveSupportedCodec(requested: Int, ack: ShellHelloAck): Int = when {
        requested == MdConstants.CODEC_HEVC && ack.supportsHevc -> MdConstants.CODEC_HEVC
        ack.supportsH264 -> MdConstants.CODEC_H264
        ack.supportsHevc -> MdConstants.CODEC_HEVC
        else -> MdConstants.CODEC_H264
    }

    companion object {
        internal fun mapShellVideoFlags(shellFlags: Int): Int {
            var mdFlags = 0
            if ((shellFlags and 0x01) != 0) mdFlags = mdFlags or MdConstants.VIDEO_FLAG_KEYFRAME
            if ((shellFlags and 0x02) != 0) mdFlags = mdFlags or MdConstants.VIDEO_FLAG_CONFIG
            return mdFlags
        }
    }
}

/**
 * Strict-FIFO coalescing dispatcher for high-rate host input events (60-120 Hz mouse moves and
 * trackpad scrolls) so queued deltas collapse cleanly without reordering discrete events
 * (MOUSE_DOWN, MOUSE_UP, SCROLL_PHASE_BEGAN/ENDED, keys, text, or macros).
 */
internal class HostInputCoalescer(
    private val executor: Executor,
    private val onMouse: (action: Int, button: Int, x: Int, y: Int) -> Unit,
    private val onScroll: (dxPx: Int, dyPx: Int, phase: Int) -> Unit,
) {
    private sealed interface Op {
        class Mouse(val action: Int, val button: Int, var x: Int, var y: Int) : Op
        class Scroll(var dxPx: Int, var dyPx: Int, var phase: Int) : Op
        class Task(val run: () -> Unit) : Op
    }

    private val lock = Any()
    private val queue = ArrayDeque<Op>(32)
    private var drainScheduled = false

    fun enqueueMouse(action: Int, button: Int, x: Int, y: Int) {
        val schedule = synchronized(lock) {
            val last = queue.lastOrNull()
            if (action == MdConstants.MOUSE_MOVE_ABS &&
                last is Op.Mouse &&
                last.action == MdConstants.MOUSE_MOVE_ABS &&
                last.button == button
            ) {
                last.x = x
                last.y = y
            } else if (action == MdConstants.MOUSE_MOVE_REL &&
                last is Op.Mouse &&
                last.action == MdConstants.MOUSE_MOVE_REL &&
                last.button == button
            ) {
                last.x = safeAddInt(last.x, x)
                last.y = safeAddInt(last.y, y)
            } else {
                trimOverflowLocked()
                queue.addLast(Op.Mouse(action, button, x, y))
            }
            scheduleDrainLocked()
        }
        if (schedule) dispatchDrain()
    }

    fun enqueueScroll(dxPx: Int, dyPx: Int, phase: Int) {
        val isBoundary = phase == MdConstants.SCROLL_PHASE_BEGAN ||
            phase == MdConstants.SCROLL_PHASE_ENDED
        val schedule = synchronized(lock) {
            val last = queue.lastOrNull()
            if (!isBoundary &&
                last is Op.Scroll &&
                last.phase != MdConstants.SCROLL_PHASE_BEGAN &&
                last.phase != MdConstants.SCROLL_PHASE_ENDED
            ) {
                last.dxPx = safeAddInt(last.dxPx, dxPx)
                last.dyPx = safeAddInt(last.dyPx, dyPx)
                last.phase = phase
            } else {
                trimOverflowLocked()
                queue.addLast(Op.Scroll(dxPx, dyPx, phase))
            }
            scheduleDrainLocked()
        }
        if (schedule) dispatchDrain()
    }

    fun enqueueTask(priority: Boolean = false, block: () -> Unit) {
        val schedule = synchronized(lock) {
            trimOverflowLocked()
            val op = Op.Task(block)
            if (priority) queue.addFirst(op) else queue.addLast(op)
            scheduleDrainLocked()
        }
        if (schedule) dispatchDrain()
    }

    fun clear() {
        synchronized(lock) {
            queue.clear()
        }
    }

    private fun trimOverflowLocked() {
        while (queue.size >= MAX_QUEUE_DEPTH) {
            val idx = queue.indexOfFirst { it is Op.Mouse && it.action == MdConstants.MOUSE_MOVE_ABS }
                .takeIf { it >= 0 }
                ?: queue.indexOfFirst { it is Op.Scroll && it.phase != MdConstants.SCROLL_PHASE_ENDED }
            if (idx >= 0) {
                queue.removeAt(idx)
            } else {
                break
            }
        }
    }

    private fun scheduleDrainLocked(): Boolean {
        if (drainScheduled) return false
        drainScheduled = true
        return true
    }

    private fun dispatchDrain() {
        try {
            executor.execute(::drain)
        } catch (_: Throwable) {
            synchronized(lock) {
                drainScheduled = false
            }
        }
    }

    private fun drain() {
        while (true) {
            val op = synchronized(lock) {
                if (queue.isEmpty()) {
                    drainScheduled = false
                    return
                }
                queue.removeFirst()
            }
            runCatching {
                when (op) {
                    is Op.Mouse -> onMouse(op.action, op.button, op.x, op.y)
                    is Op.Scroll -> onScroll(op.dxPx, op.dyPx, op.phase)
                    is Op.Task -> op.run()
                }
            }
        }
    }

    companion object {
        private const val MAX_QUEUE_DEPTH = 256

        private fun safeAddInt(a: Int, b: Int): Int =
            (a.toLong() + b.toLong())
                .coerceIn(Int.MIN_VALUE.toLong(), Int.MAX_VALUE.toLong())
                .toInt()
    }
}
