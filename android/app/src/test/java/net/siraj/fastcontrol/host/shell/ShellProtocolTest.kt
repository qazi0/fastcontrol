package net.siraj.fastcontrol.host.shell

import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Assert.fail
import org.junit.Test
import java.io.ByteArrayInputStream
import java.io.ByteArrayOutputStream
import java.io.EOFException

class ShellProtocolTest {
    private val sampleSecretHex = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"

    @Test
    fun secretHexParsingAndConstantTimeComparison() {
        val secret = ShellProtocol.hexToSecret(sampleSecretHex)
        assertNotNull(secret)
        assertEquals(32, secret!!.size)
        assertEquals(0x01.toByte(), secret[0])
        assertEquals(0xEF.toByte(), secret[31])

        val upper = ShellProtocol.hexToSecret("  ${sampleSecretHex.uppercase()}\n ")
        assertNotNull(upper)
        assertTrue(ShellProtocol.constantTimeEquals(secret, upper!!))

        val tampered = secret.copyOf()
        tampered[31] = (tampered[31].toInt() xor 1).toByte()
        assertFalse(ShellProtocol.constantTimeEquals(secret, tampered))

        assertNull(ShellProtocol.hexToSecret("0123"))
        assertNull(ShellProtocol.hexToSecret("z".repeat(64)))
    }

    @Test
    fun helloAndHelloAckRoundTripAndLockedOffset() {
        val secret = ShellProtocol.hexToSecret(sampleSecretHex)!!
        val helloBytes = ShellProtocol.encodeHello(
            clientVersion = 1,
            flags = ShellProtocol.HELLO_FLAG_PROBE_ONLY,
            secret = secret,
        )
        assertEquals(ShellProtocol.HELLO_PAYLOAD_LEN, helloBytes.size)
        val decodedHello = ShellProtocol.decodeHello(helloBytes)
        assertEquals(1, decodedHello.clientVersion)
        assertEquals(ShellProtocol.HELLO_FLAG_PROBE_ONLY, decodedHello.flags)
        assertArrayEquals(secret, decodedHello.secret)

        val ack = ShellProtocol.HelloAckMsg(
            daemonVersion = 1,
            apiLevel = 36,
            capabilities = ShellProtocol.CAP_VIDEO_DISPLAY_MANAGER or
                ShellProtocol.CAP_VIDEO_HEVC or
                ShellProtocol.CAP_VIDEO_H264 or
                ShellProtocol.CAP_INPUT_INJECT or
                ShellProtocol.CAP_SCREEN_POWER_OFF or
                ShellProtocol.CAP_CLIPBOARD or
                ShellProtocol.CAP_AUDIO_PLAYBACK,
            displayWidth = 1080,
            displayHeight = 2400,
            rotation = 0,
            screenIsOn = true,
            physicalScreenOff = false,
            locked = true,
            maxRefreshHz = 120,
            deviceName = "SM-A736B",
        )
        val ackBytes = ShellProtocol.encodeHelloAck(ack)
        assertEquals(ShellProtocol.HELLO_ACK_FIXED_LEN + "SM-A736B".length, ackBytes.size)
        // Verify locked flag byte sits at offset 19 in S2C_HELLO_ACK payload
        assertEquals(1.toByte(), ackBytes[19])
        val decodedAck = ShellProtocol.decodeHelloAck(ackBytes)
        assertEquals(ack, decodedAck)
    }

    @Test
    fun displayInfoRoundTripAndLockedOffset() {
        val info = ShellProtocol.DisplayInfoMsg(
            displayWidth = 2400,
            displayHeight = 1080,
            rotation = 1,
            screenIsOn = true,
            physicalScreenOff = true,
            locked = true,
            maxRefreshHz = 120,
            densityDpi = 420,
        )
        val encoded = ShellProtocol.encodeDisplayInfo(info)
        assertEquals(ShellProtocol.DISPLAY_INFO_LEN, encoded.size)
        // Verify locked flag byte sits at offset 7 in S2C_DISPLAY_INFO payload
        assertEquals(1.toByte(), encoded[7])
        assertEquals(info, ShellProtocol.decodeDisplayInfo(encoded))
    }

