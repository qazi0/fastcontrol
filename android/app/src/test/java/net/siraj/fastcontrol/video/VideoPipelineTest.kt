package net.siraj.fastcontrol.video

import net.siraj.fastcontrol.bridge.MdConstants
import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertTrue
import org.junit.Test

class VideoPipelineTest {
    @Test
    fun parsesHevcVpsSpsPpsAndStripsFromPayload() {
        val vps = byteArrayOf(0x00, 0x00, 0x00, 0x01, 0x40, 0x01, 0x0C, 0x01)
        val sps = byteArrayOf(0x00, 0x00, 0x00, 0x01, 0x42, 0x01, 0x01, 0x01)
        val pps = byteArrayOf(0x00, 0x00, 0x00, 0x01, 0x44, 0x01, 0xC1.toByte())
        val idr = byteArrayOf(0x00, 0x00, 0x00, 0x01, 0x26, 0x01, 0xAF.toByte(), 0x11)
        val frame = vps + sps + pps + idr

        val extracted = AnnexBConfigParser.parse(MdConstants.CODEC_HEVC, frame)
        assertTrue(extracted.hasConfig)
        assertArrayEquals(vps + sps + pps, extracted.csd0)
        assertArrayEquals(idr, extracted.pictureData)
    }

    @Test
    fun parsesAvcSpsPpsSeparately() {
        val sps = byteArrayOf(0x00, 0x00, 0x00, 0x01, 0x67, 0x42, 0x00, 0x1E)
        val pps = byteArrayOf(0x00, 0x00, 0x00, 0x01, 0x68, 0xCE.toByte(), 0x3C)
        val slice = byteArrayOf(0x00, 0x00, 0x00, 0x01, 0x65, 0x88.toByte(), 0x84.toByte())

        val extracted = AnnexBConfigParser.parse(MdConstants.CODEC_H264, sps + pps + slice)
        assertTrue(extracted.hasConfig)
        assertArrayEquals(sps, extracted.csd0)
        assertArrayEquals(pps, extracted.csd1)
        assertArrayEquals(slice, extracted.pictureData)
    }

    private class FakeBackend : VideoDecoderBackend {
        override var isConfigured: Boolean = false
        var configuredWidth: Int = 0
        var configuredHeight: Int = 0
        var queuedCount: Int = 0
        var releasedCount: Int = 0
        var nextQueueResult: QueueInputResult = QueueInputResult.QUEUED
        val pendingOutputs = ArrayList<Long>()
        val renderedDecisions = ArrayList<Pair<Long, Boolean>>()

        override fun configure(
            surface: Any,
            codecType: Int,
            width: Int,
            height: Int,
            csd0: ByteArray?,
            csd1: ByteArray?,
        ): Boolean {
            isConfigured = true
            configuredWidth = width
            configuredHeight = height
            return true
        }

        override fun flush(): Boolean = true

        override fun queueInput(bytes: ByteArray, ptsUs: Long, codecFlags: Int): QueueInputResult {
            if (nextQueueResult != QueueInputResult.QUEUED) {
                return nextQueueResult
            }
            queuedCount++
            pendingOutputs.add(ptsUs)
            return QueueInputResult.QUEUED
        }

        override fun drainLatest(
            allowRender: () -> Boolean,
            onRenderedPts: (Long) -> Unit,
            onFormatSizeChanged: (Int, Int) -> Unit,
            firstDequeueTimeoutUs: Long,
        ): DrainResult {
            if (pendingOutputs.isEmpty()) return DrainResult.OK
            val renderIdx = VideoDecoderCore.selectRenderIndexForLatestDrain(
                readyCount = pendingOutputs.size,
                allowRender = allowRender(),
            )
            for (i in pendingOutputs.indices) {
                val pts = pendingOutputs[i]
                renderedDecisions.add(pts to (i == renderIdx))
                onRenderedPts(pts)
            }
            pendingOutputs.clear()
            return DrainResult.OK
        }

        override fun release() {
            isConfigured = false
            pendingOutputs.clear()
            releasedCount++
        }
    }

