package net.siraj.fastcontrol.session

import net.siraj.fastcontrol.ui.modifierTrayLabels
import org.json.JSONArray
import org.json.JSONObject
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertTrue
import org.junit.Test

class HostCapabilitiesTest {

    @Test
    fun overlayStateDefaultsAreSafe() {
        val state = ScreenOverlayState()
        assertEquals("darwin", state.hostPlatform)
        assertFalse(state.freefallAvailable)
        assertFalse(state.hostSpeechAvailable)
        assertEquals("Freefall Is Unavailable On This Computer", ScreenSessionController.FREEFALL_UNAVAILABLE_NOTICE)
    }

    @Test
    fun bootstrapParsingObeysCapabilitiesAndHandlesLegacyFallback() {
        val winJson = JSONObject()
            .put("available", true)
            .put("platform", "windows")
            .put(
                "capabilities",
                JSONObject()
                    .put("freefall", false)
                    .put("speech", false)
                    .put("voice", false)
                    .put("clipboard", true),
            )
        val winCaps = HostCapabilities.fromBootstrapJson(winJson)
        assertEquals("windows", winCaps.platform)
        assertTrue(winCaps.isWindows)
        assertFalse(winCaps.freefallAvailable)
        assertFalse(winCaps.speechAvailable)
        assertFalse(winCaps.voiceAvailable)
        assertTrue(winCaps.clipboardAvailable)

        // When capabilities.freefall is explicitly false on macOS, strictly obey it.
        val macDisabledJson = JSONObject()
            .put("available", true)
            .put("platform", "darwin")
            .put(
                "capabilities",
                JSONObject()
                    .put("freefall", false)
                    .put("speech", true)
                    .put("voice", true)
                    .put("clipboard", true),
            )
        val macDisabled = HostCapabilities.fromBootstrapJson(macDisabledJson)
        assertEquals("darwin", macDisabled.platform)
        assertFalse(macDisabled.freefallAvailable)
        assertTrue(macDisabled.speechAvailable)

        // Older macOS relay omitting capabilities falls back to (platform == "darwin").
        val legacyMac = HostCapabilities.fromBootstrapJson(JSONObject().put("available", true))
        assertEquals("darwin", legacyMac.platform)
        assertTrue(legacyMac.freefallAvailable)
        assertTrue(legacyMac.speechAvailable)

        // Non-darwin host omitting capabilities never enables Freefall.
        val legacyWin = HostCapabilities.fromBootstrapJson(
            JSONObject().put("available", true).put("platform", "windows"),
        )
        assertEquals("windows", legacyWin.platform)
        assertFalse(legacyWin.freefallAvailable)
        assertFalse(legacyWin.speechAvailable)
    }

    @Test
    fun controlPanelParsingHandlesArraySpeechAndDivergence() {
        val winPanel = JSONObject()
            .put("platform", "windows")
            .put(
                "capabilities",
                JSONObject()
                    .put("freefall", false)
                    .put("voice", false)
                    .put("clipboard", true)
                    .put("speech", JSONArray()),
            )
            .put("speech", JSONObject().put("available", false))
            .put("freefall", JSONObject().put("available", false))
        val parsedWin = HostCapabilities.fromControlPanelJson(winPanel)
        assertEquals("windows", parsedWin.platform)
        assertFalse(parsedWin.freefallAvailable)
        assertFalse(parsedWin.speechAvailable)

        // Divergent capabilities.freefall=true + freefall.available=false stays strictly false.
        val divergent = JSONObject()
            .put("platform", "darwin")
            .put("capabilities", JSONObject().put("freefall", true))
            .put("freefall", JSONObject().put("available", false))
            .put("speech", JSONObject().put("available", true))
        val parsedDiv = HostCapabilities.fromControlPanelJson(divergent)
        assertFalse(parsedDiv.freefallAvailable)
        assertTrue(parsedDiv.speechAvailable)
    }

    @Test
    fun cacheRoundTripPreservesHostCapabilities() {
        val original = HostCapabilities(
            platform = "windows",
            freefallAvailable = false,
            speechAvailable = false,
            voiceAvailable = false,
            clipboardAvailable = true,
        )
        val restored = HostCapabilities.fromCacheJson(original.toJson())
        assertNotNull(restored)
        assertEquals(original, restored)
    }

    @Test
    fun dictationEngineAutoSelectsAndroidWhenHostSpeechUnavailable() {
        assertEquals(
            DictationEngine.ANDROID,
            HostCapabilities.resolveDictationEngine(DictationEngine.PARAKEET, "windows", false),
        )
        assertEquals(
            DictationEngine.ANDROID,
            HostCapabilities.resolveDictationEngine(DictationEngine.WHISPER, "windows", false),
        )
        assertEquals(
            DictationEngine.WHISPER,
            HostCapabilities.resolveDictationEngine(DictationEngine.PARAKEET, "windows", true),
        )
        assertEquals(
            DictationEngine.PARAKEET,
            HostCapabilities.resolveDictationEngine(DictationEngine.PARAKEET, "darwin", true),
        )
        assertEquals(
            DictationEngine.ANDROID,
            HostCapabilities.resolveDictationEngine(DictationEngine.PARAKEET, "darwin", false),
        )
    }

    @Test
    fun modifierTrayUsesWindowsLabelsOnWindows() {
        assertEquals(listOf("Ctrl", "Win", "Alt", "Shift"), modifierTrayLabels("windows"))
        assertEquals(listOf("Command", "Control", "Option", "Shift"), modifierTrayLabels("darwin"))
    }
}