    @Test
    fun videoAndAudioStreamingFramesRoundTripWithConfigPrepend() {
        val baos = ByteArrayOutputStream()
        val writer = ShellProtocol.FrameWriter(baos)

        val spsPps = byteArrayOf(0, 0, 0, 1, 0x67, 0x42, 0x00, 0x1F, 0, 0, 0, 1, 0x68, 0xCE.toByte())
        val idrSlice = byteArrayOf(0, 0, 0, 1, 0x65, 0x88.toByte(), 0x84.toByte())
        writer.writeVideoFrame(
            frameId = 42,
            ptsUs = 123_456_789L,
            width = 1080,
            height = 2400,
            codec = ShellProtocol.CODEC_H264,
            flags = ShellProtocol.VIDEO_FLAG_KEYFRAME or ShellProtocol.VIDEO_FLAG_CONFIG,
            rotation = 0,
            prefix = spsPps,
            data = idrSlice,
            dataOffset = 0,
            dataLength = idrSlice.size,
        )

        val pcm = ByteArray(960) { (it and 0xFF).toByte() }
        writer.writeAudioFrame(
            seq = 7,
            ptsUs = 987_654_321L,
            sampleRate = 48_000,
            channels = 2,
            format = ShellProtocol.AUDIO_FMT_PCM16,
            frameSamples = 240,
            pcmData = pcm,
            offset = 0,
            length = pcm.size,
        )

        val input = ByteArrayInputStream(baos.toByteArray())
        val vf = ShellProtocol.readFrame(input)!!
        assertEquals(ShellProtocol.S2C_VIDEO_FRAME, vf.msgType)
        val vhdr = ShellProtocol.decodeVideoFrameHeader(vf.payload)
        assertEquals(42, vhdr.frameId)
        assertEquals(123_456_789L, vhdr.ptsUs)
        assertEquals(1080, vhdr.width)
        assertEquals(2400, vhdr.height)
        assertEquals(ShellProtocol.CODEC_H264, vhdr.codec)
        assertEquals(ShellProtocol.VIDEO_FLAG_KEYFRAME or ShellProtocol.VIDEO_FLAG_CONFIG, vhdr.flags)
        assertEquals(0, vhdr.rotation)
        val annexB = vf.payload.copyOfRange(ShellProtocol.VIDEO_FRAME_SUBHDR_LEN, vf.payload.size)
        assertArrayEquals(spsPps + idrSlice, annexB)
        assertTrue(ShellVideoEncoder.containsConfigNal(ShellProtocol.CODEC_H264, annexB, 0, annexB.size))

        val af = ShellProtocol.readFrame(input)!!
        assertEquals(ShellProtocol.S2C_AUDIO_FRAME, af.msgType)
        val ahdr = ShellProtocol.decodeAudioFrameHeader(af.payload)
        assertEquals(7, ahdr.seq)
        assertEquals(987_654_321L, ahdr.ptsUs)
        assertEquals(48_000, ahdr.sampleRate)
        assertEquals(2, ahdr.channels)
        assertEquals(ShellProtocol.AUDIO_FMT_PCM16, ahdr.format)
        assertEquals(240, ahdr.frameSamples)
        assertArrayEquals(pcm, af.payload.copyOfRange(ShellProtocol.AUDIO_FRAME_SUBHDR_LEN, af.payload.size))

        assertNull(ShellProtocol.readFrame(input))
    }

