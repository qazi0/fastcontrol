package net.siraj.fastcontrol.host

import android.os.Process
import android.os.SystemClock
import android.util.Log
import java.io.BufferedInputStream
import java.io.DataInputStream
import java.io.EOFException
import java.io.IOException
import java.io.InputStream
import java.io.OutputStream
import java.net.InetAddress
import java.net.InetSocketAddress
import java.net.Socket
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.util.concurrent.CountDownLatch
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicLong

internal data class ShellHelloAck(
    val daemonVer: Int,
    val apiLevel: Int,
    val caps: Int,
    val dispW: Int,
    val dispH: Int,
    val rotation: Int,
    val screenIsOn: Boolean,
    val physicalScreenOff: Boolean,
    val locked: Boolean,
    val maxRefreshHz: Int,
    val deviceName: String,
) {
    val supportsHevc: Boolean get() = (caps and ShellIpcWire.CAP_HEVC) != 0
    val supportsH264: Boolean get() = (caps and ShellIpcWire.CAP_H264) != 0
    val supportsInput: Boolean get() = (caps and ShellIpcWire.CAP_INPUT) != 0
    val supportsScreenOff: Boolean get() = (caps and ShellIpcWire.CAP_SCREEN_OFF) != 0
    val supportsClipboard: Boolean get() = (caps and ShellIpcWire.CAP_CLIPBOARD) != 0
    val supportsAudio: Boolean get() = (caps and (ShellIpcWire.CAP_AUDIO_PLAYBACK or ShellIpcWire.CAP_AUDIO_SUBMIX)) != 0
    val supportsInprocessUdp: Boolean get() = (caps and ShellIpcWire.CAP_INPROCESS_UDP) != 0
}

internal data class ShellDisplayInfo(
    val dispW: Int,
    val dispH: Int,
    val rotation: Int,
    val screenIsOn: Boolean,
    val physicalScreenOff: Boolean,
    val locked: Boolean,
    val maxRefreshHz: Int,
    val densityDpi: Int,
)

internal data class ShellVideoFrame(
    val frameId: Int,
    val ptsUs: Long,
    val width: Int,
    val height: Int,
    val codec: Int,
    val flags: Int,
    val rotation: Int,
    val annexB: ByteArray,
)

internal data class ShellAudioFrame(
    val seq: Int,
    val ptsUs: Long,
    val sampleRate: Int,
    val channels: Int,
    val format: Int,
    val frameSamples: Int,
    val pcm16: ByteArray,
)

internal data class ShellUdpClientEntry(
    val x25519Pk: ByteArray,
    val ed25519Pk: ByteArray,
    val deviceName: String,
)

internal data class ShellUdpAck(
    val reqOp: Int,
    val ok: Boolean,
    val value: Long,
    val error: String,
)

internal data class ShellUdpState(
    val state: Int,
    val streaming: Boolean,
    val codec: Int,
    val width: Int,
    val height: Int,
    val fpsX10: Int,
    val bitrateKbps: Int,
    val rttUs: Int,
    val peerIp: String,
    val peerName: String,
)

internal interface ShellDaemonListener {
    fun onVideoFrame(frame: ShellVideoFrame)

    /**
     * Zero-copy video frame callback backed by a reusable direct ByteBuffer valid only
     * during this callback invocation. Default delegates to [onVideoFrame].
     */
    fun onVideoFrameDirect(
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
        val copy = ByteArray(length)
        val dup = directBuf.duplicate()
        dup.position(offset)
        dup.limit(offset + length)
        dup.get(copy)
        onVideoFrame(ShellVideoFrame(frameId, ptsUs, width, height, codec, flags, rotation, copy))
    }

    fun onAudioFrame(frame: ShellAudioFrame)
    fun onDisplayInfo(info: ShellDisplayInfo)
    fun onClipboardData(source: Int, text: String)
    fun onDirectUdpAck(ack: ShellUdpAck) = Unit
    fun onDirectUdpState(state: ShellUdpState) = Unit
    fun onDirectUdpClipboardImage(imageBytes: ByteArray, paste: Boolean) = Unit
    fun onError(code: Int, message: String)
    fun onDisconnected()
}

/**
 * Pure-JVM binary framing codec matching @android-shell-eng's locked @fastcontrol_shell_v1
 * contract (#137 + #139).
 */
internal object ShellIpcWire {
    const val DEFAULT_IPC_HOST = "127.0.0.1"
    const val DEFAULT_IPC_PORT = 47919
    const val SOCKET_NAME = "fastcontrol_shell_v1"
    const val MAGIC = 0x4346 // 'F', 'C' LE
    const val VERSION = 1
    const val HEADER_BYTES = 8
    const val MAX_PAYLOAD_BYTES = 4 * 1024 * 1024

    // Client -> Daemon
    const val C2S_HELLO = 0x01
    const val C2S_PING = 0x02
    const val C2S_GET_DISPLAY_INFO = 0x03
    const val C2S_VIDEO_START = 0x10
    const val C2S_VIDEO_STOP = 0x11
    const val C2S_VIDEO_KEYFRAME = 0x12
    const val C2S_VIDEO_SET_BITRATE = 0x13
    const val C2S_AUDIO_START = 0x18
    const val C2S_AUDIO_STOP = 0x19
    const val C2S_INPUT_TOUCH = 0x20
    const val C2S_INPUT_SCROLL = 0x21
    const val C2S_INPUT_KEY = 0x22
    const val C2S_INPUT_TEXT = 0x23
    const val C2S_INPUT_ACTION = 0x24
    const val C2S_SET_SCREEN_OFF = 0x25
    const val C2S_CLIPBOARD_GET = 0x30
    const val C2S_CLIPBOARD_SET = 0x31
    const val C2S_UDP_START = 0x40
    const val C2S_UDP_STOP = 0x41
    const val C2S_UDP_UPSERT_CLIENT = 0x42
    const val C2S_UDP_REMOVE_CLIENT = 0x43
    const val C2S_UDP_SET_LINK_BUDGET = 0x44
    const val C2S_UDP_DISCONNECT_PEER = 0x45
    const val C2S_SHUTDOWN = 0x7F