    @Test
    fun decoderCoreWaitsForKeyframeAndReleasesOnSurfaceDetach() {
        val backend = FakeBackend()
        var idrRequests = 0
        val core = VideoDecoderCore(
            backend = backend,
            onDecodeLatencyUs = {},
            onVideoDimensionsChanged = { _, _ -> },
            onRequestKeyframe = { idrRequests++ },
        )

        val gen = core.surfaceGeneration.incrementAndGet()
        core.attachSurfaceOnOwner("fake-surface", gen, isValid = true)

        // Non-keyframe dropped while waiting for initial keyframe.
        val pFrame = byteArrayOf(0x00, 0x00, 0x00, 0x01, 0x02, 0x01, 0x05)
        core.enqueueFrame(pFrame, 1000L, MdConstants.CODEC_HEVC, 1920, 1080, flags = 0, frameId = 1)
        core.processQueueOnOwner()
        assertFalse(backend.isConfigured)
        assertEquals(0, backend.queuedCount)

        // Keyframe with complete HEVC VPS+SPS+PPS configures decoder and queues frame.
        val keyframe = byteArrayOf(
            0x00, 0x00, 0x00, 0x01, 0x40, 0x01, 0x0C,
            0x00, 0x00, 0x00, 0x01, 0x42, 0x01, 0x01,
            0x00, 0x00, 0x00, 0x01, 0x44, 0x01, 0xC1.toByte(),
            0x00, 0x00, 0x00, 0x01, 0x26, 0x01, 0xAF.toByte(),
        )
        core.enqueueFrame(
            keyframe,
            2000L,
            MdConstants.CODEC_HEVC,
            1920,
            1080,
            flags = MdConstants.VIDEO_FLAG_KEYFRAME or MdConstants.VIDEO_FLAG_CONFIG,
            frameId = 2,
        )
        core.processQueueOnOwner()
        assertTrue(backend.isConfigured)
        assertEquals(1920, backend.configuredWidth)
        assertEquals(1080, backend.configuredHeight)
        assertTrue(backend.queuedCount >= 1)

        core.detachSurfaceOnOwner()
        assertFalse(backend.isConfigured)
        assertNotNull(idrRequests)
        assertTrue(backend.releasedCount >= 1)
    }

    @Test
    fun latestFrameDrainDropsStaleOutputsWithZeroBacklog() {
        assertEquals(-1, VideoDecoderCore.selectRenderIndexForLatestDrain(0, allowRender = true))
        assertEquals(-1, VideoDecoderCore.selectRenderIndexForLatestDrain(3, allowRender = false))
        assertEquals(0, VideoDecoderCore.selectRenderIndexForLatestDrain(1, allowRender = true))
        assertEquals(2, VideoDecoderCore.selectRenderIndexForLatestDrain(3, allowRender = true))

        var clockNs = 10_000_000_000L
        val decodeLatencies = ArrayList<Int>()
        val backend = FakeBackend()
        val core = VideoDecoderCore(
            backend = backend,
            onDecodeLatencyUs = { decodeLatencies.add(it) },
            onVideoDimensionsChanged = { _, _ -> },
            onRequestKeyframe = {},
            nanoTimeProvider = { clockNs },
        )

        val gen = core.surfaceGeneration.incrementAndGet()
        core.attachSurfaceOnOwner("fake-surface", gen, isValid = true)

        val keyframe = byteArrayOf(
            0x00, 0x00, 0x00, 0x01, 0x40, 0x01, 0x0C,
            0x00, 0x00, 0x00, 0x01, 0x42, 0x01, 0x01,
            0x00, 0x00, 0x00, 0x01, 0x44, 0x01, 0xC1.toByte(),
            0x00, 0x00, 0x00, 0x01, 0x26, 0x01, 0xAF.toByte(),
        )
        core.enqueueFrame(
            keyframe,
            1000L,
            MdConstants.CODEC_HEVC,
            2048,
            1328,
            flags = MdConstants.VIDEO_FLAG_KEYFRAME or MdConstants.VIDEO_FLAG_CONFIG,
            frameId = 1,
        )
        core.processQueueOnOwner()
        assertEquals(0, core.inFlightFrames)

        // Simulate 3 output buffers arriving together: earlier 2 must drop (render=false), latest renders (render=true).
        backend.renderedDecisions.clear()
        backend.pendingOutputs.addAll(listOf(2000L, 3000L, 4000L))
        clockNs += 2_000_000L
        assertTrue(core.drainOutputsOnOwner())
        assertEquals(listOf(2000L to false, 3000L to false, 4000L to true), backend.renderedDecisions)
        assertEquals(0, core.inFlightFrames)
        assertTrue(decodeLatencies.isNotEmpty())
    }

