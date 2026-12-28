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
            queuedCount++
            return QueueInputResult.QUEUED
        }

        override fun drainLatest(
            allowRender: () -> Boolean,
            onRenderedPts: (Long) -> Unit,
            onFormatSizeChanged: (Int, Int) -> Unit,
            firstDequeueTimeoutUs: Long,
        ): DrainResult {
            if (allowRender()) {
                onRenderedPts(1000L)
            }
            return DrainResult.OK
        }

        override fun release() {
            isConfigured = false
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
}