    // Daemon -> Client
    const val S2C_HELLO_ACK = 0x81
    const val S2C_PONG = 0x82
    const val S2C_DISPLAY_INFO = 0x83
    const val S2C_VIDEO_FRAME = 0x90
    const val S2C_AUDIO_FRAME = 0x91
    const val S2C_CLIPBOARD_DATA = 0x92
    const val S2C_UDP_ACK = 0xA0
    const val S2C_UDP_STATE = 0xA1
    const val S2C_UDP_CLIPBOARD_IMAGE = 0xA2
    const val S2C_ERROR = 0xFF

    // Hello flags
    const val HELLO_FLAG_PROBE_ONLY = 1 shl 0

    // Caps bits
    const val CAP_DM_VD = 1 shl 0
    const val CAP_SC_VD = 1 shl 1
    const val CAP_HEVC = 1 shl 2
    const val CAP_H264 = 1 shl 3
    const val CAP_INPUT = 1 shl 4
    const val CAP_SCREEN_OFF = 1 shl 5
    const val CAP_CLIPBOARD = 1 shl 6
    const val CAP_AUDIO_PLAYBACK = 1 shl 7
    const val CAP_AUDIO_SUBMIX = 1 shl 8
    const val CAP_INPROCESS_UDP = 1 shl 9

    // Touch actions
    const val TOUCH_DOWN = 0
    const val TOUCH_MOVE = 1
    const val TOUCH_UP = 2
    const val TOUCH_CANCEL = 3

    // Key actions
    const val KEY_DOWN = 0
    const val KEY_UP = 1
    const val KEY_PRESS_RELEASE = 2

    // Aligned Android Action IDs (#139 + #138 MdAndroidAction)
    const val ACTION_BACK = 1
    const val ACTION_HOME = 2
    const val ACTION_RECENTS = 3
    const val ACTION_WAKE = 4
    const val ACTION_POWER = 5
    const val ACTION_SCREEN_OFF = 6
    const val ACTION_VOLUME_UP = 7
    const val ACTION_VOLUME_DOWN = 8
    const val ACTION_NOTIFICATIONS = 9
    const val ACTION_EXPAND_SETTINGS = 10
    const val ACTION_COLLAPSE_PANELS = 11
    const val ACTION_ROTATE = 12

    // Daemon error codes (matches ShellProtocol.ERR_*)
    const val ERR_AUTH = 1
    const val ERR_PROTOCOL = 2
    const val ERR_VIDEO_FAILED = 3
    const val ERR_AUDIO_FAILED = 4
    const val ERR_INPUT_PERM = 5
    const val ERR_SCREEN_POWER = 6
    const val ERR_CLIPBOARD = 7

    fun writeFrame(out: OutputStream, msgType: Int, payload: ByteArray) {
        require(payload.size <= MAX_PAYLOAD_BYTES) { "Shell IPC payload too large: ${payload.size}" }
        val len = payload.size
        val total = HEADER_BYTES + len
        val frame = ByteArray(total)
        frame[0] = (MAGIC and 0xFF).toByte()
        frame[1] = ((MAGIC ushr 8) and 0xFF).toByte()
        frame[2] = (VERSION and 0xFF).toByte()
        frame[3] = (msgType and 0xFF).toByte()
        frame[4] = (len and 0xFF).toByte()
        frame[5] = ((len ushr 8) and 0xFF).toByte()
        frame[6] = ((len ushr 16) and 0xFF).toByte()
        frame[7] = ((len ushr 24) and 0xFF).toByte()
        if (len > 0) {
            System.arraycopy(payload, 0, frame, HEADER_BYTES, len)
        }
        out.write(frame, 0, total)
        out.flush()
    }

    fun readFrame(input: InputStream): Pair<Int, ByteArray> {
        val dis = if (input is DataInputStream) input else DataInputStream(input)
        val hdrBytes = ByteArray(HEADER_BYTES)
        dis.readFully(hdrBytes)
        val hdr = ByteBuffer.wrap(hdrBytes).order(ByteOrder.LITTLE_ENDIAN)
        val magic = hdr.short.toInt() and 0xFFFF
        val ver = hdr.get().toInt() and 0xFF
        val msgType = hdr.get().toInt() and 0xFF
        val len = hdr.int
        if (magic != MAGIC || ver != VERSION || len < 0 || len > MAX_PAYLOAD_BYTES) {
            throw IOException("Invalid shell IPC frame magic=0x${magic.toString(16)} ver=$ver len=$len")
        }
        val payload = ByteArray(len)
        if (len > 0) {
            dis.readFully(payload)
        }
        return msgType to payload
    }

    fun encodeHello(secret32: ByteArray, probeOnly: Boolean): ByteArray {
        require(secret32.size == 32) { "Shell secret must be 32 bytes" }
        val buf = ByteBuffer.allocate(40).order(ByteOrder.LITTLE_ENDIAN)
        buf.putInt(VERSION)
        buf.putInt(if (probeOnly) HELLO_FLAG_PROBE_ONLY else 0)
        buf.put(secret32)
        return buf.array()
    }

    fun encodeVideoStart(
        maxWidth: Int,
        maxHeight: Int,
        targetFps: Int,
        bitrateBps: Int,
        codec: Int,
        lowLatency: Boolean = true,
        screenOffOnStart: Boolean = false,
    ): ByteArray {
        val buf = ByteBuffer.allocate(14).order(ByteOrder.LITTLE_ENDIAN)
        val wireW = if (maxWidth <= 0) 0 else maxWidth.coerceIn(256, 8192)
        val wireH = if (maxHeight <= 0) 0 else maxHeight.coerceIn(256, 8192)
        buf.putShort(wireW.toShort())
        buf.putShort(wireH.toShort())
        buf.putShort(targetFps.coerceIn(15, 240).toShort())
        buf.putInt(bitrateBps.coerceIn(500_000, 65_000_000))
        buf.put(codec.toByte())
        var flags = 0
        if (lowLatency) flags = flags or 1
        if (screenOffOnStart) flags = flags or 2
        buf.put(flags.toByte())
        buf.putShort(0)
        return buf.array()
    }

    fun encodeBitrate(bitrateBps: Int): ByteArray =
        ByteBuffer.allocate(4).order(ByteOrder.LITTLE_ENDIAN)
            .putInt(bitrateBps.coerceIn(500_000, 65_000_000))
            .array()

