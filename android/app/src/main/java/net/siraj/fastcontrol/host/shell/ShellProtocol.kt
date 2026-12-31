package net.siraj.fastcontrol.host.shell

import java.io.EOFException
import java.io.IOException
import java.io.InputStream
import java.io.OutputStream
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.nio.charset.StandardCharsets
import java.security.MessageDigest
import java.util.concurrent.locks.ReentrantLock
import kotlin.concurrent.withLock

/**
 * Pure-JVM little-endian binary IPC framing and message codecs for the
 * loopback-only TCP (`127.0.0.1:47919`) channel between `AndroidHostService`
 * and the UID-2000 `ShellHostMain` daemon.
 */
object ShellProtocol {
    const val LOOPBACK_HOST = "127.0.0.1"
    const val DEFAULT_PORT = 47919
    const val SOCKET_NAME = "fastcontrol_shell_v1"
    const val DEFAULT_SECRET_FILE = "/data/local/tmp/fastcontrol_shell.secret"
    const val DEFAULT_APP_PACKAGE = "net.siraj.fastcontrol"

    const val ACTION_SHELL_SECRET = "net.siraj.fastcontrol.ACTION_SHELL_SECRET"
    const val EXTRA_SECRET = "secret"
    const val BOOTSTRAP_RECEIVER_COMPONENT = "net.siraj.fastcontrol/.host.HostShellBootstrapReceiver"

    /** Little-endian bytes 'F' (0x46), 'C' (0x43). */
    const val FRAME_MAGIC = 0x4346
    const val PROTOCOL_VERSION = 1
    const val HEADER_LEN = 8
    const val MAX_PAYLOAD_LEN = 4 * 1024 * 1024
    const val MAX_TEXT_LEN = 4096
    const val MAX_CLIPBOARD_LEN = 1024 * 1024
    const val SECRET_LEN = 32

    // Client -> Shell Daemon (C2S_*)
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

    // Shell Daemon -> Client (S2C_*)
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

    // Codecs (matches MdVideoCodec in md_types.h)
    const val CODEC_HEVC = 1
    const val CODEC_H264 = 2

    // Video start flags
    const val VIDEO_START_FLAG_LOW_LATENCY = 1 shl 0
    const val VIDEO_START_FLAG_SCREEN_OFF_ON_START = 1 shl 1

    // Video frame flags (bit 0 and bit 1 match MD_VIDEO_FLAG_KEYFRAME / MD_VIDEO_FLAG_CONFIG)
    const val VIDEO_FLAG_KEYFRAME = 1 shl 0
    const val VIDEO_FLAG_CONFIG = 1 shl 1
    const val VIDEO_FLAG_CONFIG_ONLY = 1 shl 2

    // Audio format and modes (PCM16 matches MD_AUDIO_FMT_PCM16 = 1)
    const val AUDIO_FMT_PCM16 = 1
    const val AUDIO_MODE_AUTO = 0
    const val AUDIO_MODE_PLAYBACK_MUTE_PHONE = 1
    const val AUDIO_MODE_PLAYBACK_KEEP_PHONE = 2
    const val AUDIO_MODE_REMOTE_SUBMIX = 3

    // Touch actions
    const val TOUCH_DOWN = 0
    const val TOUCH_MOVE = 1
    const val TOUCH_UP = 2
    const val TOUCH_CANCEL = 3

    // Key actions
    const val KEY_DOWN = 0
    const val KEY_UP = 1
    const val KEY_PRESS_RELEASE = 2

    // Android actions (1..9 aligned 1:1 with MdAndroidAction in md_input.h)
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

    // Screen-off action argument values for ACTION_SCREEN_OFF
    const val SCREEN_OFF_ARG_ON = 0
    const val SCREEN_OFF_ARG_OFF = 1
    const val SCREEN_OFF_ARG_TOGGLE = 2

    // Clipboard flags and sources
    const val CLIP_FLAG_PASTE = 1 shl 0
    const val CLIP_SOURCE_GET_REPLY = 0
    const val CLIP_SOURCE_ASYNC_CHANGE = 1

    // Daemon capability flags
    const val CAP_VIDEO_DISPLAY_MANAGER = 1 shl 0
    const val CAP_VIDEO_SURFACE_CONTROL = 1 shl 1
    const val CAP_VIDEO_HEVC = 1 shl 2
    const val CAP_VIDEO_H264 = 1 shl 3
    const val CAP_INPUT_INJECT = 1 shl 4
    const val CAP_SCREEN_POWER_OFF = 1 shl 5
    const val CAP_CLIPBOARD = 1 shl 6
    const val CAP_AUDIO_PLAYBACK = 1 shl 7
    const val CAP_AUDIO_REMOTE_SUBMIX = 1 shl 8
    const val CAP_INPROCESS_UDP = 1 shl 9

    // Error codes
    const val ERR_AUTH = 1
    const val ERR_PROTOCOL = 2
    const val ERR_VIDEO_FAILED = 3
    const val ERR_AUDIO_FAILED = 4
    const val ERR_INPUT_PERM = 5
    const val ERR_SCREEN_POWER = 6
    const val ERR_CLIPBOARD = 7

    const val VIDEO_FRAME_SUBHDR_LEN = 20
    const val AUDIO_FRAME_SUBHDR_LEN = 20
    const val HELLO_PAYLOAD_LEN = 40
    const val HELLO_ACK_FIXED_LEN = 24
    const val DISPLAY_INFO_LEN = 12
    const val VIDEO_START_LEN = 14
    const val AUDIO_START_LEN = 8
    const val TOUCH_LEN = 8
    const val SCROLL_LEN = 16
    const val KEY_LEN = 8
    const val ACTION_LEN = 2
    const val UDP_SEED_LEN = 64
    const val UDP_PUBKEY_LEN = 32
    const val UDP_LINK_BUDGET_LEN = 12
    const val UDP_ACK_FIXED_LEN = 12
    const val UDP_STATE_FIXED_LEN = 22
    const val MAX_UDP_CLIENTS = 1024

    class ProtocolException(message: String) : IOException(message)

    data class Frame(
        val msgType: Int,
        val payload: ByteArray,
    ) {
        override fun equals(other: Any?): Boolean {
            if (this === other) return true
            if (other !is Frame) return false
            return msgType == other.msgType && payload.contentEquals(other.payload)
        }

        override fun hashCode(): Int = 31 * msgType + payload.contentHashCode()
    }

    data class HelloMsg(
        val clientVersion: Int,
        val flags: Int,
        val secret: ByteArray,
    ) {
        override fun equals(other: Any?): Boolean {
            if (this === other) return true
            if (other !is HelloMsg) return false
            return clientVersion == other.clientVersion &&
                flags == other.flags &&
                secret.contentEquals(other.secret)
        }

        override fun hashCode(): Int {
            var r = clientVersion
            r = 31 * r + flags
            r = 31 * r + secret.contentHashCode()
            return r
        }
    }