    @Test
    fun controlMessagesRoundTrip() {
        val vs = ShellProtocol.VideoStartMsg(1920, 1080, 120, 12_000_000, ShellProtocol.CODEC_HEVC, ShellProtocol.VIDEO_START_FLAG_LOW_LATENCY)
        assertEquals(vs, ShellProtocol.decodeVideoStart(ShellProtocol.encodeVideoStart(vs)))

        val aud = ShellProtocol.AudioStartMsg(48_000, 2, ShellProtocol.AUDIO_MODE_PLAYBACK_KEEP_PHONE, 240)
        assertEquals(aud, ShellProtocol.decodeAudioStart(ShellProtocol.encodeAudioStart(aud)))

        val touch = ShellProtocol.TouchMsg(ShellProtocol.TOUCH_DOWN, 1, 32768, 65535, 65535)
        assertEquals(touch, ShellProtocol.decodeTouch(ShellProtocol.encodeTouch(touch)))

        val scroll = ShellProtocol.ScrollMsg(10000, 20000, -32, 96, 2)
        assertEquals(scroll, ShellProtocol.decodeScroll(ShellProtocol.encodeScroll(scroll)))

        val key = ShellProtocol.KeyMsg(ShellProtocol.KEY_DOWN, 0, 29, 4096)
        assertEquals(key, ShellProtocol.decodeKey(ShellProtocol.encodeKey(key)))

        val act = ShellProtocol.ActionMsg(ShellProtocol.ACTION_SCREEN_OFF, ShellProtocol.SCREEN_OFF_ARG_TOGGLE)
        assertEquals(act, ShellProtocol.decodeAction(ShellProtocol.encodeAction(act.actionId, act.arg)))

        assertTrue(ShellProtocol.decodeSetScreenOff(ShellProtocol.encodeSetScreenOff(true)))
        assertFalse(ShellProtocol.decodeSetScreenOff(ShellProtocol.encodeSetScreenOff(false)))

        val clipSet = ShellProtocol.ClipboardSetMsg(paste = true, text = "Hello FastControl 1234")
        assertEquals(clipSet, ShellProtocol.decodeClipboardSet(ShellProtocol.encodeClipboardSet(clipSet.text, clipSet.paste)))

        val clipData = ShellProtocol.ClipboardDataMsg(ShellProtocol.CLIP_SOURCE_ASYNC_CHANGE, "Copied from phone")
        assertEquals(clipData, ShellProtocol.decodeClipboardData(ShellProtocol.encodeClipboardData(clipData.source, clipData.text)))

        val err = ShellProtocol.ErrorMsg(ShellProtocol.ERR_INPUT_PERM, "Denied")
        assertEquals(err, ShellProtocol.decodeError(ShellProtocol.encodeError(err.code, err.message)))

        val pong = ShellProtocol.decodePong(ShellProtocol.encodePong(111L, 222L))
        assertEquals(111L to 222L, pong)
    }

    @Test
    fun malformedFramesAreRejected() {
        // Bad magic
        val badMagic = byteArrayOf(0x00, 0x00, 1, ShellProtocol.C2S_PING.toByte(), 0, 0, 0, 0)
        try {
            ShellProtocol.readFrame(ByteArrayInputStream(badMagic))
            fail("Expected ProtocolException for bad magic")
        } catch (_: ShellProtocol.ProtocolException) {
            // expected
        }

        // Unsupported version
        val badVer = byteArrayOf('F'.code.toByte(), 'C'.code.toByte(), 99, ShellProtocol.C2S_PING.toByte(), 0, 0, 0, 0)
        try {
            ShellProtocol.readFrame(ByteArrayInputStream(badVer))
            fail("Expected ProtocolException for bad version")
        } catch (_: ShellProtocol.ProtocolException) {
            // expected
        }

        // Oversized payload
        val oversized = byteArrayOf('F'.code.toByte(), 'C'.code.toByte(), 1, ShellProtocol.C2S_PING.toByte(), 0x01, 0x00, 0x40, 0x00)
        try {
            ShellProtocol.readFrame(ByteArrayInputStream(oversized), maxPayloadLen = 1024)
            fail("Expected ProtocolException for oversized payload")
        } catch (_: ShellProtocol.ProtocolException) {
            // expected
        }

        // Truncated payload
        val truncated = byteArrayOf('F'.code.toByte(), 'C'.code.toByte(), 1, ShellProtocol.C2S_PING.toByte(), 8, 0, 0, 0, 1, 2)
        try {
            ShellProtocol.readFrame(ByteArrayInputStream(truncated))
            fail("Expected EOFException for truncated payload")
        } catch (_: EOFException) {
            // expected
        }
    }

    @Test
    fun encodeSizePreservesPortraitAndLandscapeOrientation() {
        // Native 0x0 sizing across phone, QHD+, tablet, and 4K displays (zero arbitrary 2560 cap)
        assertEquals(1080 to 2400, ShellVideoEncoder.computeEncodeSize(1080, 2400, 0, 0, 2, 2))
        assertEquals(1440 to 3120, ShellVideoEncoder.computeEncodeSize(1440, 3120, 0, 0, 2, 2))
        assertEquals(2560 to 1600, ShellVideoEncoder.computeEncodeSize(2560, 1600, 0, 0, 2, 2))
        assertEquals(3840 to 2160, ShellVideoEncoder.computeEncodeSize(3840, 2160, 0, 0, 2, 2))

        // Requested bounds >= native preserve full native resolution without upscaling or 2560 clamp
        assertEquals(1440 to 3120, ShellVideoEncoder.computeEncodeSize(1440, 3120, 4096, 4096, 2, 2))
        assertEquals(3840 to 2160, ShellVideoEncoder.computeEncodeSize(3840, 2160, 3840, 2160, 2, 2))

        // Portrait 1080x2400 capped by 1920x1080 bounding box -> preserves portrait (long side <= 1920)
        val (pw, ph) = ShellVideoEncoder.computeEncodeSize(1080, 2400, 1920, 1080, 16)
        assertTrue(ph > pw)
        assertTrue(ph <= 1920)
        assertEquals(0, pw % 16)
        assertEquals(0, ph % 16)

        // Landscape 2400x1080 capped by 1920x1080 bounding box -> preserves landscape (long side <= 1920)
        val (lw, lh) = ShellVideoEncoder.computeEncodeSize(2400, 1080, 1920, 1080, 16)
        assertTrue(lw > lh)
        assertTrue(lw <= 1920)
        assertEquals(0, lw % 16)
        assertEquals(0, lh % 16)
        assertEquals(ph, lw)
        assertEquals(pw, lh)
    }