    fun encodeAudioStart(
        sampleRate: Int = 48_000,
        channels: Int = 2,
        mode: Int = 0,
        frameSamples: Int = 240,
    ): ByteArray = ByteBuffer.allocate(8).order(ByteOrder.LITTLE_ENDIAN)
        .putInt(sampleRate)
        .put(channels.toByte())
        .put(mode.toByte())
        .putShort(frameSamples.toShort())
        .array()

    fun encodeTouch(action: Int, pointerId: Int, normX: Int, normY: Int, pressure: Int = 65535): ByteArray =
        ByteBuffer.allocate(8).order(ByteOrder.LITTLE_ENDIAN)
            .put(action.toByte())
            .put(pointerId.toByte())
            .putShort(normX.coerceIn(0, 65535).toShort())
            .putShort(normY.coerceIn(0, 65535).toShort())
            .putShort(pressure.coerceIn(0, 65535).toShort())
            .array()

    fun encodeScroll(normX: Int, normY: Int, dxPx: Int, dyPx: Int, phase: Int): ByteArray =
        ByteBuffer.allocate(16).order(ByteOrder.LITTLE_ENDIAN)
            .putShort(normX.coerceIn(0, 65535).toShort())
            .putShort(normY.coerceIn(0, 65535).toShort())
            .putInt(dxPx)
            .putInt(dyPx)
            .put(phase.toByte())
            .put(0).put(0).put(0)
            .array()

    fun encodeKey(action: Int, repeat: Int, androidKeyCode: Int, androidMetaState: Int): ByteArray =
        ByteBuffer.allocate(8).order(ByteOrder.LITTLE_ENDIAN)
            .put(action.toByte())
            .put(repeat.toByte())
            .putShort(androidKeyCode.toShort())
            .putInt(androidMetaState)
            .array()

    fun encodeAction(actionId: Int, flags: Int = 0): ByteArray =
        byteArrayOf(actionId.toByte(), flags.toByte())

    fun encodeScreenOff(off: Boolean): ByteArray =
        byteArrayOf(if (off) 1 else 0)

    fun encodeClipboardSet(text: String, paste: Boolean): ByteArray {
        val bytes = text.toByteArray(Charsets.UTF_8)
        val out = ByteArray(1 + bytes.size)
        out[0] = if (paste) 1 else 0
        System.arraycopy(bytes, 0, out, 1, bytes.size)
        return out
    }

    fun encodeUdpStart(
        port: Int,
        maxBitrateKbps: Int,
        defaultBitrateKbps: Int,
        lanFloorKbps: Int,
        seed64: ByteArray,
        hostName: String,
        clients: List<ShellUdpClientEntry>,
    ): ByteArray {
        require(seed64.size == 64) { "Host UDP identity seed must be 64 bytes" }
        val hostNameBytes = hostName.toByteArray(Charsets.UTF_8).let {
            if (it.size <= 128) it else it.copyOf(128)
        }
        val validClients = clients.filter { it.x25519Pk.size == 32 && it.ed25519Pk.size == 32 }.take(128)
        val encodedNames = validClients.map { c ->
            c.deviceName.toByteArray(Charsets.UTF_8).let { if (it.size <= 128) it else it.copyOf(128) }
        }
        var total = 2 + 4 + 4 + 4 + 64 + 2 + hostNameBytes.size + 2
        for (nb in encodedNames) {
            total += 32 + 32 + 2 + nb.size
        }
        val buf = ByteBuffer.allocate(total).order(ByteOrder.LITTLE_ENDIAN)
        buf.putShort(port.coerceIn(0, 65535).toShort())
        buf.putInt(maxBitrateKbps.coerceAtLeast(500))
        buf.putInt(defaultBitrateKbps.coerceAtLeast(500))
        buf.putInt(lanFloorKbps.coerceAtLeast(500))
        buf.put(seed64)
        buf.putShort(hostNameBytes.size.toShort())
        buf.put(hostNameBytes)
        buf.putShort(validClients.size.toShort())
        for (i in validClients.indices) {
            val c = validClients[i]
            val nb = encodedNames[i]
            buf.put(c.x25519Pk)
            buf.put(c.ed25519Pk)
            buf.putShort(nb.size.toShort())
            buf.put(nb)
        }
        return buf.array()
    }

    fun encodeUdpUpsertClient(x25519Pk: ByteArray, ed25519Pk: ByteArray, deviceName: String): ByteArray {
        require(x25519Pk.size == 32 && ed25519Pk.size == 32) { "Client keys must be 32 bytes each" }
        val nameBytes = deviceName.toByteArray(Charsets.UTF_8).let {
            if (it.size <= 128) it else it.copyOf(128)
        }
        val buf = ByteBuffer.allocate(32 + 32 + 2 + nameBytes.size).order(ByteOrder.LITTLE_ENDIAN)
        buf.put(x25519Pk)
        buf.put(ed25519Pk)
        buf.putShort(nameBytes.size.toShort())
        buf.put(nameBytes)
        return buf.array()
    }

    fun encodeUdpRemoveClient(x25519Pk: ByteArray): ByteArray {
        require(x25519Pk.size == 32) { "Client X25519 key must be 32 bytes" }
        return x25519Pk.copyOf()
    }

    fun encodeUdpLinkBudget(defaultBitrateKbps: Int, maxBitrateKbps: Int, lanFloorKbps: Int): ByteArray =
        ByteBuffer.allocate(12).order(ByteOrder.LITTLE_ENDIAN)
            .putInt(defaultBitrateKbps.coerceAtLeast(500))
            .putInt(maxBitrateKbps.coerceAtLeast(500))
            .putInt(lanFloorKbps.coerceAtLeast(500))
            .array()

    fun decodeUdpAck(payload: ByteArray): ShellUdpAck {
        if (payload.size < 12) throw IOException("Short S2C_UDP_ACK: ${payload.size}")
        val buf = ByteBuffer.wrap(payload).order(ByteOrder.LITTLE_ENDIAN)
        val reqOp = buf.get().toInt() and 0xFF
        val ok = buf.get().toInt() != 0
        val value = buf.long
        val errLen = (buf.short.toInt() and 0xFFFF).coerceAtMost(payload.size - 12)
        val err = if (errLen > 0) String(payload, 12, errLen, Charsets.UTF_8) else ""
        return ShellUdpAck(reqOp, ok, value, err)
    }

