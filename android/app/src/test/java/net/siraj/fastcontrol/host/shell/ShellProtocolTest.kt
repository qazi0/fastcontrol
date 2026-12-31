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
        assertEquals(24_000_000, ShellVideoEncoder.DEFAULT_BITRATE_BPS)
        // SM7325 1080x2400 reports maxHwFps ~102.4: 10% QTI headroom (91 -> snap 90) selects 90 fps cleanly
        assertEquals(90, ShellVideoEncoder.selectSupportedFps(90, 102.4, sizeAndRateSupported = true, isQtiCodec = true))
        assertEquals(90, ShellVideoEncoder.selectSupportedFps(120, 102.4, sizeAndRateSupported = false, isQtiCodec = true))
        assertEquals(90, ShellVideoEncoder.selectSupportedFps(100, 102.4, sizeAndRateSupported = true, isQtiCodec = true))
        assertEquals(60, ShellVideoEncoder.selectSupportedFps(60, 102.4, sizeAndRateSupported = true, isQtiCodec = true))
        // Flagship QTI HW with >=10% headroom (hwMax >= 134) keeps full 120-240 fps
        assertEquals(120, ShellVideoEncoder.selectSupportedFps(120, 134.0, sizeAndRateSupported = true, isQtiCodec = true))
        assertEquals(144, ShellVideoEncoder.selectSupportedFps(144, 160.0, sizeAndRateSupported = true, isQtiCodec = true))
        assertEquals(240, ShellVideoEncoder.selectSupportedFps(240, 270.0, sizeAndRateSupported = true, isQtiCodec = true))
        // Non-QTI HW passes straight up to hwMax (up to 240 fps)
        assertEquals(240, ShellVideoEncoder.selectSupportedFps(240, 240.0, sizeAndRateSupported = true, isQtiCodec = false))
        assertEquals(240, ShellVideoEncoder.selectSupportedFps(300, 240.0, sizeAndRateSupported = false, isQtiCodec = false))
        // Midrange QTI HW below 90 fps headroom snaps cleanly to 60 fps (never below 60)
        assertEquals(60, ShellVideoEncoder.selectSupportedFps(120, 75.0, sizeAndRateSupported = false, isQtiCodec = true))
        assertEquals(60, ShellVideoEncoder.selectSupportedFps(60, 62.0, sizeAndRateSupported = true, isQtiCodec = true))
        // Non-QTI HW supporting 90 fps caps to 90 fps
        assertEquals(90, ShellVideoEncoder.selectSupportedFps(120, 90.0, sizeAndRateSupported = false, isQtiCodec = false))

        // Bitrate hysteresis: ignore <15% jitter, enforce >=1000ms cooldown on ALL downward cuts (even >=20%),
        // and enforce >=1500ms cooldown on upward steps.
        assertTrue(ShellVideoEncoder.shouldApplyBitrateUpdate(0, 20_000_000, 0L))
        assertFalse(ShellVideoEncoder.shouldApplyBitrateUpdate(20_000_000, 22_000_000, 2_000L))
        assertFalse(ShellVideoEncoder.shouldApplyBitrateUpdate(20_000_000, 25_000_000, 400L))
        assertTrue(ShellVideoEncoder.shouldApplyBitrateUpdate(20_000_000, 25_000_000, 1_500L))
        assertFalse(ShellVideoEncoder.shouldApplyBitrateUpdate(20_000_000, 15_500_000, 50L))
        assertFalse(ShellVideoEncoder.shouldApplyBitrateUpdate(20_000_000, 15_500_000, 999L))
        assertTrue(ShellVideoEncoder.shouldApplyBitrateUpdate(20_000_000, 15_500_000, 1_000L))
        assertFalse(ShellVideoEncoder.shouldApplyBitrateUpdate(20_000_000, 16_500_000, 600L))
        assertTrue(ShellVideoEncoder.shouldApplyBitrateUpdate(20_000_000, 16_500_000, 1_000L))
        assertFalse(ShellVideoEncoder.shouldApplyBitrateUpdate(20_000_000, 18_000_000, 2_000L))
    }

    @Test
    fun videoFrameQueueCapacity4DropsWithReasonsAndPurgesOnFreshIdr() {
        assertEquals(4, ShellVideoEncoder.MAX_PENDING_VIDEO_FRAMES)
        val q = ShellVideoEncoder.VideoFrameQueue()
        assertEquals(4, q.maxPending)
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

        // Default 4-slot capacity accepts 4 queued frames without dropping
        assertTrue(q.offerDetailed(mkFrame(1, isKey = true)).enqueued)
        assertTrue(q.offerDetailed(mkFrame(2, isKey = false)).enqueued)
        assertTrue(q.offerDetailed(mkFrame(3, isKey = false)).enqueued)
        assertTrue(q.offerDetailed(mkFrame(4, isKey = false)).enqueued)
        assertEquals(0L, q.totalDrops())

        // 5th frame drops with reason "queue_full" and enters awaitingFreshIdr
        val dropFull = q.offerDetailed(mkFrame(5, isKey = false))
        assertFalse(dropFull.enqueued)
        assertEquals("queue_full", dropFull.dropReason)
        assertEquals(1L, dropFull.totalDrops)

        // Even after draining one slot, subsequent delta stays dropped with "awaiting_idr" until IDR arrives
        val first = q.take()!!
        assertEquals(1, first.frameId)
        q.recycleBuffer(first.data)
        val dropAwait = q.offerDetailed(mkFrame(6, isKey = false))
        assertFalse(dropAwait.enqueued)
        assertEquals("awaiting_idr", dropAwait.dropReason)
        assertEquals(2L, dropAwait.totalDrops)

        // Fresh IDR 7 clears awaitingFreshIdr and purges the 3 stale queued deltas (2, 3, 4)
        val idr7 = q.offerDetailed(mkFrame(7, isKey = true))
        assertTrue(idr7.enqueued)
        assertEquals(3, idr7.purgedCount)
        assertEquals(5L, idr7.totalDrops)

        // Newer IDR 8 supersedes IDR 7
        val idr8 = q.offerDetailed(mkFrame(8, isKey = true))
        assertTrue(idr8.enqueued)
        assertEquals(1, idr8.purgedCount)
        assertEquals(6L, idr8.totalDrops)

        // Subsequent delta 9 after fresh IDR 8 is accepted normally
        assertTrue(q.offer(mkFrame(9, isKey = false)))
        val a = q.take()!!
        val b = q.take()!!
        assertEquals(8, a.frameId)
        assertEquals(9, b.frameId)
        q.close()
    }

    @Test
    fun captureToDequeueLatencyMatchingAndInputScrollScaling() {
        // Monotonic clock match
        assertEquals(12_500L, ShellVideoEncoder.computeCaptureToDequeueUs(1_000_000L, 1_012_500L, 9_000_000L))
        // Boottime clock fallback match
        assertEquals(8_000L, ShellVideoEncoder.computeCaptureToDequeueUs(9_000_000L, 1_000_000L, 9_008_000L))
        // Zero or mismatched PTS returns -1
        assertEquals(-1L, ShellVideoEncoder.computeCaptureToDequeueUs(0L, 1_000_000L, 1_000_000L))
        assertEquals(-1L, ShellVideoEncoder.computeCaptureToDequeueUs(50_000_000L, 1_000_000L, 2_000_000L))

        // Input coordinate mapping and smooth proportional trackpad scroll scaling
        assertEquals(0f, ShellInputController.normToPixel(0, 1080), 0.001f)
        assertEquals(1079f, ShellInputController.normToPixel(65535, 1080), 0.001f)
        assertEquals(0f, ShellInputController.scaleScrollDelta(0), 0.001f)
        // Fine 1 px trackpad tick stays proportional (1/48 ~= 0.0208), NOT stepped up to 0.05
        assertEquals(1f / 48f, ShellInputController.scaleScrollDelta(1), 0.0001f)
        assertEquals(-1f / 48f, ShellInputController.scaleScrollDelta(-1), 0.0001f)
        assertEquals(1f, ShellInputController.scaleScrollDelta(48), 0.0001f)
        assertEquals(12f, ShellInputController.scaleScrollDelta(1000), 0.0001f)
        assertEquals(-12f, ShellInputController.scaleScrollDelta(-1000), 0.0001f)
    }

    @Test
    fun inputControllerDisplaySizeCacheLifecycle() {
        val ctrl = ShellInputController(
            onClipboardChanged = {},
            onDisplayStateChanged = {},
            onError = { _, _ -> },
        )
        assertNull(ctrl.getCachedDisplaySize())
        ctrl.updateCachedDisplaySize(1080, 2400)
        assertEquals(ShellInputController.DisplaySize(1080, 2400), ctrl.getCachedDisplaySize())
        ctrl.updateCachedDisplaySize(2400, 1080)
        assertEquals(ShellInputController.DisplaySize(2400, 1080), ctrl.getCachedDisplaySize())
        ctrl.invalidateCachedDisplaySize()
        assertNull(ctrl.getCachedDisplaySize())
    }

    @Test
    fun firstFrameWatchdogAndUniqueMirrorDisplayNames() {
        assertEquals("fastcontrol_shell_1", ShellVideoEncoder.nextMirrorDisplayName(1))
        assertEquals("fastcontrol_shell_2", ShellVideoEncoder.nextMirrorDisplayName(2))
        assertEquals(1_200L, ShellVideoEncoder.FIRST_FRAME_WATCHDOG_MS)

        // Before nudge threshold -> NONE
        assertEquals(
            ShellVideoEncoder.WatchdogAction.NONE,
            ShellVideoEncoder.evaluateFirstFrameWatchdog(599L, sentPicture = false, screenInteractive = true, nudgeSent = false),
        )
        // At nudge threshold -> NUDGE once, then NONE until watchdog timeout
        assertEquals(
            ShellVideoEncoder.WatchdogAction.NUDGE,
            ShellVideoEncoder.evaluateFirstFrameWatchdog(600L, sentPicture = false, screenInteractive = true, nudgeSent = false),
        )
        assertEquals(
            ShellVideoEncoder.WatchdogAction.NONE,
            ShellVideoEncoder.evaluateFirstFrameWatchdog(900L, sentPicture = false, screenInteractive = true, nudgeSent = true),
        )
        // At 1200ms with 0 frames on awake display -> RECOVER
        assertEquals(
            ShellVideoEncoder.WatchdogAction.RECOVER,
            ShellVideoEncoder.evaluateFirstFrameWatchdog(1_200L, sentPicture = false, screenInteractive = true, nudgeSent = true),
        )
        // Never triggers once a frame arrived or while screen is asleep
        assertEquals(
            ShellVideoEncoder.WatchdogAction.NONE,
            ShellVideoEncoder.evaluateFirstFrameWatchdog(5_000L, sentPicture = true, screenInteractive = true, nudgeSent = true),
        )
        assertEquals(
            ShellVideoEncoder.WatchdogAction.NONE,
            ShellVideoEncoder.evaluateFirstFrameWatchdog(5_000L, sentPicture = false, screenInteractive = false, nudgeSent = false),
        )

        // Refresh-config fallback policy: <=60 fps falls back to 5-arg immediately; >60 fps retries 90Hz once first
        assertTrue(ShellVideoEncoder.shouldFallbackFromRefreshConfig(usedRefreshConfig = true, targetFps = 60, recoveryAttempt = 1))
        assertFalse(ShellVideoEncoder.shouldFallbackFromRefreshConfig(usedRefreshConfig = true, targetFps = 90, recoveryAttempt = 1))
        assertTrue(ShellVideoEncoder.shouldFallbackFromRefreshConfig(usedRefreshConfig = true, targetFps = 90, recoveryAttempt = 2))
        assertFalse(ShellVideoEncoder.shouldFallbackFromRefreshConfig(usedRefreshConfig = false, targetFps = 60, recoveryAttempt = 1))
    }

    @Test
    fun directUdpWireCodecsMatchCanonicalLeContract() {
        assertEquals(0x200, ShellProtocol.CAP_INPROCESS_UDP)
        assertEquals(0x40, ShellProtocol.C2S_UDP_START)
        assertEquals(0x41, ShellProtocol.C2S_UDP_STOP)
        assertEquals(0x42, ShellProtocol.C2S_UDP_UPSERT_CLIENT)
        assertEquals(0x43, ShellProtocol.C2S_UDP_REMOVE_CLIENT)
        assertEquals(0x44, ShellProtocol.C2S_UDP_SET_LINK_BUDGET)
        assertEquals(0x45, ShellProtocol.C2S_UDP_DISCONNECT_PEER)
        assertEquals(0xA0, ShellProtocol.S2C_UDP_ACK)
        assertEquals(0xA1, ShellProtocol.S2C_UDP_STATE)
        assertEquals(0xA2, ShellProtocol.S2C_UDP_CLIPBOARD_IMAGE)

        val seed64 = ByteArray(64) { (it + 7).toByte() }
        val xPk = ByteArray(32) { (it + 1).toByte() }
        val edPk = ByteArray(32) { (it + 33).toByte() }
        val client = ShellProtocol.UdpClientEntry(xPk, edPk, "Work Mac")
        val start = ShellProtocol.UdpStartMsg(
            port = 47910,
            defaultBitrateKbps = 12_000,
            maxBitrateKbps = 14_000,
            lanFloorKbps = 8_400,
            seed64 = seed64,
            hostName = "Galaxy A73",
            clients = listOf(client),
        )
        val startBytes = ShellProtocol.encodeUdpStart(start)
        // Verify exact #366/#367 LE offsets: port@0, maxKbps@2, defaultKbps@6, lanFloorKbps@10
        val bb = java.nio.ByteBuffer.wrap(startBytes).order(java.nio.ByteOrder.LITTLE_ENDIAN)
        assertEquals(47910, bb.short.toInt() and 0xFFFF)
        assertEquals(14_000, bb.int)
        assertEquals(12_000, bb.int)
        assertEquals(8_400, bb.int)
        assertEquals(start, ShellProtocol.decodeUdpStart(startBytes))

        val upsertBytes = ShellProtocol.encodeUdpUpsertClient(client)
        assertEquals(client, ShellProtocol.decodeUdpUpsertClient(upsertBytes))

        val remBytes = ShellProtocol.encodeUdpRemoveClient(xPk)
        assertArrayEquals(xPk, ShellProtocol.decodeUdpRemoveClient(remBytes))

        val budget = ShellProtocol.UdpLinkBudgetMsg(defaultBitrateKbps = 8_000, maxBitrateKbps = 10_000, lanFloorKbps = 6_000)
        val budgetBytes = ShellProtocol.encodeUdpLinkBudget(budget)
        assertEquals(12, budgetBytes.size)
        val bbb = java.nio.ByteBuffer.wrap(budgetBytes).order(java.nio.ByteOrder.LITTLE_ENDIAN)
        assertEquals(8_000, bbb.int)
        assertEquals(10_000, bbb.int)
        assertEquals(6_000, bbb.int)
        assertEquals(budget, ShellProtocol.decodeUdpLinkBudget(budgetBytes))

        val ack = ShellProtocol.UdpAckMsg(ShellProtocol.C2S_UDP_START, ok = true, value = 47910L, error = "")
        val ackBytes = ShellProtocol.encodeUdpAck(ack)
        assertEquals(12, ackBytes.size)
        assertEquals(ack, ShellProtocol.decodeUdpAck(ackBytes))

        val ackErr = ShellProtocol.UdpAckMsg(ShellProtocol.C2S_UDP_UPSERT_CLIENT, ok = false, value = -1L, error = "bad key")
        assertEquals(ackErr, ShellProtocol.decodeUdpAck(ShellProtocol.encodeUdpAck(ackErr)))

        val state = ShellProtocol.UdpStateMsg(
            state = 3,
            streaming = true,
            codec = ShellProtocol.CODEC_HEVC,
            width = 1080,
            height = 2400,
            fpsX10 = 900,
            bitrateKbps = 12_000,
            rttUs = 4_200,
            peerIp = "192.168.1.101",
            peerName = "M5-MacBook-Pro",
        )
        val stateBytes = ShellProtocol.encodeUdpState(state)
        assertEquals(22 + "192.168.1.101".length + "M5-MacBook-Pro".length, stateBytes.size)
        assertEquals(state, ShellProtocol.decodeUdpState(stateBytes))

        val img = byteArrayOf(0x89.toByte(), 0x50, 0x4E, 0x47, 1, 2, 3)
        val imgMsg = ShellProtocol.decodeUdpClipboardImage(ShellProtocol.encodeUdpClipboardImage(true, img))
        assertTrue(imgMsg.paste)
        assertArrayEquals(img, imgMsg.imageBytes)
    }

    @Test
    fun pcm16SilenceGateOperatingRateAndNonBlockingAudioWriter() {
        // Silence gate: digital zero and <=4 noise floor are silent; >4 triggers sound + 250ms hangover
        val silent = ByteArray(960)
        val tinyNoise = ByteArray(960)
        tinyNoise[0] = 4 // +4
        tinyNoise[2] = (-4).toByte()
        tinyNoise[3] = (-1).toByte() // -4 in LE signed 16-bit
        val loud = ByteArray(960)
        loud[10] = 0x20
        loud[11] = 0x01 // +288

        assertTrue(ShellAudioCapturer.isSilentPcm16(silent, silent.size))
        assertTrue(ShellAudioCapturer.isSilentPcm16(tinyNoise, tinyNoise.size))
        assertFalse(ShellAudioCapturer.isSilentPcm16(loud, loud.size))

        val gate = ShellAudioCapturer.SilenceGate(hangoverMs = 250L, threshold = 4)
        assertFalse(gate.shouldTransmit(silent, silent.size, nowMs = 1_000L))
        assertTrue(gate.shouldTransmit(loud, loud.size, nowMs = 1_100L))
        assertTrue(gate.shouldTransmit(silent, silent.size, nowMs = 1_349L))
        assertFalse(gate.shouldTransmit(silent, silent.size, nowMs = 1_350L))

        // Venus operating-rate headroom: 60/90 fps on SM7325 (hwMax=102.4) clocks Venus at 102
        assertEquals(102, ShellVideoEncoder.selectOperatingRate(90, 102.4))
        assertEquals(102, ShellVideoEncoder.selectOperatingRate(60, 102.4))
        assertEquals(120, ShellVideoEncoder.selectOperatingRate(120, 0.0))

        // Direct UDP budget & ABR clamp parity
        val budget24g = ShellDirectUdpHost.sanitizeBudget(ShellProtocol.UdpLinkBudgetMsg(12_000, 14_000, 8_400))
        assertEquals(12_000, ShellDirectUdpHost.resolveInitialBitrateKbps(24_000, budget24g))
        assertEquals(8_400, ShellDirectUdpHost.clampAbrBitrateKbps(6_000, budget24g.lanFloorKbps, budget24g.maxBitrateKbps))
        assertEquals(3_500, ShellDirectUdpHost.clampAbrBitrateKbps(3_500, budget24g.lanFloorKbps, budget24g.maxBitrateKbps))

        // FrameWriter non-blocking tryWriteAudioFrame drops immediately under video backpressure
        val baos = ByteArrayOutputStream()
        val fw = ShellProtocol.FrameWriter(baos)
        fw.videoBackpressureActive = true
        assertFalse(fw.tryWriteAudioFrame(1, 100L, 48_000, 2, ShellProtocol.AUDIO_FMT_PCM16, 240, loud, 0, loud.size))
        assertEquals(0, baos.size())
        fw.videoBackpressureActive = false
        assertTrue(fw.tryWriteAudioFrame(2, 200L, 48_000, 2, ShellProtocol.AUDIO_FMT_PCM16, 240, loud, 0, loud.size))
        assertTrue(baos.size() > loud.size)

        // Direct UDP host wipes req.seed64 even on early error return (closed / missing native lib)
        val input = ShellInputController({}, {}, { _, _ -> })
        val video = ShellVideoEncoder(fw, {}, { _, _ -> })
        val audio = ShellAudioCapturer(fw, { _, _ -> })
        val directHost = ShellDirectUdpHost(input, video, audio, {}, { _, _ -> }, {}, {})
        val seed64 = ByteArray(64) { 0x5A }
        val startReq = ShellProtocol.UdpStartMsg(
            port = 47910,
            defaultBitrateKbps = 12_000,
            maxBitrateKbps = 14_000,
            lanFloorKbps = 8_400,
            seed64 = seed64,
            hostName = "TestPhone",
            clients = emptyList(),
        )
        directHost.close()
        val closedAck = directHost.start(startReq)
        assertFalse(closedAck.ok)
        assertTrue(seed64.all { it == 0.toByte() })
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
