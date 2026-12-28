package net.siraj.fastcontrol.session

import net.siraj.fastcontrol.bridge.MdConstants
import net.siraj.fastcontrol.bridge.NativeTelemetry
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
    fun streamProfilesMatchLightDesk16AlignedParity() {
        val crisp = ScreenSessionController.streamProfileFor(MdConstants.QUALITY_CRISP_TEXT, 120)
        assertEquals(Triple(2048, 1328, 25_000), crisp)
        assertEquals(0, crisp.first % 16)
        assertEquals(0, crisp.second % 16)

        val balanced = ScreenSessionController.streamProfileFor(MdConstants.QUALITY_BALANCED, 60)
        assertEquals(Triple(1664, 1072, 14_000), balanced)
        assertEquals(0, balanced.first % 16)
        assertEquals(0, balanced.second % 16)

        val lowBw = ScreenSessionController.streamProfileFor(MdConstants.QUALITY_LOW_BANDWIDTH, 30)
        assertEquals(Triple(1280, 800, 6_000), lowBw)
        assertEquals(0, lowBw.first % 16)
        assertEquals(0, lowBw.second % 16)
    }
}