    fun decodeUdpState(payload: ByteArray): ShellUdpState {
        if (payload.size < 22) throw IOException("Short S2C_UDP_STATE: ${payload.size}")
        val buf = ByteBuffer.wrap(payload).order(ByteOrder.LITTLE_ENDIAN)
        val state = buf.get().toInt() and 0xFF
        val streaming = buf.get().toInt() != 0
        val codec = buf.get().toInt() and 0xFF
        buf.get() // reserved
        val width = buf.short.toInt() and 0xFFFF
        val height = buf.short.toInt() and 0xFFFF
        val fpsX10 = buf.short.toInt() and 0xFFFF
        val bitrateKbps = buf.int
        val rttUs = buf.int
        val ipLen = buf.short.toInt() and 0xFFFF
        if (buf.remaining() < ipLen + 2) throw IOException("Truncated S2C_UDP_STATE peerIp")
        val ipBytes = ByteArray(ipLen)
        if (ipLen > 0) buf.get(ipBytes)
        val nameLen = (buf.short.toInt() and 0xFFFF).coerceAtMost(buf.remaining())
        val nameBytes = ByteArray(nameLen)
        if (nameLen > 0) buf.get(nameBytes)
        return ShellUdpState(
            state = state,
            streaming = streaming,
            codec = codec,
            width = width,
            height = height,
            fpsX10 = fpsX10,
            bitrateKbps = bitrateKbps,
            rttUs = rttUs,
            peerIp = String(ipBytes, Charsets.UTF_8),
            peerName = String(nameBytes, Charsets.UTF_8),
        )
    }

    fun decodeHelloAck(payload: ByteArray): ShellHelloAck {
        if (payload.size < 24) throw IOException("Short S2C_HELLO_ACK: ${payload.size}")
        val buf = ByteBuffer.wrap(payload).order(ByteOrder.LITTLE_ENDIAN)
        val ver = buf.int
        val api = buf.int
        val caps = buf.int
        val w = buf.short.toInt() and 0xFFFF
        val h = buf.short.toInt() and 0xFFFF
        val rot = buf.get().toInt() and 0xFF
        val screenOn = buf.get().toInt() != 0
        val screenOff = buf.get().toInt() != 0
        val locked = buf.get().toInt() != 0
        val maxHz = buf.short.toInt() and 0xFFFF
        val nameLen = buf.short.toInt() and 0xFFFF
        val avail = (payload.size - 24).coerceAtLeast(0)
        val safeLen = minOf(nameLen, avail)
        val name = if (safeLen > 0) String(payload, 24, safeLen, Charsets.UTF_8) else ""
        return ShellHelloAck(ver, api, caps, w, h, rot, screenOn, screenOff, locked, maxHz, name)
    }

    fun decodeDisplayInfo(payload: ByteArray): ShellDisplayInfo {
        if (payload.size < 12) throw IOException("Short S2C_DISPLAY_INFO: ${payload.size}")
        val buf = ByteBuffer.wrap(payload).order(ByteOrder.LITTLE_ENDIAN)
        val w = buf.short.toInt() and 0xFFFF
        val h = buf.short.toInt() and 0xFFFF
        val rot = buf.get().toInt() and 0xFF
        val screenOn = buf.get().toInt() != 0
        val screenOff = buf.get().toInt() != 0
        val locked = buf.get().toInt() != 0
        val maxHz = buf.short.toInt() and 0xFFFF
        val dpi = buf.short.toInt() and 0xFFFF
        return ShellDisplayInfo(w, h, rot, screenOn, screenOff, locked, maxHz, dpi)
    }

    fun decodeVideoFrame(payload: ByteArray): ShellVideoFrame {
        if (payload.size < 20) throw IOException("Short S2C_VIDEO_FRAME: ${payload.size}")
        val buf = ByteBuffer.wrap(payload).order(ByteOrder.LITTLE_ENDIAN)
        val frameId = buf.int
        val ptsUs = buf.long
        val w = buf.short.toInt() and 0xFFFF
        val h = buf.short.toInt() and 0xFFFF
        val codec = buf.get().toInt() and 0xFF
        val flags = buf.get().toInt() and 0xFF
        val rot = buf.get().toInt() and 0xFF
        buf.get() // reserved
        val data = payload.copyOfRange(20, payload.size)
        return ShellVideoFrame(frameId, ptsUs, w, h, codec, flags, rot, data)
    }

    fun decodeAudioFrame(payload: ByteArray): ShellAudioFrame {
        if (payload.size < 20) throw IOException("Short S2C_AUDIO_FRAME: ${payload.size}")
        val buf = ByteBuffer.wrap(payload).order(ByteOrder.LITTLE_ENDIAN)
        val seq = buf.int
        val ptsUs = buf.long
        val sr = buf.int
        val ch = buf.get().toInt() and 0xFF
        val fmt = buf.get().toInt() and 0xFF
        val samples = buf.short.toInt() and 0xFFFF
        val data = payload.copyOfRange(20, payload.size)
        return ShellAudioFrame(seq, ptsUs, sr, ch, fmt, samples, data)
    }
}

/**
 * Loopback TCP client (`127.0.0.1:47919`) communicating with UID-2000 ShellHostMain.
 * Loopback TCP bypasses Android 11-16 SELinux `untrusted_app -> shell` UNIX socket denials
 * while enforcing constant-time 32-byte shared secret authentication in `C2S_HELLO`.
 */