    @Test
    fun hardwareLimitsClampAndFallbackProgression() {
        // Within hardware VideoCapabilities upper bounds -> untouched native
        assertEquals(1440 to 3120, ShellVideoEncoder.clampToHardwareLimits(1440, 3120, 4096, 4096, 2, 2))
        assertEquals(3840 to 2160, ShellVideoEncoder.clampToHardwareLimits(3840, 2160, 4096, 2160, 2, 2))

        // Exceeds hardware VideoCapabilities upper bounds -> aspect-preserving aligned clamp
        val (cw, ch) = ShellVideoEncoder.clampToHardwareLimits(3840, 2160, 2560, 1440, 16, 16)
        assertEquals(2560, cw)
        assertEquals(1440, ch)

        val (pw, ph) = ShellVideoEncoder.clampToHardwareLimits(1440, 3120, 2160, 2160, 8, 8)
        assertTrue(pw <= 2160 && ph <= 2160)
        assertEquals(0, pw % 8)
        assertEquals(0, ph % 8)
        assertTrue(ph > pw)

        // Fallback progression steps down from actual native/attempted edge (starts above 2560 for >4K)
        assertEquals(3840, ShellVideoEncoder.pickSmallerSizeCap(5120, 2880, 0))
        assertEquals(2560, ShellVideoEncoder.pickSmallerSizeCap(3840, 2160, 0))
        assertEquals(2560, ShellVideoEncoder.pickSmallerSizeCap(1440, 3120, 0))
        assertEquals(1920, ShellVideoEncoder.pickSmallerSizeCap(1440, 3120, 2560))
        assertEquals(1920, ShellVideoEncoder.pickSmallerSizeCap(1080, 2400, 0))
        assertEquals(0, ShellVideoEncoder.pickSmallerSizeCap(800, 600, 800))
    }

    @Test
    fun supportedFpsSelectionAndBitrateHysteresis() {
        // SM7325 1080x2400 reports maxHwFps ~102.4 (<120): QTI snaps to 60 fps instead of crashing or HFR batching
        assertEquals(60, ShellVideoEncoder.selectSupportedFps(120, 102.4, sizeAndRateSupported = false, isQtiCodec = true))
        // Flagship HW supporting true 120 fps keeps 120 fps
        assertEquals(120, ShellVideoEncoder.selectSupportedFps(120, 120.0, sizeAndRateSupported = true, isQtiCodec = true))
        // Non-QTI HW supporting 90 fps caps to 90 fps
        assertEquals(90, ShellVideoEncoder.selectSupportedFps(120, 90.0, sizeAndRateSupported = false, isQtiCodec = false))

        // Bitrate hysteresis: ignore <15% jitter, apply immediate >=20% drop, rate-limit upward steps >=1.5s
        assertTrue(ShellVideoEncoder.shouldApplyBitrateUpdate(0, 20_000_000, 0L))
        assertFalse(ShellVideoEncoder.shouldApplyBitrateUpdate(20_000_000, 22_000_000, 2_000L))
        assertFalse(ShellVideoEncoder.shouldApplyBitrateUpdate(20_000_000, 25_000_000, 400L))
        assertTrue(ShellVideoEncoder.shouldApplyBitrateUpdate(20_000_000, 25_000_000, 1_500L))
        assertTrue(ShellVideoEncoder.shouldApplyBitrateUpdate(20_000_000, 15_500_000, 50L))
        assertFalse(ShellVideoEncoder.shouldApplyBitrateUpdate(20_000_000, 16_500_000, 100L))
        assertTrue(ShellVideoEncoder.shouldApplyBitrateUpdate(20_000_000, 16_500_000, 600L))
        assertFalse(ShellVideoEncoder.shouldApplyBitrateUpdate(20_000_000, 18_000_000, 2_000L))
    }

