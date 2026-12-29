package net.siraj.fastcontrol.bridge

import java.nio.ByteBuffer

object MdConstants {
    const val DEFAULT_PORT = 47910

    // MdVideoCodec
    const val CODEC_HEVC = 1
    const val CODEC_H264 = 2

    // MdQualityPreset
    const val QUALITY_CRISP_TEXT = 0
    const val QUALITY_BALANCED = 1
    const val QUALITY_LOW_BANDWIDTH = 2

    // MdPathKind
    const val PATH_UNKNOWN = 0
    const val PATH_LAN = 1
    const val PATH_TAILSCALE = 2
    const val PATH_DIRECT = 3

    // MdSessionState
    const val STATE_IDLE = 0
    const val STATE_PAIRING = 1
    const val STATE_HANDSHAKING = 2
    const val STATE_CONNECTED = 3
    const val STATE_RESUMING = 4
    const val STATE_DISCONNECTED = 5

    // MdVideoFlags
    const val VIDEO_FLAG_KEYFRAME = 1 shl 0
    const val VIDEO_FLAG_CONFIG = 1 shl 1
    const val VIDEO_FLAG_CROPPED = 1 shl 2

    // MdMouseAction
    const val MOUSE_MOVE_ABS = 1
    const val MOUSE_MOVE_REL = 2
    const val MOUSE_DOWN = 3
    const val MOUSE_UP = 4
    const val MOUSE_DOWN_AT_CURSOR = 5
    const val MOUSE_UP_AT_CURSOR = 6

    // MdMouseButton
    const val BTN_NONE = 0
    const val BTN_LEFT = 1
    const val BTN_RIGHT = 2
    const val BTN_MIDDLE = 3

    // Modifiers
    const val MOD_SHIFT = 1 shl 0
    const val MOD_CTRL = 1 shl 1
    const val MOD_OPT = 1 shl 2
    const val MOD_CMD = 1 shl 3
    const val MOD_FN = 1 shl 4

    // Scroll phases
    const val SCROLL_PHASE_DISCRETE = 0
    const val SCROLL_PHASE_BEGAN = 1
    const val SCROLL_PHASE_CHANGED = 2
    const val SCROLL_PHASE_ENDED = 3

    // MdMacroKind
    const val MACRO_APPROVE_ENTER = 1
    const val MACRO_INTERRUPT_ESC = 2
    const val MACRO_STOP_CTRL_C = 3
    const val MACRO_SPACE_LEFT = 4
    const val MACRO_SPACE_RIGHT = 5
    const val MACRO_MISSION_CONTROL = 6
    const val MACRO_APP_SWITCH = 7
    const val MACRO_SPOTLIGHT = 8
    const val MACRO_COPY = 9
    const val MACRO_PASTE = 10
    const val MACRO_UNDO = 11
    const val MACRO_CMD_K = 12
    const val MACRO_ZOOM_CARET = 13
    const val MACRO_ENTER = 14

    // MdAgentKind
    const val AGENT_ANTIGRAVITY = 1
    const val AGENT_CLAUDE_CODE = 2
    const val AGENT_CODEX = 3
    const val AGENT_TERMINAL = 4
    const val AGENT_IDE = 5
    const val AGENT_FREEFALL = 6

    // MdAgentState
    const val AGENT_IDLE = 0
    const val AGENT_RUNNING = 1
    const val AGENT_NEEDS_APPROVAL = 2
    const val AGENT_FINISHED = 3

    // Limits & status codes
    const val MAX_CTRL_IMAGE_BYTES = 1800 * 1024
    const val ERR_BUSY = -15
}

data class NativePairingUri(
    val hostX25519Pk: ByteArray,
    val hostEd25519Pk: ByteArray,
    val token: ByteArray,
    val lanHost: String,
    val lanPort: Int,
    val hasLan: Boolean,
    val tailscaleHost: String,
    val tailscalePort: Int,
    val hasTailscale: Boolean,
    val hostName: String,
) {
    override fun equals(other: Any?): Boolean {
        if (this === other) return true
        if (other !is NativePairingUri) return false
        return hostX25519Pk.contentEquals(other.hostX25519Pk) &&
            hostEd25519Pk.contentEquals(other.hostEd25519Pk) &&
            token.contentEquals(other.token) &&
            lanHost == other.lanHost &&
            lanPort == other.lanPort &&
            hasLan == other.hasLan &&
            tailscaleHost == other.tailscaleHost &&
            tailscalePort == other.tailscalePort &&
            hasTailscale == other.hasTailscale &&
            hostName == other.hostName
    }

    override fun hashCode(): Int {
        var r = hostX25519Pk.contentHashCode()
        r = 31 * r + hostEd25519Pk.contentHashCode()
        r = 31 * r + token.contentHashCode()
        r = 31 * r + lanHost.hashCode()
        r = 31 * r + lanPort
        r = 31 * r + hasLan.hashCode()
        r = 31 * r + tailscaleHost.hashCode()
        r = 31 * r + tailscalePort
        r = 31 * r + hasTailscale.hashCode()
        r = 31 * r + hostName.hashCode()
        return r
    }
}