internal class ShellDaemonClient(
    private val ipcHost: String = ShellIpcWire.DEFAULT_IPC_HOST,
    private val ipcPort: Int = ShellIpcWire.DEFAULT_IPC_PORT,
) {
    private val writeLock = Any()
    private val udpRpcLock = Any()
    private val udpAckLock = Any()
    private var pendingAckOp: Int = -1
    private var pendingAckLatch: CountDownLatch? = null
    private var pendingAckResult: ShellUdpAck? = null
    private val running = AtomicBoolean(false)
    private val staleDeltaDrops = AtomicLong(0L)
    @Volatile private var socket: Socket? = null
    @Volatile private var output: OutputStream? = null
    @Volatile private var readerThread: Thread? = null
    @Volatile var lastAck: ShellHelloAck? = null
        private set

    val isConnected: Boolean
        get() = running.get() && socket != null

    val staleDeltaDropCount: Long
        get() = staleDeltaDrops.get()

    private fun openLoopbackSocket(timeoutMs: Int): Socket {
        val sock = Socket()
        try {
            sock.tcpNoDelay = true
            // Keep loopback socket buffers tight (128 KiB) to prevent multi-frame FIFO bufferbloat.
            runCatching { sock.sendBufferSize = LOOPBACK_SOCKET_BUFFER_BYTES }
            runCatching { sock.receiveBufferSize = LOOPBACK_SOCKET_BUFFER_BYTES }
            val addr = if (ipcHost == ShellIpcWire.DEFAULT_IPC_HOST) {
                InetAddress.getByAddress(byteArrayOf(127, 0, 0, 1))
            } else {
                InetAddress.getByName(ipcHost)
            }
            sock.connect(InetSocketAddress(addr, ipcPort), timeoutMs)
            sock.soTimeout = timeoutMs
            return sock
        } catch (ex: Throwable) {
            runCatching { sock.close() }
            throw ex
        }
    }

    /** Non-disruptive availability probe using PROBE_ONLY flag. */
    fun probe(secret32: ByteArray, timeoutMs: Int = 1_500): ShellHelloAck? {
        if (secret32.size != 32) return null
        var sock: Socket? = null
        return try {
            sock = openLoopbackSocket(timeoutMs)
            ShellIpcWire.writeFrame(
                sock.getOutputStream(),
                ShellIpcWire.C2S_HELLO,
                ShellIpcWire.encodeHello(secret32, probeOnly = true),
            )
            val (type, payload) = ShellIpcWire.readFrame(BufferedInputStream(sock.getInputStream()))
            if (type == ShellIpcWire.S2C_HELLO_ACK) {
                ShellIpcWire.decodeHelloAck(payload).also { lastAck = it }
            } else {
                Log.w(TAG, "Shell daemon probe returned unexpected frame type=0x${type.toString(16)}")
                null
            }
        } catch (ex: Throwable) {
            Log.w(TAG, "Shell daemon probe failed ($ipcHost:$ipcPort): ${ex.javaClass.simpleName}: ${ex.message}")
            null
        } finally {
            runCatching { sock?.close() }
        }
    }

    /** Connects an active streaming/control session to ShellHostMain. */
    fun connect(secret32: ByteArray, listener: ShellDaemonListener, timeoutMs: Int = 2_000): ShellHelloAck? {
        disconnect()
        if (secret32.size != 32) return null
        var sock: Socket? = null
        try {
            sock = openLoopbackSocket(timeoutMs)
            val out = sock.getOutputStream()
            val inp = BufferedInputStream(sock.getInputStream(), 65536)
            ShellIpcWire.writeFrame(
                out,
                ShellIpcWire.C2S_HELLO,
                ShellIpcWire.encodeHello(secret32, probeOnly = false),
            )
            val (type, payload) = ShellIpcWire.readFrame(inp)
            if (type != ShellIpcWire.S2C_HELLO_ACK) {
                runCatching { sock.close() }
                return null
            }
            val ack = ShellIpcWire.decodeHelloAck(payload)
            sock.soTimeout = 0
            socket = sock
            output = out
            lastAck = ack
            staleDeltaDrops.set(0L)
            running.set(true)

            val t = Thread({ readLoop(inp, listener) }, "FastControl-ShellIpcRx").apply {
                isDaemon = true
            }
            readerThread = t
            t.start()
            return ack
        } catch (ex: Throwable) {
            Log.w(TAG, "Shell daemon connect failed ($ipcHost:$ipcPort): ${ex.javaClass.simpleName}: ${ex.message}")
            runCatching { sock?.close() }
            return null
        }
    }

    fun disconnect() {
        val wasRunning = running.getAndSet(false)
        val s = socket
        socket = null
        output = null
        if (s != null) {
            runCatching { s.shutdownInput() }
            runCatching { s.shutdownOutput() }
            runCatching { s.close() }
        }
        val t = readerThread
        readerThread = null
        if (wasRunning && t != null && t !== Thread.currentThread()) {
            t.interrupt()
            runCatching { t.join(300) }
        }
    }

    fun startVideo(
        maxWidth: Int,
        maxHeight: Int,
        targetFps: Int,
        bitrateBps: Int,
        codec: Int,
        screenOffOnStart: Boolean = false,
    ): Boolean = send(
        ShellIpcWire.C2S_VIDEO_START,
        ShellIpcWire.encodeVideoStart(
            maxWidth = maxWidth,
            maxHeight = maxHeight,
            targetFps = targetFps,
            bitrateBps = bitrateBps,
            codec = codec,
            lowLatency = true,
            screenOffOnStart = screenOffOnStart,
        ),
    )

    fun stopVideo(): Boolean = send(ShellIpcWire.C2S_VIDEO_STOP, ByteArray(0))

    fun requestKeyframe(): Boolean = send(ShellIpcWire.C2S_VIDEO_KEYFRAME, ByteArray(0))

    fun setBitrate(bitrateBps: Int): Boolean =
        send(ShellIpcWire.C2S_VIDEO_SET_BITRATE, ShellIpcWire.encodeBitrate(bitrateBps))

    fun startAudio(sampleRate: Int = 48_000, channels: Int = 2, mode: Int = 0, frameSamples: Int = 240): Boolean =
        send(ShellIpcWire.C2S_AUDIO_START, ShellIpcWire.encodeAudioStart(sampleRate, channels, mode, frameSamples))

    fun stopAudio(): Boolean = send(ShellIpcWire.C2S_AUDIO_STOP, ByteArray(0))

    fun sendTouch(action: Int, pointerId: Int, normX: Int, normY: Int, pressure: Int = 65535): Boolean =
        send(ShellIpcWire.C2S_INPUT_TOUCH, ShellIpcWire.encodeTouch(action, pointerId, normX, normY, pressure))

    fun sendScroll(normX: Int, normY: Int, dxPx: Int, dyPx: Int, phase: Int): Boolean =
        send(ShellIpcWire.C2S_INPUT_SCROLL, ShellIpcWire.encodeScroll(normX, normY, dxPx, dyPx, phase))

    fun sendKey(action: Int, androidKeyCode: Int, androidMetaState: Int, repeat: Int = 0): Boolean =
        send(ShellIpcWire.C2S_INPUT_KEY, ShellIpcWire.encodeKey(action, repeat, androidKeyCode, androidMetaState))

    fun sendText(text: String): Boolean {
        if (text.isEmpty()) return true
        val bytes = text.toByteArray(Charsets.UTF_8)
        val clipped = if (bytes.size <= 4096) bytes else bytes.copyOf(4096)
        return send(ShellIpcWire.C2S_INPUT_TEXT, clipped)
    }

    fun sendAction(actionId: Int, flags: Int = 0): Boolean =
        send(ShellIpcWire.C2S_INPUT_ACTION, ShellIpcWire.encodeAction(actionId, flags))

    fun setScreenOff(off: Boolean): Boolean =
        send(ShellIpcWire.C2S_SET_SCREEN_OFF, ShellIpcWire.encodeScreenOff(off))

    fun requestClipboardGet(): Boolean = send(ShellIpcWire.C2S_CLIPBOARD_GET, ByteArray(0))

    fun setClipboardText(text: String, paste: Boolean): Boolean =
        send(ShellIpcWire.C2S_CLIPBOARD_SET, ShellIpcWire.encodeClipboardSet(text, paste))

    fun requestDisplayInfo(): Boolean = send(ShellIpcWire.C2S_GET_DISPLAY_INFO, ByteArray(0))

    fun startDirectUdp(
        port: Int,
        maxBitrateKbps: Int,
        defaultBitrateKbps: Int,
        lanFloorKbps: Int,
        seed64: ByteArray,
        hostName: String,
        clients: List<ShellUdpClientEntry>,
        timeoutMs: Long = 2_000L,
    ): ShellUdpAck? {
        val payload = ShellIpcWire.encodeUdpStart(
            port = port,
            maxBitrateKbps = maxBitrateKbps,
            defaultBitrateKbps = defaultBitrateKbps,
            lanFloorKbps = lanFloorKbps,
            seed64 = seed64,
            hostName = hostName,
            clients = clients,
        )
        return try {
            sendUdpRpc(ShellIpcWire.C2S_UDP_START, payload, timeoutMs)
        } finally {
            payload.fill(0)
        }
    }

    fun stopDirectUdp(timeoutMs: Long = 2_000L): ShellUdpAck? =
        sendUdpRpc(ShellIpcWire.C2S_UDP_STOP, ByteArray(0), timeoutMs)

    fun upsertDirectUdpClient(
        x25519Pk: ByteArray,
        ed25519Pk: ByteArray,
        deviceName: String,
        timeoutMs: Long = 2_000L,
    ): ShellUdpAck? = sendUdpRpc(
        ShellIpcWire.C2S_UDP_UPSERT_CLIENT,
        ShellIpcWire.encodeUdpUpsertClient(x25519Pk, ed25519Pk, deviceName),
        timeoutMs,
    )

    fun removeDirectUdpClient(x25519Pk: ByteArray, timeoutMs: Long = 2_000L): ShellUdpAck? =
        sendUdpRpc(ShellIpcWire.C2S_UDP_REMOVE_CLIENT, ShellIpcWire.encodeUdpRemoveClient(x25519Pk), timeoutMs)

    fun setDirectUdpLinkBudget(
        defaultBitrateKbps: Int,
        maxBitrateKbps: Int,
        lanFloorKbps: Int,
        timeoutMs: Long = 2_000L,
    ): ShellUdpAck? = sendUdpRpc(
        ShellIpcWire.C2S_UDP_SET_LINK_BUDGET,
        ShellIpcWire.encodeUdpLinkBudget(defaultBitrateKbps, maxBitrateKbps, lanFloorKbps),
        timeoutMs,
    )

    fun disconnectDirectUdpPeer(timeoutMs: Long = 2_000L): ShellUdpAck? =
        sendUdpRpc(ShellIpcWire.C2S_UDP_DISCONNECT_PEER, ByteArray(0), timeoutMs)

    private fun sendUdpRpc(op: Int, payload: ByteArray, timeoutMs: Long): ShellUdpAck? {
        if (!running.get()) return null
        synchronized(udpRpcLock) {
            if (!running.get()) return null
            val latch = CountDownLatch(1)
            synchronized(udpAckLock) {
                pendingAckOp = op
                pendingAckResult = null
                pendingAckLatch = latch
            }
            val sent = send(op, payload)
            if (!sent) {
                synchronized(udpAckLock) {
                    if (pendingAckLatch === latch) {
                        pendingAckOp = -1
                        pendingAckLatch = null
                        pendingAckResult = null
                    }
                }
                return null
            }
            runCatching { latch.await(timeoutMs, TimeUnit.MILLISECONDS) }
            return synchronized(udpAckLock) {
                val res = if (pendingAckLatch === latch) pendingAckResult else null
                if (pendingAckLatch === latch) {
                    pendingAckOp = -1
                    pendingAckLatch = null
                    pendingAckResult = null
                }
                res
            }
        }
    }

    private fun failPendingUdpAck() {
        synchronized(udpAckLock) {
            pendingAckOp = -1
            pendingAckResult = null
            pendingAckLatch?.countDown()
        }
    }

    /** One-shot synchronous clipboard read when no streaming session is open. */
    fun readClipboardOneShot(secret32: ByteArray, timeoutMs: Int = 1_500): String? {
        if (secret32.size != 32) return null
        var sock: Socket? = null
        return try {
            sock = openLoopbackSocket(timeoutMs)
            val out = sock.getOutputStream()
            val inp = BufferedInputStream(sock.getInputStream())
            ShellIpcWire.writeFrame(out, ShellIpcWire.C2S_HELLO, ShellIpcWire.encodeHello(secret32, probeOnly = true))
            val (t1, _) = ShellIpcWire.readFrame(inp)
            if (t1 != ShellIpcWire.S2C_HELLO_ACK) return null
            ShellIpcWire.writeFrame(out, ShellIpcWire.C2S_CLIPBOARD_GET, ByteArray(0))
            for (i in 0 until 8) {
                val (t2, p2) = ShellIpcWire.readFrame(inp)
                if (t2 == ShellIpcWire.S2C_CLIPBOARD_DATA && p2.size >= 1) {
                    return String(p2, 1, p2.size - 1, Charsets.UTF_8)
                }
                if (t2 == ShellIpcWire.S2C_ERROR) return null
            }
            null
        } catch (ex: Throwable) {
            Log.w(TAG, "Shell daemon clipboard read failed: ${ex.javaClass.simpleName}: ${ex.message}")
            null
        } finally {
            runCatching { sock?.close() }
        }
    }

    /** One-shot action/clipboard push when idle (flushes via PING/PONG before closing). */
    fun runOneShot(secret32: ByteArray, timeoutMs: Int = 1_500, block: (OutputStream) -> Unit): Boolean {
        if (secret32.size != 32) return false
        var sock: Socket? = null
        return try {
            sock = openLoopbackSocket(timeoutMs)
            val out = sock.getOutputStream()
            val inp = BufferedInputStream(sock.getInputStream())
            ShellIpcWire.writeFrame(out, ShellIpcWire.C2S_HELLO, ShellIpcWire.encodeHello(secret32, probeOnly = true))
            val (t1, _) = ShellIpcWire.readFrame(inp)
            if (t1 != ShellIpcWire.S2C_HELLO_ACK) return false
            block(out)
            val pingPayload = ByteBuffer.allocate(8).order(ByteOrder.LITTLE_ENDIAN)
                .putLong(System.nanoTime() / 1_000L).array()
            ShellIpcWire.writeFrame(out, ShellIpcWire.C2S_PING, pingPayload)
            // Drain any intermediate notifications until S2C_PONG confirms execution.
            for (i in 0 until 8) {
                val (rt, _) = ShellIpcWire.readFrame(inp)
                if (rt == ShellIpcWire.S2C_PONG) return true
                if (rt == ShellIpcWire.S2C_ERROR) return false
            }
            true
        } catch (ex: Throwable) {
            Log.w(TAG, "Shell daemon one-shot failed: ${ex.javaClass.simpleName}: ${ex.message}")
            false
        } finally {
            runCatching { sock?.close() }
        }
    }

    /** Cleanly shuts down the UID-2000 ShellHostMain daemon via C2S_SHUTDOWN. */
    fun shutdownDaemon(secret32: ByteArray, timeoutMs: Int = 1_500): Boolean {
        if (secret32.size != 32) return false
        var sock: Socket? = null
        return try {
            sock = openLoopbackSocket(timeoutMs)
            val out = sock.getOutputStream()
            val inp = BufferedInputStream(sock.getInputStream())
            ShellIpcWire.writeFrame(out, ShellIpcWire.C2S_HELLO, ShellIpcWire.encodeHello(secret32, probeOnly = false))
            val (t1, _) = ShellIpcWire.readFrame(inp)
            if (t1 != ShellIpcWire.S2C_HELLO_ACK) return false
            ShellIpcWire.writeFrame(out, ShellIpcWire.C2S_SHUTDOWN, ByteArray(0))
            true
        } catch (ex: Throwable) {
            Log.w(TAG, "Shell daemon shutdown failed: ${ex.javaClass.simpleName}: ${ex.message}")
            false
        } finally {
            runCatching { sock?.close() }
        }
    }

    private fun send(msgType: Int, payload: ByteArray): Boolean {
        if (!running.get()) return false
        synchronized(writeLock) {
            val out = output ?: return false
            return try {
                ShellIpcWire.writeFrame(out, msgType, payload)
                true
            } catch (ex: Throwable) {
                Log.w(TAG, "Shell IPC send failed (type=0x${msgType.toString(16)}): ${ex.message}")
                false
            }
        }
    }

    private fun readLoop(inp: InputStream, listener: ShellDaemonListener) {
        runCatching { Process.setThreadPriority(Process.THREAD_PRIORITY_URGENT_DISPLAY) }
        val dis = DataInputStream(inp)
        val hdrBytes = ByteArray(ShellIpcWire.HEADER_BYTES)
        val hdrBuf = ByteBuffer.wrap(hdrBytes).order(ByteOrder.LITTLE_ENDIAN)
        val chunkScratch = ByteArray(65_536)
        var videoDirectBuf = ByteBuffer.allocateDirect(INITIAL_DIRECT_VIDEO_BUF_BYTES)
            .order(ByteOrder.LITTLE_ENDIAN)
        var awaitingFreshIdr = false
        var lastStaleIdrReqUs = 0L

        try {
            while (running.get()) {
                dis.readFully(hdrBytes)
                hdrBuf.clear()
                val magic = hdrBuf.short.toInt() and 0xFFFF
                val ver = hdrBuf.get().toInt() and 0xFF
                val type = hdrBuf.get().toInt() and 0xFF
                val len = hdrBuf.int
                if (magic != ShellIpcWire.MAGIC || ver != ShellIpcWire.VERSION ||
                    len < 0 || len > ShellIpcWire.MAX_PAYLOAD_BYTES
                ) {
                    throw IOException("Invalid shell IPC frame magic=0x${magic.toString(16)} ver=$ver len=$len")
                }

                if (type == ShellIpcWire.S2C_VIDEO_FRAME) {
                    if (len < 20) {
                        if (len > 0) skipFully(dis, len, chunkScratch)
                        continue
                    }
                    if (len > videoDirectBuf.capacity()) {
                        val nextCap = maxOf(len, videoDirectBuf.capacity() * 2)
                            .coerceAtMost(ShellIpcWire.MAX_PAYLOAD_BYTES)
                        videoDirectBuf = ByteBuffer.allocateDirect(nextCap)
                            .order(ByteOrder.LITTLE_ENDIAN)
                    }
                    readFullyIntoDirectBuffer(dis, videoDirectBuf, len, chunkScratch)

                    val frameId = videoDirectBuf.getInt(0)
                    val ptsUs = videoDirectBuf.getLong(4)
                    val width = videoDirectBuf.getShort(12).toInt() and 0xFFFF
                    val height = videoDirectBuf.getShort(14).toInt() and 0xFFFF
                    val codec = videoDirectBuf.get(16).toInt() and 0xFF
                    val flags = videoDirectBuf.get(17).toInt() and 0xFF
                    val rotation = videoDirectBuf.get(18).toInt() and 0xFF
                    val annexBLen = len - 20
                    if (annexBLen <= 0) continue

                    val isKey = (flags and 0x01) != 0
                    val nowUs = SystemClock.elapsedRealtimeNanos() / 1_000L
                    if (isKey) {
                        if (awaitingFreshIdr) {
                            Log.i(TAG, "Recovered on IDR frameId=$frameId after staleDeltaDrops=${staleDeltaDrops.get()}")
                        }
                        awaitingFreshIdr = false
                    } else if (awaitingFreshIdr || isStaleDeltaFrame(nowUs, ptsUs)) {
                        val wasAwaiting = awaitingFreshIdr
                        val ageUs = if (nowUs > 0L && ptsUs > 0L && nowUs > ptsUs) nowUs - ptsUs else -1L
                        val totalDrops = staleDeltaDrops.incrementAndGet()
                        awaitingFreshIdr = true
                        Log.w(
                            TAG,
                            "Dropped stale delta frameId=$frameId ageUs=$ageUs awaitingIdr=$wasAwaiting totalDrops=$totalDrops",
                        )
                        if (nowUs > 0L && nowUs - lastStaleIdrReqUs >= STALE_IDR_COALESCE_US) {
                            lastStaleIdrReqUs = nowUs
                            requestKeyframe()
                        }
                        continue
                    }

                    listener.onVideoFrameDirect(
                        directBuf = videoDirectBuf,
                        offset = 20,
                        length = annexBLen,
                        frameId = frameId,
                        ptsUs = ptsUs,
                        width = width,
                        height = height,
                        codec = codec,
                        flags = flags,
                        rotation = rotation,
                    )
                    continue
                }

                val payload = ByteArray(len)
                if (len > 0) {
                    dis.readFully(payload)
                }
                when (type) {
                    ShellIpcWire.S2C_AUDIO_FRAME -> listener.onAudioFrame(ShellIpcWire.decodeAudioFrame(payload))
                    ShellIpcWire.S2C_DISPLAY_INFO -> listener.onDisplayInfo(ShellIpcWire.decodeDisplayInfo(payload))
                    ShellIpcWire.S2C_CLIPBOARD_DATA -> {
                        if (payload.isNotEmpty()) {
                            val src = payload[0].toInt() and 0xFF
                            val txt = if (payload.size > 1) String(payload, 1, payload.size - 1, Charsets.UTF_8) else ""
                            listener.onClipboardData(src, txt)
                        }
                    }
                    ShellIpcWire.S2C_UDP_ACK -> {
                        val ack = ShellIpcWire.decodeUdpAck(payload)
                        synchronized(udpAckLock) {
                            if (pendingAckOp == ack.reqOp && pendingAckLatch != null) {
                                pendingAckResult = ack
                                pendingAckLatch?.countDown()
                            }
                        }
                        listener.onDirectUdpAck(ack)
                    }
                    ShellIpcWire.S2C_UDP_STATE -> {
                        listener.onDirectUdpState(ShellIpcWire.decodeUdpState(payload))
                    }
                    ShellIpcWire.S2C_UDP_CLIPBOARD_IMAGE -> {
                        if (payload.size > 1) {
                            val paste = payload[0].toInt() != 0
                            val img = payload.copyOfRange(1, payload.size)
                            listener.onDirectUdpClipboardImage(img, paste)
                        }
                    }
                    ShellIpcWire.S2C_ERROR -> {
                        if (payload.size >= 4) {
                            val bb = ByteBuffer.wrap(payload).order(ByteOrder.LITTLE_ENDIAN)
                            val code = bb.short.toInt() and 0xFFFF
                            val mlen = (bb.short.toInt() and 0xFFFF).coerceAtMost(payload.size - 4)
                            val msg = if (mlen > 0) String(payload, 4, mlen, Charsets.UTF_8) else ""
                            listener.onError(code, msg)
                        }
                    }
                }
            }
        } catch (_: EOFException) {
            // Normal daemon disconnect.
        } catch (ex: Throwable) {
            if (running.get()) {
                Log.w(TAG, "Shell IPC read loop ended: ${ex.message}")
            }
        } finally {
            val notify = running.getAndSet(false)
            failPendingUdpAck()
            val s = socket
            socket = null
            output = null
            runCatching { s?.close() }
            if (notify) {
                listener.onDisconnected()
            }
        }
    }

    private fun readFullyIntoDirectBuffer(
        dis: DataInputStream,
        dst: ByteBuffer,
        totalBytes: Int,
        scratch: ByteArray,
    ) {
        dst.clear()
        dst.limit(totalBytes)
        var remaining = totalBytes
        while (remaining > 0) {
            val chunk = minOf(remaining, scratch.size)
            dis.readFully(scratch, 0, chunk)
            dst.put(scratch, 0, chunk)
            remaining -= chunk
        }
        dst.flip()
    }

    private fun skipFully(dis: DataInputStream, totalBytes: Int, scratch: ByteArray) {
        var remaining = totalBytes
        while (remaining > 0) {
            val chunk = minOf(remaining, scratch.size)
            dis.readFully(scratch, 0, chunk)
            remaining -= chunk
        }
    }

    companion object {
        private const val TAG = "FastControlShellIpc"
        private const val LOOPBACK_SOCKET_BUFFER_BYTES = 128 * 1024
        private const val INITIAL_DIRECT_VIDEO_BUF_BYTES = 512 * 1024
        internal const val STALE_DELTA_THRESHOLD_US = 150_000L
        private const val STALE_IDR_COALESCE_US = 150_000L

        internal fun isStaleDeltaFrame(
            nowUs: Long,
            framePtsUs: Long,
            thresholdUs: Long = STALE_DELTA_THRESHOLD_US,
        ): Boolean {
            if (nowUs <= 0L || framePtsUs <= 0L || nowUs <= framePtsUs) return false
            return (nowUs - framePtsUs) > thresholdUs
        }
    }
}
