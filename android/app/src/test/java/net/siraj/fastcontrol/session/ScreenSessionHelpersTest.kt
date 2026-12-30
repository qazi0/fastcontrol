package net.siraj.fastcontrol.session

import net.siraj.fastcontrol.bridge.MdConstants
import net.siraj.fastcontrol.bridge.NativeTelemetry
import net.siraj.fastcontrol.video.LowLatencyDecoder
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class ScreenSessionHelpersTest {
    @Test
    fun attemptTrackerInvalidatesOlderAttempts() {
        val tracker = SessionAttemptTracker()
        val first = tracker.begin()
        assertTrue(tracker.isCurrent(first))
        val second = tracker.begin()
        assertFalse(tracker.isCurrent(first))
        assertTrue(tracker.isCurrent(second))
        tracker.invalidate()
        assertFalse(tracker.isCurrent(second))
    }

    @Test
    fun keepScreenOnOwnerTracksIndependentReasons() {
        val transitions = ArrayList<Boolean>()
        val owner = KeepScreenOnOwner { transitions.add(it) }
        owner.setHeld("screen", true)
        owner.setHeld("voice_chat", true)
        assertTrue(owner.isHeld())
        assertEquals(listOf(true), transitions)

        owner.setHeld("screen", false)
        assertTrue(owner.isHeld())
        assertEquals(listOf(true), transitions)

        owner.setHeld("voice_chat", false)
        assertFalse(owner.isHeld())
        assertEquals(listOf(true, false), transitions)
    }

    @Test
    fun inputReleaseDispatcherReleasesAllHeldInputsOnce() {
        val dispatcher = InputReleaseDispatcher()
        dispatcher.recordMouseEvent(MdConstants.MOUSE_DOWN, MdConstants.BTN_LEFT)
        dispatcher.recordKeyEvent(0x38, true)
        dispatcher.recordKeyEvent(0x00, true)
        dispatcher.recordKeyEvent(0x00, false)
        assertTrue(dispatcher.hasHeldInputs())

        val releasedButtons = ArrayList<Int>()
        val releasedKeys = ArrayList<Int>()
        dispatcher.releaseAll(
            sendMouseUp = { releasedButtons.add(it) },
            sendKeyUp = { releasedKeys.add(it) },
        )
        assertEquals(listOf(MdConstants.BTN_LEFT), releasedButtons)
        assertEquals(listOf(0x38), releasedKeys)
        assertFalse(dispatcher.hasHeldInputs())
    }

    @Test
    fun stateRouterMapsStatesAndRecoveryFlags() {
        val router = SessionStateCallbackRouter()
        val opening = router.route(MdConstants.STATE_CONNECTED, NativeTelemetry(), firstFrameRendered = false)
        assertEquals(ScreenPhase.OPENING, opening.phase)
        assertTrue(opening.requestIdr)

        val live = router.route(MdConstants.STATE_CONNECTED, NativeTelemetry(), firstFrameRendered = true)
        assertEquals(ScreenPhase.LIVE, live.phase)
        assertFalse(live.requestIdr)

        val disconnected = router.route(MdConstants.STATE_DISCONNECTED, NativeTelemetry(), firstFrameRendered = true)
        assertEquals(ScreenPhase.RECONNECTING, disconnected.phase)
        assertTrue(disconnected.resetDecoder)
        assertTrue(disconnected.releaseHeldInputs)
    }

    @Test
    fun endpointBuilderPrioritizesLanThenLocalThenTailscaleAndDeduplicates() {
        val endpoints = ScreenEndpointBuilder.build(
            bootstrapEndpoints = listOf(
                ScreenEndpoint("100.67.66.88", 47910, MdConstants.PATH_TAILSCALE),
                ScreenEndpoint("m5-macbook-pro.local", 47910, MdConstants.PATH_LAN),
                ScreenEndpoint("192.168.1.101", 47910, MdConstants.PATH_LAN),
            ),
            serverUrls = listOf(
                "http://192.168.1.101:8787",
                "http://100.67.66.88:8787",
            ),
            discoveredLanHost = "192.168.1.101",
            udpPort = 47910,
        )
        assertEquals(3, endpoints.size)
        assertEquals("192.168.1.101", endpoints[0].host)
        assertEquals(MdConstants.PATH_LAN, endpoints[0].pathKind)
        assertEquals("100.67.66.88", endpoints[1].host)
        assertEquals(MdConstants.PATH_TAILSCALE, endpoints[1].pathKind)
        assertEquals("m5-macbook-pro.local", endpoints[2].host)
        assertEquals(MdConstants.PATH_LAN, endpoints[2].pathKind)
    }

    @Test
    fun streamProfilesSupportNative65MbpsAndHardwareDecoderBounds() {
        // Without explicit hardware cap, Crisp Text requests true Native (0, 0) @ 65 Mbps.
        val crispNative = ScreenSessionController.streamProfileFor(MdConstants.QUALITY_CRISP_TEXT, 120)
        assertEquals(Triple(0, 0, 65_000), crispNative)

        // With 4K / 8K hardware decoder VideoCapabilities, Crisp Text uses the exact hardware ceiling.
        val crisp4k = ScreenSessionController.streamProfileFor(MdConstants.QUALITY_CRISP_TEXT, 120, 4096, 2160)
        assertEquals(Triple(4096, 2160, 65_000), crisp4k)
        assertEquals(0, crisp4k.first % 16)
        assertEquals(0, crisp4k.second % 16)

        val crisp8k = ScreenSessionController.streamProfileFor(MdConstants.QUALITY_CRISP_TEXT, 120, 7680, 4320)
        assertEquals(Triple(7680, 4320, 65_000), crisp8k)

        // Balanced defaults to 2560x1600 @ 25 Mbps (clamped only if decoder upper bound is smaller).
        val balanced = ScreenSessionController.streamProfileFor(MdConstants.QUALITY_BALANCED, 60)
        assertEquals(Triple(2560, 1600, 25_000), balanced)
        assertEquals(0, balanced.first % 16)
        assertEquals(0, balanced.second % 16)

        val balancedSmallHw = ScreenSessionController.streamProfileFor(MdConstants.QUALITY_BALANCED, 60, 1920, 1080)
        assertEquals(Triple(1920, 1072, 25_000), balancedSmallHw)

        val lowBw = ScreenSessionController.streamProfileFor(MdConstants.QUALITY_LOW_BANDWIDTH, 30)
        assertEquals(Triple(1280, 800, 6_000), lowBw)
        assertEquals(0, lowBw.first % 16)
        assertEquals(0, lowBw.second % 16)

        // Dual-orientation Qualcomm 4K decoder reports 4096x4096 upper bounds with getSupportedHeightsFor(4096)=2160.
        val qti4k = LowLatencyDecoder.resolveSupportedDecoderUpperBound(
            rawMaxW = 4096,
            rawMaxH = 4096,
            isRawPairSupported = false,
            supportedMaxHeightForMaxW = 2160,
        )
        assertEquals(4096 to 2160, qti4k)

        val true8k = LowLatencyDecoder.resolveSupportedDecoderUpperBound(
            rawMaxW = 7680,
            rawMaxH = 4320,
            isRawPairSupported = true,
            supportedMaxHeightForMaxW = 4320,
        )
        assertEquals(7680 to 4320, true8k)
    }
}