    @Test
    fun videoFrameQueueDropsStaleDeltasAndPurgesOnFreshIdr() {
        val q = ShellVideoEncoder.VideoFrameQueue(maxPending = 2)
        fun mkFrame(id: Int, isKey: Boolean) = ShellVideoEncoder.PendingVideoFrame(
            frameId = id,
            ptsUs = id * 16_666L,
            width = 1080,
            height = 2400,
            codec = ShellProtocol.CODEC_HEVC,
            flags = if (isKey) ShellProtocol.VIDEO_FLAG_KEYFRAME else 0,
            rotation = 0,
            prefix = null,
            data = q.acquireBuffer(64),
            dataLength = 64,
            isKey = isKey,
        )

        assertTrue(q.offer(mkFrame(1, isKey = true)))
        assertTrue(q.offer(mkFrame(2, isKey = false)))
        // Queue full (2): delta 3 dropped, enters awaitingFreshIdr
        assertFalse(q.offer(mkFrame(3, isKey = false)))
        // Even after draining one slot, subsequent delta 4 stays dropped until a fresh IDR arrives
        val first = q.take()!!
        assertEquals(1, first.frameId)
        q.recycleBuffer(first.data)
        assertFalse(q.offer(mkFrame(4, isKey = false)))
        // Fresh IDR 5 clears awaitingFreshIdr and purges stale queued delta 2; IDR 6 supersedes IDR 5
        assertTrue(q.offer(mkFrame(5, isKey = true)))
        assertTrue(q.offer(mkFrame(6, isKey = true)))
        // Subsequent delta 7 after fresh IDR 6 is accepted normally
        assertTrue(q.offer(mkFrame(7, isKey = false)))
        val a = q.take()!!
        val b = q.take()!!
        assertEquals(6, a.frameId)
        assertEquals(7, b.frameId)
        q.close()
    }

    @Test
    fun inputCoordinateAndScrollMappingBounds() {
        assertEquals(0f, ShellInputController.normToPixel(0, 1080), 0.001f)
        assertEquals(1079f, ShellInputController.normToPixel(65535, 1080), 0.001f)
        assertEquals(0f, ShellInputController.scaleScrollDelta(0), 0.001f)
        assertTrue(ShellInputController.scaleScrollDelta(16) >= 0.05f)
        assertTrue(ShellInputController.scaleScrollDelta(-16) <= -0.05f)
    }

    @Test
    fun loopbackTcpConstantsAndFramingRoundTrip() {
        assertEquals("127.0.0.1", ShellProtocol.LOOPBACK_HOST)
        assertEquals(47919, ShellProtocol.DEFAULT_PORT)
        val secret = ShellProtocol.hexToSecret(sampleSecretHex)!!
        java.net.ServerSocket(0, 2, java.net.InetAddress.getByName(ShellProtocol.LOOPBACK_HOST)).use { server ->
            val port = server.localPort
            val serverThread = Thread {
                server.accept().use { client ->
                    val frame = ShellProtocol.readFrame(client.getInputStream())!!
                    assertEquals(ShellProtocol.C2S_HELLO, frame.msgType)
                    val hello = ShellProtocol.decodeHello(frame.payload)
                    assertTrue(ShellProtocol.constantTimeEquals(secret, hello.secret))
                    ShellProtocol.writeFrame(client.getOutputStream(), ShellProtocol.S2C_PONG, ShellProtocol.encodePong(10L, 20L))
                }
            }
            serverThread.start()
            java.net.Socket(ShellProtocol.LOOPBACK_HOST, port).use { client ->
                client.tcpNoDelay = true
                ShellProtocol.writeFrame(
                    client.getOutputStream(),
                    ShellProtocol.C2S_HELLO,
                    ShellProtocol.encodeHello(flags = ShellProtocol.HELLO_FLAG_PROBE_ONLY, secret = secret),
                )
                val reply = ShellProtocol.readFrame(client.getInputStream())!!
                assertEquals(ShellProtocol.S2C_PONG, reply.msgType)
                assertEquals(10L to 20L, ShellProtocol.decodePong(reply.payload))
            }
            serverThread.join(2000L)
        }
    }
}