data class NativeTelemetry(
    val fpsX10: Int = 0,
    val captureEncodeUs: Int = 0,
    val decodeUs: Int = 0,
    val rttUs: Int = 0,
    val reconnectLastUs: Int = 0,
    val bitrateKbps: Int = 0,
    val packetLossPermille: Int = 0,
    val fecRecovered: Long = 0L,
    val framesSent: Long = 0L,
    val framesReceived: Long = 0L,
    val framesDropped: Long = 0L,
    val bytesSent: Long = 0L,
    val bytesReceived: Long = 0L,
    val videoWidth: Int = 0,
    val videoHeight: Int = 0,
    val focusedWindowId: Int = 0,
    val croppedWindowId: Int = 0,
    val activePath: Int = MdConstants.PATH_UNKNOWN,
    val codec: Int = MdConstants.CODEC_HEVC,
    val sessionState: Int = MdConstants.STATE_IDLE,
    val videoActive: Boolean = false,
    val peerIp: String = "",
    val peerName: String = "",
)

data class NativeWindowInfo(
    val windowId: Int,
    val pid: Int,
    val x: Int,
    val y: Int,
    val width: Int,
    val height: Int,
    val isOnscreen: Boolean,
    val isFocused: Boolean,
    val isCodingApp: Boolean,
    val appName: String,
    val title: String,
)

data class NativeAgentSession(
    val kind: Int,
    val state: Int,
    val windowId: Int,
    val pid: Int,
    val updatedAtUnix: Long,
    val sessionId: String,
    val title: String,
    val detail: String,
)

interface NativeSessionListener {
    /**
     * [frameData] is a synchronously borrowed direct buffer backed by native scratch memory;
     * implementations MUST copy any needed bytes before returning.
     */
    fun onVideoFrame(
        frameData: ByteBuffer,
        frameId: Int,
        ptsUs: Long,
        codec: Int,
        width: Int,
        height: Int,
        flags: Int,
    )

    fun onWindowList(
        activeWindowId: Int,
        displayWidth: Int,
        displayHeight: Int,
        items: Array<NativeWindowInfo>,
    )

    fun onAgentList(
        sampledAtUnix: Long,
        items: Array<NativeAgentSession>,
    )

    fun onClipboardText(utf8Bytes: ByteArray)
    fun onClipboardImage(imageBytes: ByteArray)
    fun onFreefallEvent(utf8Bytes: ByteArray)
    fun onSessionState(state: Int, telemetry: NativeTelemetry)
    fun onDevicePaired(
        x25519Pk: ByteArray,
        ed25519Pk: ByteArray,
        deviceName: String,
        handshakeSeq: Long,
    )

    fun onCursorPos(normX: Int, normY: Int, dispW: Int, dispH: Int)
    fun onAudioFrame(pcmBytes: ByteArray, sampleRate: Int, channels: Int, format: Int)
}

object ScreenNative {
    @Volatile
    private var loaded: Boolean = false

    fun ensureLoaded() {
        if (!loaded) {
            synchronized(this) {
                if (!loaded) {
                    System.loadLibrary("fastcontrol_screen")
                    loaded = true
                }
            }
        }
    }

    @JvmStatic
    external fun nativeGenerateIdentity(): ByteArray?

    @JvmStatic
    external fun nativeIdentityPublicKeys(seed64: ByteArray): ByteArray?

    @JvmStatic
    external fun nativeParsePairingUri(uri: String): NativePairingUri?

    @JvmStatic
    external fun nativeB64UrlEncode(data: ByteArray): String?

    @JvmStatic
    external fun nativeB64UrlDecode(text: String): ByteArray?