    data class HelloAckMsg(
        val daemonVersion: Int,
        val apiLevel: Int,
        val capabilities: Int,
        val displayWidth: Int,
        val displayHeight: Int,
        val rotation: Int,
        val screenIsOn: Boolean,
        val physicalScreenOff: Boolean,
        val locked: Boolean,
        val maxRefreshHz: Int,
        val deviceName: String,
    )

    data class DisplayInfoMsg(
        val displayWidth: Int,
        val displayHeight: Int,
        val rotation: Int,
        val screenIsOn: Boolean,
        val physicalScreenOff: Boolean,
        val locked: Boolean,
        val maxRefreshHz: Int,
        val densityDpi: Int,
    )

    data class VideoStartMsg(
        val maxWidth: Int,
        val maxHeight: Int,
        val targetFps: Int,
        val bitrateBps: Int,
        val codec: Int,
        val flags: Int,
    )

    data class VideoFrameHeader(
        val frameId: Int,
        val ptsUs: Long,
        val width: Int,
        val height: Int,
        val codec: Int,
        val flags: Int,
        val rotation: Int,
    )

    data class AudioStartMsg(
        val sampleRate: Int,
        val channels: Int,
        val mode: Int,
        val frameSamples: Int,
    )

    data class AudioFrameHeader(
        val seq: Int,
        val ptsUs: Long,
        val sampleRate: Int,
        val channels: Int,
        val format: Int,
        val frameSamples: Int,
    )

    data class TouchMsg(
        val action: Int,
        val pointerId: Int,
        val normX: Int,
        val normY: Int,
        val pressure: Int,
    )

    data class ScrollMsg(
        val normX: Int,
        val normY: Int,
        val dxPx: Int,
        val dyPx: Int,
        val phase: Int,
    )

    data class KeyMsg(
        val action: Int,
        val repeat: Int,
        val androidKeycode: Int,
        val androidMetastate: Int,
    )

    data class ActionMsg(
        val actionId: Int,
        val arg: Int,
    )

    data class ClipboardSetMsg(
        val paste: Boolean,
        val text: String,
    )

    data class ClipboardDataMsg(
        val source: Int,
        val text: String,
    )

    data class ErrorMsg(
        val code: Int,
        val message: String,
    )

    data class UdpClientEntry(
        val x25519Pk: ByteArray,
        val ed25519Pk: ByteArray,
        val deviceName: String,
    ) {
        override fun equals(other: Any?): Boolean {
            if (this === other) return true
            if (other !is UdpClientEntry) return false
            return x25519Pk.contentEquals(other.x25519Pk) &&
                ed25519Pk.contentEquals(other.ed25519Pk) &&
                deviceName == other.deviceName
        }

        override fun hashCode(): Int {
            var r = x25519Pk.contentHashCode()
            r = 31 * r + ed25519Pk.contentHashCode()
            r = 31 * r + deviceName.hashCode()
            return r
        }
    }

    data class UdpStartMsg(
        val port: Int,
        val defaultBitrateKbps: Int,
        val maxBitrateKbps: Int,
        val lanFloorKbps: Int,
        val seed64: ByteArray,
        val hostName: String,
        val clients: List<UdpClientEntry>,
    ) {
        override fun equals(other: Any?): Boolean {
            if (this === other) return true
            if (other !is UdpStartMsg) return false
            return port == other.port &&
                defaultBitrateKbps == other.defaultBitrateKbps &&
                maxBitrateKbps == other.maxBitrateKbps &&
                lanFloorKbps == other.lanFloorKbps &&
                seed64.contentEquals(other.seed64) &&
                hostName == other.hostName &&
                clients == other.clients
        }

        override fun hashCode(): Int {
            var r = port
            r = 31 * r + defaultBitrateKbps
            r = 31 * r + maxBitrateKbps
            r = 31 * r + lanFloorKbps
            r = 31 * r + seed64.contentHashCode()
            r = 31 * r + hostName.hashCode()
            r = 31 * r + clients.hashCode()
            return r
        }
    }

    data class UdpLinkBudgetMsg(
        val defaultBitrateKbps: Int,
        val maxBitrateKbps: Int,
        val lanFloorKbps: Int,
    )

    data class UdpAckMsg(
        val reqOp: Int,
        val ok: Boolean,
        val value: Long,
        val error: String = "",
    )