    @Test
    fun nonForcedIdrCooldownIs600msWhileForcedIdrFiresImmediately() {
        assertEquals(600_000_000L, VideoDecoderCore.IDR_REQUEST_COOLDOWN_NS)

        var clockNs = 1_000_000_000L
        var idrRequests = 0
        val backend = FakeBackend()
        val core = VideoDecoderCore(
            backend = backend,
            onDecodeLatencyUs = {},
            onVideoDimensionsChanged = { _, _ -> },
            onRequestKeyframe = { idrRequests++ },
            nanoTimeProvider = { clockNs },
        )

        val gen = core.surfaceGeneration.incrementAndGet()
        core.attachSurfaceOnOwner("fake-surface", gen, isValid = true)
        idrRequests = 0

        val keyframe = byteArrayOf(
            0x00, 0x00, 0x00, 0x01, 0x40, 0x01, 0x0C,
            0x00, 0x00, 0x00, 0x01, 0x42, 0x01, 0x01,
            0x00, 0x00, 0x00, 0x01, 0x44, 0x01, 0xC1.toByte(),
            0x00, 0x00, 0x00, 0x01, 0x26, 0x01, 0xAF.toByte(),
        )
        val pFrame = byteArrayOf(0x00, 0x00, 0x00, 0x01, 0x02, 0x01, 0x05)

        // Establish frameId = 1 via keyframe.
        core.enqueueFrame(keyframe, 1000L, MdConstants.CODEC_HEVC, 1664, 1072, MdConstants.VIDEO_FLAG_KEYFRAME or MdConstants.VIDEO_FLAG_CONFIG, frameId = 1)
        core.processQueueOnOwner()
        assertEquals(0, idrRequests)

        // First non-consecutive gap (1 -> 4) fires non-forced IDR immediately.
        core.enqueueFrame(pFrame, 2000L, MdConstants.CODEC_HEVC, 1664, 1072, flags = 0, frameId = 4)
        core.processQueueOnOwner()
        assertEquals(1, idrRequests)

        // Recover with keyframe (frameId = 5), then advance only 350ms (< 600ms) and trigger another gap.
        clockNs += 350_000_000L
        core.enqueueFrame(keyframe, 3000L, MdConstants.CODEC_HEVC, 1664, 1072, MdConstants.VIDEO_FLAG_KEYFRAME or MdConstants.VIDEO_FLAG_CONFIG, frameId = 5)
        core.processQueueOnOwner()
        core.enqueueFrame(pFrame, 4000L, MdConstants.CODEC_HEVC, 1664, 1072, flags = 0, frameId = 8)
        core.processQueueOnOwner()
        assertEquals(1, idrRequests)

        // Advance another 249ms (599ms total since first IDR): still suppressed.
        clockNs += 249_000_000L
        core.enqueueFrame(keyframe, 5000L, MdConstants.CODEC_HEVC, 1664, 1072, MdConstants.VIDEO_FLAG_KEYFRAME or MdConstants.VIDEO_FLAG_CONFIG, frameId = 9)
        core.processQueueOnOwner()
        core.enqueueFrame(pFrame, 6000L, MdConstants.CODEC_HEVC, 1664, 1072, flags = 0, frameId = 12)
        core.processQueueOnOwner()
        assertEquals(1, idrRequests)

        // Advance +1ms (exact 600ms elapsed): non-forced IDR fires now.
        clockNs += 1_000_000L
        core.enqueueFrame(keyframe, 7000L, MdConstants.CODEC_HEVC, 1664, 1072, MdConstants.VIDEO_FLAG_KEYFRAME or MdConstants.VIDEO_FLAG_CONFIG, frameId = 13)
        core.processQueueOnOwner()
        core.enqueueFrame(pFrame, 8000L, MdConstants.CODEC_HEVC, 1664, 1072, flags = 0, frameId = 16)
        core.processQueueOnOwner()
        assertEquals(2, idrRequests)

        // Forced recovery (TRY_LATER) fires immediately even 10ms after the prior IDR.
        clockNs += 10_000_000L
        backend.nextQueueResult = QueueInputResult.TRY_LATER
        core.enqueueFrame(keyframe, 9000L, MdConstants.CODEC_HEVC, 1664, 1072, MdConstants.VIDEO_FLAG_KEYFRAME or MdConstants.VIDEO_FLAG_CONFIG, frameId = 17)
        core.processQueueOnOwner()
        assertEquals(3, idrRequests)
    }
}