    @JvmStatic
    external fun nativeClientCreate(
        seed64: ByteArray,
        hostX25519Pk: ByteArray,
        deviceName: String,
        hosts: Array<String>,
        ports: IntArray,
        pathKinds: IntArray,
        targetWidth: Int,
        targetHeight: Int,
        targetFps: Int,
        maxBitrateKbps: Int,
        codec: Int,
        preset: Int,
        focusWindowId: Int,
        cropToWindow: Boolean,
        hiDpi: Boolean,
        streamAudio: Boolean,
        initialHandshakeSeq: Long,
        listener: NativeSessionListener,
    ): Long

    @JvmStatic
    external fun nativeClientSetPaths(
        handle: Long,
        hosts: Array<String>,
        ports: IntArray,
        pathKinds: IntArray,
    ): Int

    @JvmStatic
    external fun nativeClientPair(handle: Long, pairToken: ByteArray): Int

    @JvmStatic
    external fun nativeClientConnect(handle: Long): Int

    @JvmStatic
    external fun nativeClientResume(handle: Long, rebindSocket: Boolean): Int

    @JvmStatic
    external fun nativeClientRequestIdr(handle: Long): Int

    @JvmStatic
    external fun nativeClientDisconnect(handle: Long): Int

    @JvmStatic
    external fun nativeClientGetHandshakeSeq(handle: Long): Long

    @JvmStatic
    external fun nativeClientSendMouse(
        handle: Long,
        action: Int,
        button: Int,
        clickCount: Int,
        modifiers: Int,
        x: Int,
        y: Int,
    ): Int

    @JvmStatic
    external fun nativeClientSendMouseFast(
        handle: Long,
        action: Int,
        button: Int,
        clickCount: Int,
        modifiers: Int,
        x: Int,
        y: Int,
    ): Int

    @JvmStatic
    external fun nativeClientSendScroll(
        handle: Long,
        dxPx: Int,
        dyPx: Int,
        modifiers: Int,
        phase: Int,
    ): Int

    @JvmStatic
    external fun nativeClientSendKey(
        handle: Long,
        macKeycode: Int,
        isDown: Boolean,
        modifiers: Int,
    ): Int

    @JvmStatic
    external fun nativeClientSendText(handle: Long, utf8Bytes: ByteArray): Int

    @JvmStatic
    external fun nativeClientSendMacro(handle: Long, macroKind: Int): Int

    @JvmStatic
    external fun nativeClientSendClipboardText(handle: Long, utf8Bytes: ByteArray): Int

    @JvmStatic
    external fun nativeClientSendClipboardImage(handle: Long, imageBytes: ByteArray): Int

    @JvmStatic
    external fun nativeClientSendClipboardImageAndPaste(handle: Long, imageBytes: ByteArray): Int

    @JvmStatic
    external fun nativeClientSendFocusWindow(
        handle: Long,
        windowId: Int,
        cropToWindow: Boolean,
        raiseWindow: Boolean,
    ): Int

    @JvmStatic
    external fun nativeClientRequestWindowList(handle: Long): Int

    @JvmStatic
    external fun nativeClientRequestAgentList(handle: Long): Int

    @JvmStatic
    external fun nativeClientSetStreamConfig(
        handle: Long,
        targetWidth: Int,
        targetHeight: Int,
        targetFps: Int,
        maxBitrateKbps: Int,
        codec: Int,
        preset: Int,
        focusWindowId: Int,
        cropToWindow: Boolean,
        hiDpi: Boolean,
        streamAudio: Boolean,
    ): Int

    @JvmStatic
    external fun nativeClientSendWakeDisplay(handle: Long): Int

    @JvmStatic
    external fun nativeClientSendFreefallTask(handle: Long, utf8Bytes: ByteArray): Int

    @JvmStatic
    external fun nativeClientSendFreefallStop(handle: Long): Int

    @JvmStatic
    external fun nativeClientSendFreefallConfig(handle: Long, utf8Bytes: ByteArray): Int

    @JvmStatic
    external fun nativeClientSendVoiceAudio(handle: Long, payloadBytes: ByteArray): Int

    @JvmStatic
    external fun nativeClientUpdateDecodeUs(handle: Long, decodeUs: Int)

    @JvmStatic
    external fun nativeClientGetTelemetry(handle: Long): NativeTelemetry?

    @JvmStatic
    external fun nativeClientStop(handle: Long)

    @JvmStatic
    external fun nativeClientDestroy(handle: Long)
}