    data class UdpStateMsg(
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

    data class UdpClipboardImageMsg(
        val paste: Boolean,
        val imageBytes: ByteArray,
    ) {
        override fun equals(other: Any?): Boolean {
            if (this === other) return true
            if (other !is UdpClipboardImageMsg) return false
            return paste == other.paste && imageBytes.contentEquals(other.imageBytes)
        }

        override fun hashCode(): Int = 31 * paste.hashCode() + imageBytes.contentHashCode()
    }

    /**
     * Thread-safe frame writer preventing interleaved writes across video, audio,
     * display listener, clipboard listener, and control response threads.
     * Uses `ReentrantLock` so non-blocking `tryWriteAudioFrame` never contends with video TX.
     */
    class FrameWriter(private val out: OutputStream) {
        private val lock = ReentrantLock()
        private val hdrBuf = ByteArray(HEADER_LEN)
        private val subHdrBuf = ByteArray(VIDEO_FRAME_SUBHDR_LEN)
        private val smallFrameBuf = ByteArray(HEADER_LEN + AUDIO_FRAME_SUBHDR_LEN + 4096)

        @Volatile
        var videoBackpressureActive: Boolean = false

        @Throws(IOException::class)
        fun writeFrame(msgType: Int, payload: ByteArray = EMPTY_BYTES, offset: Int = 0, length: Int = payload.size) {
            if (length < 0 || length > MAX_PAYLOAD_LEN || offset < 0 || offset + length > payload.size) {
                throw ProtocolException("Invalid outgoing frame length: $length")
            }
            lock.withLock {
                if (HEADER_LEN + length <= smallFrameBuf.size) {
                    encodeHeaderInto(smallFrameBuf, msgType, length)
                    if (length > 0) {
                        System.arraycopy(payload, offset, smallFrameBuf, HEADER_LEN, length)
                    }
                    out.write(smallFrameBuf, 0, HEADER_LEN + length)
                } else {
                    encodeHeaderInto(hdrBuf, msgType, length)
                    out.write(hdrBuf, 0, HEADER_LEN)
                    if (length > 0) {
                        out.write(payload, offset, length)
                    }
                }
                out.flush()
            }
        }

        @Throws(IOException::class)
        fun writeVideoFrame(
            frameId: Int,
            ptsUs: Long,
            width: Int,
            height: Int,
            codec: Int,
            flags: Int,
            rotation: Int,
            prefix: ByteArray?,
            data: ByteArray,
            dataOffset: Int,
            dataLength: Int,
        ) {
            val prefixLen = prefix?.size ?: 0
            val totalPayload = VIDEO_FRAME_SUBHDR_LEN + prefixLen + dataLength
            if (dataLength < 0 || totalPayload > MAX_PAYLOAD_LEN) {
                throw ProtocolException("Video frame too large: $totalPayload")
            }
            lock.withLock {
                encodeHeaderInto(hdrBuf, S2C_VIDEO_FRAME, totalPayload)
                encodeVideoSubHeaderInto(subHdrBuf, frameId, ptsUs, width, height, codec, flags, rotation)
                out.write(hdrBuf, 0, HEADER_LEN)
                out.write(subHdrBuf, 0, VIDEO_FRAME_SUBHDR_LEN)
                if (prefix != null && prefixLen > 0) {
                    out.write(prefix, 0, prefixLen)
                }
                if (dataLength > 0) {
                    out.write(data, dataOffset, dataLength)
                }
                out.flush()
            }
        }

        @Throws(IOException::class)
        fun writeAudioFrame(
            seq: Int,
            ptsUs: Long,
            sampleRate: Int,
            channels: Int,
            format: Int,
            frameSamples: Int,
            pcmData: ByteArray,
            offset: Int,
            length: Int,
        ) {
            val totalPayload = AUDIO_FRAME_SUBHDR_LEN + length
            if (length < 0 || totalPayload > MAX_PAYLOAD_LEN) {
                throw ProtocolException("Audio frame too large: $totalPayload")
            }
            lock.withLock {
                writeAudioFrameLocked(seq, ptsUs, sampleRate, channels, format, frameSamples, pcmData, offset, length)
            }
        }

        /**
         * Non-blocking audio frame writer: drops the 5 ms PCM chunk immediately if video
         * backpressure is active or another thread holds the socket lock, ensuring audio
         * never stalls `URGENT_DISPLAY` video or control replies.
         */
        @Throws(IOException::class)
        fun tryWriteAudioFrame(
            seq: Int,
            ptsUs: Long,
            sampleRate: Int,
            channels: Int,
            format: Int,
            frameSamples: Int,
            pcmData: ByteArray,
            offset: Int,
            length: Int,
        ): Boolean {
            if (videoBackpressureActive) return false
            val totalPayload = AUDIO_FRAME_SUBHDR_LEN + length
            if (length < 0 || totalPayload > MAX_PAYLOAD_LEN) {
                throw ProtocolException("Audio frame too large: $totalPayload")
            }
            if (!lock.tryLock()) return false
            return try {
                if (videoBackpressureActive) {
                    false
                } else {
                    writeAudioFrameLocked(seq, ptsUs, sampleRate, channels, format, frameSamples, pcmData, offset, length)
                    true
                }
            } finally {
                lock.unlock()
            }
        }

        @Throws(IOException::class)
        private fun writeAudioFrameLocked(
            seq: Int,
            ptsUs: Long,
            sampleRate: Int,
            channels: Int,
            format: Int,
            frameSamples: Int,
            pcmData: ByteArray,
            offset: Int,
            length: Int,
        ) {
            val totalPayload = AUDIO_FRAME_SUBHDR_LEN + length
            val totalBytes = HEADER_LEN + totalPayload
            if (totalBytes <= smallFrameBuf.size) {
                encodeHeaderInto(smallFrameBuf, S2C_AUDIO_FRAME, totalPayload)
                encodeAudioSubHeaderInto(subHdrBuf, seq, ptsUs, sampleRate, channels, format, frameSamples)
                System.arraycopy(subHdrBuf, 0, smallFrameBuf, HEADER_LEN, AUDIO_FRAME_SUBHDR_LEN)
                if (length > 0) {
                    System.arraycopy(pcmData, offset, smallFrameBuf, HEADER_LEN + AUDIO_FRAME_SUBHDR_LEN, length)
                }
                out.write(smallFrameBuf, 0, totalBytes)
            } else {
                encodeHeaderInto(hdrBuf, S2C_AUDIO_FRAME, totalPayload)
                encodeAudioSubHeaderInto(subHdrBuf, seq, ptsUs, sampleRate, channels, format, frameSamples)
                out.write(hdrBuf, 0, HEADER_LEN)
                out.write(subHdrBuf, 0, AUDIO_FRAME_SUBHDR_LEN)
                if (length > 0) {
                    out.write(pcmData, offset, length)
                }
            }
            out.flush()
        }
    }

    val EMPTY_BYTES = ByteArray(0)

    fun hexToSecret(hex: String): ByteArray? {
        val trimmed = hex.trim()
        if (trimmed.length != SECRET_LEN * 2) return null
        val out = ByteArray(SECRET_LEN)
        for (i in 0 until SECRET_LEN) {
            val hi = hexDigit(trimmed[i * 2])
            val lo = hexDigit(trimmed[i * 2 + 1])
            if (hi < 0 || lo < 0) return null
            out[i] = ((hi shl 4) or lo).toByte()
        }
        return out
    }

    fun constantTimeEquals(a: ByteArray, b: ByteArray): Boolean {
        if (a.size != b.size) return false
        return MessageDigest.isEqual(a, b)
    }

    private fun hexDigit(c: Char): Int = when (c) {
        in '0'..'9' -> c - '0'
        in 'a'..'f' -> c - 'a' + 10
        in 'A'..'F' -> c - 'A' + 10
        else -> -1
    }

    fun encodeHeaderInto(dst: ByteArray, msgType: Int, payloadLen: Int) {
        val bb = ByteBuffer.wrap(dst, 0, HEADER_LEN).order(ByteOrder.LITTLE_ENDIAN)
        bb.putShort(FRAME_MAGIC.toShort())
        bb.put(PROTOCOL_VERSION.toByte())
        bb.put(msgType.toByte())
        bb.putInt(payloadLen)
    }

    fun encodeVideoSubHeaderInto(
        dst: ByteArray,
        frameId: Int,
        ptsUs: Long,
        width: Int,
        height: Int,
        codec: Int,
        flags: Int,
        rotation: Int,
    ) {
        val bb = ByteBuffer.wrap(dst, 0, VIDEO_FRAME_SUBHDR_LEN).order(ByteOrder.LITTLE_ENDIAN)
        bb.putInt(frameId)
        bb.putLong(ptsUs)
        bb.putShort(width.toShort())
        bb.putShort(height.toShort())
        bb.put(codec.toByte())
        bb.put(flags.toByte())
        bb.put(rotation.toByte())
        bb.put(0.toByte())
    }

    fun encodeAudioSubHeaderInto(
        dst: ByteArray,
        seq: Int,
        ptsUs: Long,
        sampleRate: Int,
        channels: Int,
        format: Int,
        frameSamples: Int,
    ) {
        val bb = ByteBuffer.wrap(dst, 0, AUDIO_FRAME_SUBHDR_LEN).order(ByteOrder.LITTLE_ENDIAN)
        bb.putInt(seq)
        bb.putLong(ptsUs)
        bb.putInt(sampleRate)
        bb.put(channels.toByte())
        bb.put(format.toByte())
        bb.putShort(frameSamples.toShort())
    }

    @Throws(IOException::class)
    fun writeFrame(out: OutputStream, msgType: Int, payload: ByteArray = EMPTY_BYTES) {
        if (payload.size > MAX_PAYLOAD_LEN) {
            throw ProtocolException("Outgoing frame exceeds max payload: ${payload.size}")
        }
        val hdr = ByteArray(HEADER_LEN)
        encodeHeaderInto(hdr, msgType, payload.size)
        out.write(hdr)
        if (payload.isNotEmpty()) {
            out.write(payload)
        }
        out.flush()
    }

    /**
     * Reads one framed message from [input]. Returns `null` on clean EOF before the header.
     * Throws [ProtocolException] on bad magic, unsupported version, oversized length, or truncated frame.
     */
    @Throws(IOException::class)
    fun readFrame(input: InputStream, maxPayloadLen: Int = MAX_PAYLOAD_LEN): Frame? {
        val hdr = ByteArray(HEADER_LEN)
        val first = input.read()
        if (first < 0) return null
        hdr[0] = first.toByte()
        readFully(input, hdr, 1, HEADER_LEN - 1)

        val bb = ByteBuffer.wrap(hdr).order(ByteOrder.LITTLE_ENDIAN)
        val magic = bb.short.toInt() and 0xFFFF
        if (magic != FRAME_MAGIC) {
            throw ProtocolException("Bad frame magic: 0x${magic.toString(16)}")
        }
        val version = bb.get().toInt() and 0xFF
        if (version != PROTOCOL_VERSION) {
            throw ProtocolException("Unsupported protocol version: $version")
        }
        val msgType = bb.get().toInt() and 0xFF
        val payloadLen = bb.int
        if (payloadLen < 0 || payloadLen > maxPayloadLen || payloadLen > MAX_PAYLOAD_LEN) {
            throw ProtocolException("Invalid payload length: $payloadLen")
        }
        val payload = if (payloadLen == 0) {
            EMPTY_BYTES
        } else {
            ByteArray(payloadLen).also { readFully(input, it, 0, payloadLen) }
        }
        return Frame(msgType, payload)
    }

    @Throws(IOException::class)
    private fun readFully(input: InputStream, dst: ByteArray, offset: Int, len: Int) {
        var pos = offset
        var remaining = len
        while (remaining > 0) {
            val n = input.read(dst, pos, remaining)
            if (n < 0) throw EOFException("Truncated IPC frame (remaining=$remaining)")
            pos += n
            remaining -= n
        }
    }

    // --- Payload Codecs ---

    fun encodeHello(clientVersion: Int = PROTOCOL_VERSION, flags: Int = 0, secret: ByteArray): ByteArray {
        require(secret.size == SECRET_LEN) { "Secret must be $SECRET_LEN bytes" }
        val bb = leBuffer(HELLO_PAYLOAD_LEN)
        bb.putInt(clientVersion)
        bb.putInt(flags)
        bb.put(secret)
        return bb.array()
    }

    @Throws(ProtocolException::class)
    fun decodeHello(payload: ByteArray): HelloMsg {
        if (payload.size != HELLO_PAYLOAD_LEN) {
            throw ProtocolException("Invalid HELLO payload length: ${payload.size}")
        }
        val bb = wrapLe(payload)
        val ver = bb.int
        val flags = bb.int
        val secret = ByteArray(SECRET_LEN)
        bb.get(secret)
        return HelloMsg(ver, flags, secret)
    }

    fun encodeHelloAck(msg: HelloAckMsg): ByteArray {
        val nameBytes = msg.deviceName.toByteArray(StandardCharsets.UTF_8)
        val cappedNameLen = nameBytes.size.coerceAtMost(256)
        val bb = leBuffer(HELLO_ACK_FIXED_LEN + cappedNameLen)
        bb.putInt(msg.daemonVersion)
        bb.putInt(msg.apiLevel)
        bb.putInt(msg.capabilities)
        bb.putShort(msg.displayWidth.toShort())
        bb.putShort(msg.displayHeight.toShort())
        bb.put(msg.rotation.toByte())
        bb.put(if (msg.screenIsOn) 1.toByte() else 0.toByte())
        bb.put(if (msg.physicalScreenOff) 1.toByte() else 0.toByte())
        bb.put(if (msg.locked) 1.toByte() else 0.toByte())
        bb.putShort(msg.maxRefreshHz.toShort())
        bb.putShort(cappedNameLen.toShort())
        bb.put(nameBytes, 0, cappedNameLen)
        return bb.array()
    }

    @Throws(ProtocolException::class)
    fun decodeHelloAck(payload: ByteArray): HelloAckMsg {
        if (payload.size < HELLO_ACK_FIXED_LEN) {
            throw ProtocolException("Truncated HELLO_ACK: ${payload.size}")
        }
        val bb = wrapLe(payload)
        val daemonVersion = bb.int
        val apiLevel = bb.int
        val caps = bb.int
        val dispW = bb.short.toInt() and 0xFFFF
        val dispH = bb.short.toInt() and 0xFFFF
        val rot = bb.get().toInt() and 0xFF
        val screenOn = (bb.get().toInt() and 0xFF) != 0
        val screenOff = (bb.get().toInt() and 0xFF) != 0
        val locked = (bb.get().toInt() and 0xFF) != 0
        val refreshHz = bb.short.toInt() and 0xFFFF
        val nameLen = bb.short.toInt() and 0xFFFF
        if (HELLO_ACK_FIXED_LEN + nameLen > payload.size) {
            throw ProtocolException("HELLO_ACK nameLen out of bounds: $nameLen")
        }
        val name = String(payload, HELLO_ACK_FIXED_LEN, nameLen, StandardCharsets.UTF_8)
        return HelloAckMsg(daemonVersion, apiLevel, caps, dispW, dispH, rot, screenOn, screenOff, locked, refreshHz, name)
    }

    fun encodePing(clientTsUs: Long): ByteArray = leBuffer(8).putLong(clientTsUs).array()

    @Throws(ProtocolException::class)
    fun decodePing(payload: ByteArray): Long {
        if (payload.size != 8) throw ProtocolException("Invalid PING length: ${payload.size}")
        return wrapLe(payload).long
    }

    fun encodePong(clientTsUs: Long, daemonTsUs: Long): ByteArray =
        leBuffer(16).putLong(clientTsUs).putLong(daemonTsUs).array()

    @Throws(ProtocolException::class)
    fun decodePong(payload: ByteArray): Pair<Long, Long> {
        if (payload.size != 16) throw ProtocolException("Invalid PONG length: ${payload.size}")
        val bb = wrapLe(payload)
        return bb.long to bb.long
    }

    fun encodeDisplayInfo(msg: DisplayInfoMsg): ByteArray {
        val bb = leBuffer(DISPLAY_INFO_LEN)
        bb.putShort(msg.displayWidth.toShort())
        bb.putShort(msg.displayHeight.toShort())
        bb.put(msg.rotation.toByte())
        bb.put(if (msg.screenIsOn) 1.toByte() else 0.toByte())
        bb.put(if (msg.physicalScreenOff) 1.toByte() else 0.toByte())
        bb.put(if (msg.locked) 1.toByte() else 0.toByte())
        bb.putShort(msg.maxRefreshHz.toShort())
        bb.putShort(msg.densityDpi.toShort())
        return bb.array()
    }

    @Throws(ProtocolException::class)
    fun decodeDisplayInfo(payload: ByteArray): DisplayInfoMsg {
        if (payload.size != DISPLAY_INFO_LEN) {
            throw ProtocolException("Invalid DISPLAY_INFO length: ${payload.size}")
        }
        val bb = wrapLe(payload)
        val w = bb.short.toInt() and 0xFFFF
        val h = bb.short.toInt() and 0xFFFF
        val rot = bb.get().toInt() and 0xFF
        val screenOn = (bb.get().toInt() and 0xFF) != 0
        val screenOff = (bb.get().toInt() and 0xFF) != 0
        val locked = (bb.get().toInt() and 0xFF) != 0
        val refreshHz = bb.short.toInt() and 0xFFFF
        val dpi = bb.short.toInt() and 0xFFFF
        return DisplayInfoMsg(w, h, rot, screenOn, screenOff, locked, refreshHz, dpi)
    }

    fun encodeVideoStart(msg: VideoStartMsg): ByteArray {
        val bb = leBuffer(VIDEO_START_LEN)
        bb.putShort(msg.maxWidth.toShort())
        bb.putShort(msg.maxHeight.toShort())
        bb.putShort(msg.targetFps.toShort())
        bb.putInt(msg.bitrateBps)
        bb.put(msg.codec.toByte())
        bb.put(msg.flags.toByte())
        bb.putShort(0.toShort())
        return bb.array()
    }

    @Throws(ProtocolException::class)
    fun decodeVideoStart(payload: ByteArray): VideoStartMsg {
        if (payload.size != VIDEO_START_LEN) {
            throw ProtocolException("Invalid VIDEO_START length: ${payload.size}")
        }
        val bb = wrapLe(payload)
        val maxW = bb.short.toInt() and 0xFFFF
        val maxH = bb.short.toInt() and 0xFFFF
        val fps = bb.short.toInt() and 0xFFFF
        val bitrate = bb.int
        val codec = bb.get().toInt() and 0xFF
        val flags = bb.get().toInt() and 0xFF
        return VideoStartMsg(maxW, maxH, fps, bitrate, codec, flags)
    }

    fun encodeSetBitrate(bitrateBps: Int): ByteArray = leBuffer(4).putInt(bitrateBps).array()

    @Throws(ProtocolException::class)
    fun decodeSetBitrate(payload: ByteArray): Int {
        if (payload.size != 4) throw ProtocolException("Invalid SET_BITRATE length: ${payload.size}")
        return wrapLe(payload).int
    }

    @Throws(ProtocolException::class)
    fun decodeVideoFrameHeader(payload: ByteArray): VideoFrameHeader {
        if (payload.size < VIDEO_FRAME_SUBHDR_LEN) {
            throw ProtocolException("Truncated VIDEO_FRAME: ${payload.size}")
        }
        val bb = wrapLe(payload)
        val frameId = bb.int
        val ptsUs = bb.long
        val w = bb.short.toInt() and 0xFFFF
        val h = bb.short.toInt() and 0xFFFF
        val codec = bb.get().toInt() and 0xFF
        val flags = bb.get().toInt() and 0xFF
        val rot = bb.get().toInt() and 0xFF
        return VideoFrameHeader(frameId, ptsUs, w, h, codec, flags, rot)
    }

    fun encodeAudioStart(msg: AudioStartMsg): ByteArray {
        val bb = leBuffer(AUDIO_START_LEN)
        bb.putInt(msg.sampleRate)
        bb.put(msg.channels.toByte())
        bb.put(msg.mode.toByte())
        bb.putShort(msg.frameSamples.toShort())
        return bb.array()
    }

    @Throws(ProtocolException::class)
    fun decodeAudioStart(payload: ByteArray): AudioStartMsg {
        if (payload.size != AUDIO_START_LEN) {
            throw ProtocolException("Invalid AUDIO_START length: ${payload.size}")
        }
        val bb = wrapLe(payload)
        val sampleRate = bb.int
        val channels = bb.get().toInt() and 0xFF
        val mode = bb.get().toInt() and 0xFF
        val frameSamples = bb.short.toInt() and 0xFFFF
        return AudioStartMsg(sampleRate, channels, mode, frameSamples)
    }

    @Throws(ProtocolException::class)
    fun decodeAudioFrameHeader(payload: ByteArray): AudioFrameHeader {
        if (payload.size < AUDIO_FRAME_SUBHDR_LEN) {
            throw ProtocolException("Truncated AUDIO_FRAME: ${payload.size}")
        }
        val bb = wrapLe(payload)
        val seq = bb.int
        val ptsUs = bb.long
        val sr = bb.int
        val ch = bb.get().toInt() and 0xFF
        val fmt = bb.get().toInt() and 0xFF
        val samples = bb.short.toInt() and 0xFFFF
        return AudioFrameHeader(seq, ptsUs, sr, ch, fmt, samples)
    }

    fun encodeTouch(msg: TouchMsg): ByteArray {
        val bb = leBuffer(TOUCH_LEN)
        bb.put(msg.action.toByte())
        bb.put(msg.pointerId.toByte())
        bb.putShort(msg.normX.toShort())
        bb.putShort(msg.normY.toShort())
        bb.putShort(msg.pressure.toShort())
        return bb.array()
    }

    @Throws(ProtocolException::class)
    fun decodeTouch(payload: ByteArray): TouchMsg {
        if (payload.size != TOUCH_LEN) throw ProtocolException("Invalid TOUCH length: ${payload.size}")
        val bb = wrapLe(payload)
        val action = bb.get().toInt() and 0xFF
        val pointerId = bb.get().toInt() and 0xFF
        val normX = bb.short.toInt() and 0xFFFF
        val normY = bb.short.toInt() and 0xFFFF
        val pressure = bb.short.toInt() and 0xFFFF
        return TouchMsg(action, pointerId, normX, normY, pressure)
    }

    fun encodeScroll(msg: ScrollMsg): ByteArray {
        val bb = leBuffer(SCROLL_LEN)
        bb.putShort(msg.normX.toShort())
        bb.putShort(msg.normY.toShort())
        bb.putInt(msg.dxPx)
        bb.putInt(msg.dyPx)
        bb.put(msg.phase.toByte())
        bb.put(0.toByte())
        bb.put(0.toByte())
        bb.put(0.toByte())
        return bb.array()
    }

    @Throws(ProtocolException::class)
    fun decodeScroll(payload: ByteArray): ScrollMsg {
        if (payload.size != SCROLL_LEN) throw ProtocolException("Invalid SCROLL length: ${payload.size}")
        val bb = wrapLe(payload)
        val normX = bb.short.toInt() and 0xFFFF
        val normY = bb.short.toInt() and 0xFFFF
        val dxPx = bb.int
        val dyPx = bb.int
        val phase = bb.get().toInt() and 0xFF
        return ScrollMsg(normX, normY, dxPx, dyPx, phase)
    }

    fun encodeKey(msg: KeyMsg): ByteArray {
        val bb = leBuffer(KEY_LEN)
        bb.put(msg.action.toByte())
        bb.put(msg.repeat.toByte())
        bb.putShort(msg.androidKeycode.toShort())
        bb.putInt(msg.androidMetastate)
        return bb.array()
    }

    @Throws(ProtocolException::class)
    fun decodeKey(payload: ByteArray): KeyMsg {
        if (payload.size != KEY_LEN) throw ProtocolException("Invalid KEY length: ${payload.size}")
        val bb = wrapLe(payload)
        val action = bb.get().toInt() and 0xFF
        val repeat = bb.get().toInt() and 0xFF
        val keycode = bb.short.toInt() and 0xFFFF
        val metastate = bb.int
        return KeyMsg(action, repeat, keycode, metastate)
    }

    fun encodeText(text: String): ByteArray {
        val bytes = text.toByteArray(StandardCharsets.UTF_8)
        if (bytes.size > MAX_TEXT_LEN) {
            throw IllegalArgumentException("Text exceeds $MAX_TEXT_LEN bytes")
        }
        return bytes
    }

    @Throws(ProtocolException::class)
    fun decodeText(payload: ByteArray): String {
        if (payload.size > MAX_TEXT_LEN) {
            throw ProtocolException("Text payload too large: ${payload.size}")
        }
        return String(payload, StandardCharsets.UTF_8)
    }

    fun encodeAction(actionId: Int, arg: Int = 0): ByteArray =
        byteArrayOf(actionId.toByte(), arg.toByte())

    @Throws(ProtocolException::class)
    fun decodeAction(payload: ByteArray): ActionMsg {
        if (payload.size != ACTION_LEN) throw ProtocolException("Invalid ACTION length: ${payload.size}")
        return ActionMsg(payload[0].toInt() and 0xFF, payload[1].toInt() and 0xFF)
    }

    fun encodeSetScreenOff(screenOff: Boolean): ByteArray =
        byteArrayOf(if (screenOff) 1.toByte() else 0.toByte())

    @Throws(ProtocolException::class)
    fun decodeSetScreenOff(payload: ByteArray): Boolean {
        if (payload.size != 1) throw ProtocolException("Invalid SET_SCREEN_OFF length: ${payload.size}")
        return (payload[0].toInt() and 0xFF) != 0
    }

    fun encodeClipboardSet(text: String, paste: Boolean): ByteArray {
        val textBytes = text.toByteArray(StandardCharsets.UTF_8)
        if (textBytes.size > MAX_CLIPBOARD_LEN) {
            throw IllegalArgumentException("Clipboard text exceeds $MAX_CLIPBOARD_LEN bytes")
        }
        val out = ByteArray(1 + textBytes.size)
        out[0] = if (paste) CLIP_FLAG_PASTE.toByte() else 0.toByte()
        System.arraycopy(textBytes, 0, out, 1, textBytes.size)
        return out
    }

    @Throws(ProtocolException::class)
    fun decodeClipboardSet(payload: ByteArray): ClipboardSetMsg {
        if (payload.isEmpty() || payload.size - 1 > MAX_CLIPBOARD_LEN) {
            throw ProtocolException("Invalid CLIPBOARD_SET length: ${payload.size}")
        }
        val flags = payload[0].toInt() and 0xFF
        val text = String(payload, 1, payload.size - 1, StandardCharsets.UTF_8)
        return ClipboardSetMsg((flags and CLIP_FLAG_PASTE) != 0, text)
    }

    fun encodeClipboardData(source: Int, text: String): ByteArray {
        val textBytes = text.toByteArray(StandardCharsets.UTF_8)
        val capped = textBytes.size.coerceAtMost(MAX_CLIPBOARD_LEN)
        val out = ByteArray(1 + capped)
        out[0] = source.toByte()
        System.arraycopy(textBytes, 0, out, 1, capped)
        return out
    }

    @Throws(ProtocolException::class)
    fun decodeClipboardData(payload: ByteArray): ClipboardDataMsg {
        if (payload.isEmpty() || payload.size - 1 > MAX_CLIPBOARD_LEN) {
            throw ProtocolException("Invalid CLIPBOARD_DATA length: ${payload.size}")
        }
        val source = payload[0].toInt() and 0xFF
        val text = String(payload, 1, payload.size - 1, StandardCharsets.UTF_8)
        return ClipboardDataMsg(source, text)
    }

    fun encodeError(code: Int, message: String): ByteArray {
        val msgBytes = message.toByteArray(StandardCharsets.UTF_8)
        val capped = msgBytes.size.coerceAtMost(1024)
        val bb = leBuffer(4 + capped)
        bb.putShort(code.toShort())
        bb.putShort(capped.toShort())
        bb.put(msgBytes, 0, capped)
        return bb.array()
    }

    @Throws(ProtocolException::class)
    fun decodeError(payload: ByteArray): ErrorMsg {
        if (payload.size < 4) throw ProtocolException("Truncated ERROR frame: ${payload.size}")
        val bb = wrapLe(payload)
        val code = bb.short.toInt() and 0xFFFF
        val msgLen = bb.short.toInt() and 0xFFFF
        if (4 + msgLen > payload.size) {
            throw ProtocolException("ERROR msgLen out of bounds: $msgLen")
        }
        val msg = String(payload, 4, msgLen, StandardCharsets.UTF_8)
        return ErrorMsg(code, msg)
    }

    fun encodeUdpStart(msg: UdpStartMsg): ByteArray {
        require(msg.seed64.size == UDP_SEED_LEN) { "seed64 must be $UDP_SEED_LEN bytes" }
        require(msg.clients.size <= MAX_UDP_CLIENTS) { "Too many UDP clients: ${msg.clients.size}" }
        val hostBytes = msg.hostName.toByteArray(StandardCharsets.UTF_8)
        val hostLen = hostBytes.size.coerceAtMost(255)
        val encodedClients = ArrayList<Triple<ByteArray, ByteArray, ByteArray>>(msg.clients.size)
        var totalSize = 2 + 4 + 4 + 4 + UDP_SEED_LEN + 2 + hostLen + 2
        for (c in msg.clients) {
            require(c.x25519Pk.size == UDP_PUBKEY_LEN) { "x25519Pk must be $UDP_PUBKEY_LEN bytes" }
            require(c.ed25519Pk.size == UDP_PUBKEY_LEN) { "ed25519Pk must be $UDP_PUBKEY_LEN bytes" }
            val nameBytes = c.deviceName.toByteArray(StandardCharsets.UTF_8)
            val trimmedName = if (nameBytes.size > 255) nameBytes.copyOf(255) else nameBytes
            encodedClients.add(Triple(c.x25519Pk, c.ed25519Pk, trimmedName))
            totalSize += UDP_PUBKEY_LEN + UDP_PUBKEY_LEN + 2 + trimmedName.size
        }
        val bb = leBuffer(totalSize)
        bb.putShort(msg.port.toShort())
        bb.putInt(msg.maxBitrateKbps)
        bb.putInt(msg.defaultBitrateKbps)
        bb.putInt(msg.lanFloorKbps)
        bb.put(msg.seed64)
        bb.putShort(hostLen.toShort())
        bb.put(hostBytes, 0, hostLen)
        bb.putShort(encodedClients.size.toShort())
        for ((xPk, edPk, nameBytes) in encodedClients) {
            bb.put(xPk)
            bb.put(edPk)
            bb.putShort(nameBytes.size.toShort())
            bb.put(nameBytes)
        }
        return bb.array()
    }

    @Throws(ProtocolException::class)
    fun decodeUdpStart(payload: ByteArray): UdpStartMsg {
        val minFixed = 2 + 4 + 4 + 4 + UDP_SEED_LEN + 2 + 2
        if (payload.size < minFixed) {
            throw ProtocolException("Truncated UDP_START frame: ${payload.size}")
        }
        val bb = wrapLe(payload)
        val port = bb.short.toInt() and 0xFFFF
        val maxBitrateKbps = bb.int
        val defaultBitrateKbps = bb.int
        val lanFloorKbps = bb.int
        val seed64 = ByteArray(UDP_SEED_LEN)
        bb.get(seed64)
        val hostNameLen = bb.short.toInt() and 0xFFFF
        if (bb.remaining() < hostNameLen + 2) {
            throw ProtocolException("UDP_START hostNameLen out of bounds: $hostNameLen")
        }
        val hostBytes = ByteArray(hostNameLen)
        bb.get(hostBytes)
        val hostName = String(hostBytes, StandardCharsets.UTF_8)
        val clientCount = bb.short.toInt() and 0xFFFF
        if (clientCount > MAX_UDP_CLIENTS) {
            throw ProtocolException("UDP_START clientCount exceeds max: $clientCount")
        }
        val clients = ArrayList<UdpClientEntry>(clientCount)
        for (i in 0 until clientCount) {
            if (bb.remaining() < UDP_PUBKEY_LEN + UDP_PUBKEY_LEN + 2) {
                throw ProtocolException("Truncated UDP_START client entry $i")
            }
            val xPk = ByteArray(UDP_PUBKEY_LEN)
            val edPk = ByteArray(UDP_PUBKEY_LEN)
            bb.get(xPk)
            bb.get(edPk)
            val nameLen = bb.short.toInt() and 0xFFFF
            if (bb.remaining() < nameLen) {
                throw ProtocolException("UDP_START client nameLen out of bounds: $nameLen")
            }
            val nameBytes = ByteArray(nameLen)
            bb.get(nameBytes)
            clients.add(UdpClientEntry(xPk, edPk, String(nameBytes, StandardCharsets.UTF_8)))
        }
        return UdpStartMsg(
            port = port,
            defaultBitrateKbps = defaultBitrateKbps,
            maxBitrateKbps = maxBitrateKbps,
            lanFloorKbps = lanFloorKbps,
            seed64 = seed64,
            hostName = hostName,
            clients = clients,
        )
    }

    fun encodeUdpUpsertClient(entry: UdpClientEntry): ByteArray {
        require(entry.x25519Pk.size == UDP_PUBKEY_LEN) { "x25519Pk must be $UDP_PUBKEY_LEN bytes" }
        require(entry.ed25519Pk.size == UDP_PUBKEY_LEN) { "ed25519Pk must be $UDP_PUBKEY_LEN bytes" }
        val nameBytes = entry.deviceName.toByteArray(StandardCharsets.UTF_8)
        val nameLen = nameBytes.size.coerceAtMost(255)
        val bb = leBuffer(UDP_PUBKEY_LEN + UDP_PUBKEY_LEN + 2 + nameLen)
        bb.put(entry.x25519Pk)
        bb.put(entry.ed25519Pk)
        bb.putShort(nameLen.toShort())
        bb.put(nameBytes, 0, nameLen)
        return bb.array()
    }

    @Throws(ProtocolException::class)
    fun decodeUdpUpsertClient(payload: ByteArray): UdpClientEntry {
        val fixed = UDP_PUBKEY_LEN + UDP_PUBKEY_LEN + 2
        if (payload.size < fixed) {
            throw ProtocolException("Truncated UDP_UPSERT_CLIENT frame: ${payload.size}")
        }
        val bb = wrapLe(payload)
        val xPk = ByteArray(UDP_PUBKEY_LEN)
        val edPk = ByteArray(UDP_PUBKEY_LEN)
        bb.get(xPk)
        bb.get(edPk)
        val nameLen = bb.short.toInt() and 0xFFFF
        if (bb.remaining() < nameLen) {
            throw ProtocolException("UDP_UPSERT_CLIENT nameLen out of bounds: $nameLen")
        }
        val nameBytes = ByteArray(nameLen)
        bb.get(nameBytes)
        return UdpClientEntry(xPk, edPk, String(nameBytes, StandardCharsets.UTF_8))
    }

    fun encodeUdpRemoveClient(x25519Pk: ByteArray): ByteArray {
        require(x25519Pk.size == UDP_PUBKEY_LEN) { "x25519Pk must be $UDP_PUBKEY_LEN bytes" }
        return x25519Pk.copyOf()
    }

    @Throws(ProtocolException::class)
    fun decodeUdpRemoveClient(payload: ByteArray): ByteArray {
        if (payload.size != UDP_PUBKEY_LEN) {
            throw ProtocolException("Invalid UDP_REMOVE_CLIENT length: ${payload.size}")
        }
        return payload.copyOf()
    }

    fun encodeUdpLinkBudget(msg: UdpLinkBudgetMsg): ByteArray {
        val bb = leBuffer(UDP_LINK_BUDGET_LEN)
        bb.putInt(msg.defaultBitrateKbps)
        bb.putInt(msg.maxBitrateKbps)
        bb.putInt(msg.lanFloorKbps)
        return bb.array()
    }

    @Throws(ProtocolException::class)
    fun decodeUdpLinkBudget(payload: ByteArray): UdpLinkBudgetMsg {
        if (payload.size != UDP_LINK_BUDGET_LEN) {
            throw ProtocolException("Invalid UDP_SET_LINK_BUDGET length: ${payload.size}")
        }
        val bb = wrapLe(payload)
        return UdpLinkBudgetMsg(
            defaultBitrateKbps = bb.int,
            maxBitrateKbps = bb.int,
            lanFloorKbps = bb.int,
        )
    }

    fun encodeUdpAck(msg: UdpAckMsg): ByteArray {
        val errBytes = msg.error.toByteArray(StandardCharsets.UTF_8)
        val errLen = errBytes.size.coerceAtMost(1024)
        val bb = leBuffer(UDP_ACK_FIXED_LEN + errLen)
        bb.put(msg.reqOp.toByte())
        bb.put(if (msg.ok) 1.toByte() else 0.toByte())
        bb.putLong(msg.value)
        bb.putShort(errLen.toShort())
        if (errLen > 0) {
            bb.put(errBytes, 0, errLen)
        }
        return bb.array()
    }

    @Throws(ProtocolException::class)
    fun decodeUdpAck(payload: ByteArray): UdpAckMsg {
        if (payload.size < UDP_ACK_FIXED_LEN) {
            throw ProtocolException("Truncated UDP_ACK frame: ${payload.size}")
        }
        val bb = wrapLe(payload)
        val reqOp = bb.get().toInt() and 0xFF
        val ok = (bb.get().toInt() and 0xFF) != 0
        val value = bb.long
        val errLen = bb.short.toInt() and 0xFFFF
        if (bb.remaining() < errLen) {
            throw ProtocolException("UDP_ACK errLen out of bounds: $errLen")
        }
        val errBytes = ByteArray(errLen)
        if (errLen > 0) {
            bb.get(errBytes)
        }
        return UdpAckMsg(reqOp, ok, value, String(errBytes, StandardCharsets.UTF_8))
    }

    fun encodeUdpState(msg: UdpStateMsg): ByteArray {
        val ipBytes = msg.peerIp.toByteArray(StandardCharsets.UTF_8)
        val ipLen = ipBytes.size.coerceAtMost(255)
        val nameBytes = msg.peerName.toByteArray(StandardCharsets.UTF_8)
        val nameLen = nameBytes.size.coerceAtMost(255)
        val bb = leBuffer(UDP_STATE_FIXED_LEN + ipLen + nameLen)
        bb.put(msg.state.toByte())
        bb.put(if (msg.streaming) 1.toByte() else 0.toByte())
        bb.put(msg.codec.toByte())
        bb.put(0.toByte())
        bb.putShort(msg.width.toShort())
        bb.putShort(msg.height.toShort())
        bb.putShort(msg.fpsX10.toShort())
        bb.putInt(msg.bitrateKbps)
        bb.putInt(msg.rttUs)
        bb.putShort(ipLen.toShort())
        if (ipLen > 0) bb.put(ipBytes, 0, ipLen)
        bb.putShort(nameLen.toShort())
        if (nameLen > 0) bb.put(nameBytes, 0, nameLen)
        return bb.array()
    }

    @Throws(ProtocolException::class)
    fun decodeUdpState(payload: ByteArray): UdpStateMsg {
        if (payload.size < UDP_STATE_FIXED_LEN) {
            throw ProtocolException("Truncated UDP_STATE frame: ${payload.size}")
        }
        val bb = wrapLe(payload)
        val state = bb.get().toInt() and 0xFF
        val streaming = (bb.get().toInt() and 0xFF) != 0
        val codec = bb.get().toInt() and 0xFF
        bb.get() // reserved
        val width = bb.short.toInt() and 0xFFFF
        val height = bb.short.toInt() and 0xFFFF
        val fpsX10 = bb.short.toInt() and 0xFFFF
        val bitrateKbps = bb.int
        val rttUs = bb.int
        val ipLen = bb.short.toInt() and 0xFFFF
        if (bb.remaining() < ipLen + 2) {
            throw ProtocolException("UDP_STATE peerIpLen out of bounds: $ipLen")
        }
        val ipBytes = ByteArray(ipLen)
        if (ipLen > 0) bb.get(ipBytes)
        val nameLen = bb.short.toInt() and 0xFFFF
        if (bb.remaining() < nameLen) {
            throw ProtocolException("UDP_STATE peerNameLen out of bounds: $nameLen")
        }
        val nameBytes = ByteArray(nameLen)
        if (nameLen > 0) bb.get(nameBytes)
        return UdpStateMsg(
            state = state,
            streaming = streaming,
            codec = codec,
            width = width,
            height = height,
            fpsX10 = fpsX10,
            bitrateKbps = bitrateKbps,
            rttUs = rttUs,
            peerIp = String(ipBytes, StandardCharsets.UTF_8),
            peerName = String(nameBytes, StandardCharsets.UTF_8),
        )
    }

    fun encodeUdpClipboardImage(paste: Boolean, imageBytes: ByteArray): ByteArray {
        if (imageBytes.size + 1 > MAX_PAYLOAD_LEN) {
            throw IllegalArgumentException("Clipboard image exceeds max payload length")
        }
        val out = ByteArray(1 + imageBytes.size)
        out[0] = if (paste) 1.toByte() else 0.toByte()
        if (imageBytes.isNotEmpty()) {
            System.arraycopy(imageBytes, 0, out, 1, imageBytes.size)
        }
        return out
    }

    @Throws(ProtocolException::class)
    fun decodeUdpClipboardImage(payload: ByteArray): UdpClipboardImageMsg {
        if (payload.isEmpty()) {
            throw ProtocolException("Truncated UDP_CLIPBOARD_IMAGE frame")
        }
        val paste = (payload[0].toInt() and 0xFF) != 0
        val img = payload.copyOfRange(1, payload.size)
        return UdpClipboardImageMsg(paste, img)
    }

    private fun leBuffer(size: Int): ByteBuffer = ByteBuffer.allocate(size).order(ByteOrder.LITTLE_ENDIAN)

    private fun wrapLe(bytes: ByteArray): ByteBuffer = ByteBuffer.wrap(bytes).order(ByteOrder.LITTLE_ENDIAN)
}
