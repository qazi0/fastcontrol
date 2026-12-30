package net.siraj.fastcontrol.ui

import android.view.MotionEvent
import net.siraj.fastcontrol.bridge.MdConstants
import net.siraj.fastcontrol.input.LoupeIndicator
import net.siraj.fastcontrol.input.MacKeyMap
import net.siraj.fastcontrol.input.TouchEventData
import net.siraj.fastcontrol.input.TouchInputCallbacks
import net.siraj.fastcontrol.input.TouchPointer
import net.siraj.fastcontrol.input.TouchTimerScheduler
import net.siraj.fastcontrol.input.TrackpadTouchEngine
import net.siraj.fastcontrol.input.VideoCoordinateMapper
import net.siraj.fastcontrol.input.ViewportTransform
import net.siraj.fastcontrol.session.DictationPhase
import net.siraj.fastcontrol.session.ScreenOverlayState
import net.siraj.fastcontrol.voice.DictationToggleAction
import net.siraj.fastcontrol.voice.MacDictationState
import net.siraj.fastcontrol.voice.nextDictationActionOnToggle
import net.siraj.fastcontrol.voice.resolveDictationPhase
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class LiveScreenFixesTest {

    @Test
    fun portraitLayoutStacksKeysTrayAndKeyboardCleanlyAboveIme() {
        // 390x844 phone portrait with IME (300dp) + Keys tray open
        val portraitBoth = decideLiveScreenChrome(
            totalHeightDp = 844f,
            imeHeightDp = 300f,
            keysRequested = true,
            bottomBarExpanded = true,
            keyboardOpen = true,
        )
        assertTrue(portraitBoth.canStackKeysWithIme)
        assertTrue(portraitBoth.showKeysTray)
        assertTrue(portraitBoth.dockInColumn)

        // Compact 360x720 portrait still fits Keys + IME cleanly above a >= 140dp viewport
        val compactBoth = decideLiveScreenChrome(
            totalHeightDp = 720f,
            imeHeightDp = 260f,
            keysRequested = true,
            bottomBarExpanded = true,
            keyboardOpen = true,
        )
        assertTrue(compactBoth.canStackKeysWithIme)
        assertTrue(compactBoth.showKeysTray)
        assertTrue(compactBoth.dockInColumn)
    }

    @Test
    fun landscapeLayoutProtectsViewportHeightWhenImeIsOpen() {
        // 844x390 landscape phone: IME open suppresses 4-row Keys tray so video never clips to 0dp
        val landscapeIme = decideLiveScreenChrome(
            totalHeightDp = 390f,
            imeHeightDp = 190f,
            keysRequested = true,
            bottomBarExpanded = true,
            keyboardOpen = true,
        )
        assertFalse(landscapeIme.canStackKeysWithIme)
        assertFalse(landscapeIme.showKeysTray)
        assertTrue(landscapeIme.dockInColumn)

        // Landscape with IME closed lets Keys tray open cleanly below the viewport
        val landscapeKeysOnly = decideLiveScreenChrome(
            totalHeightDp = 390f,
            imeHeightDp = 0f,
            keysRequested = true,
            bottomBarExpanded = true,
            keyboardOpen = false,
        )
        assertTrue(landscapeKeysOnly.showKeysTray)
        assertTrue(landscapeKeysOnly.dockInColumn)

        // Collapsed bottom bar with no IME or Keys releases full edge-to-edge height
        val collapsed = decideLiveScreenChrome(
            totalHeightDp = 390f,
            imeHeightDp = 0f,
            keysRequested = false,
            bottomBarExpanded = false,
            keyboardOpen = false,
        )
        assertFalse(collapsed.showKeysTray)
        assertFalse(collapsed.dockInColumn)
    }

    @Test
    fun zoomedViewportResizePansCursorIntoVisibleRegionAboveKeyboard() {
        var latestTransform = ViewportTransform()
        val engine = TrackpadTouchEngine(
            density = 3f,
            callbacks = object : TouchInputCallbacks {
                override fun onMouseEvent(action: Int, button: Int, clickCount: Int, modifiers: Int, x: Int, y: Int) = Unit
                override fun onScrollEvent(dxPx: Int, dyPx: Int, modifiers: Int, phase: Int) = Unit
                override fun onMacro(macroKind: Int) = Unit
                override fun onViewportTransformChanged(transform: ViewportTransform) {
                    latestTransform = transform
                }
                override fun onDirectLoupeChanged(loupe: LoupeIndicator) = Unit
                override fun onHapticFeedback() = Unit
            },
            timerScheduler = object : TouchTimerScheduler {
                override fun postDelayed(delayMs: Long, runnable: Runnable) = Unit
                override fun removeCallbacks(runnable: Runnable) = Unit
            },
        )

        engine.updateViewSize(1080, 2400)
        engine.updateVideoSize(1920, 1200)

        // Pinch-zoom in (~2.5x)
        engine.onTouchEventData(
            TouchEventData(
                MotionEvent.ACTION_DOWN,
                0,
                100L,
                listOf(TouchPointer(0, 440f, 1200f)),
            ),
        )
        engine.onTouchEventData(
            TouchEventData(
                MotionEvent.ACTION_POINTER_DOWN,
                1,
                110L,
                listOf(TouchPointer(0, 440f, 1200f), TouchPointer(1, 640f, 1200f)),
            ),
        )
        engine.onTouchEventData(
            TouchEventData(
                MotionEvent.ACTION_MOVE,
                0,
                130L,
                listOf(TouchPointer(0, 290f, 1200f), TouchPointer(1, 790f, 1200f)),
            ),
        )
        engine.onTouchEventData(
            TouchEventData(
                MotionEvent.ACTION_UP,
                0,
                150L,
                listOf(TouchPointer(0, 290f, 1200f)),
            ),
        )
        assertTrue(latestTransform.scale > 2.0f)

        // Simulate IME + bottom dock opening: viewport height shrinks from 2400px to 1080px.
        val shrunkHeight = 1080
        engine.updateViewSize(1080, shrunkHeight)
        val cursorNormX = 0.5f
        val cursorNormY = 0.92f
        engine.followCursorIfZoomed(cursorNormX, cursorNormY)

        val video = VideoCoordinateMapper.computeLetterboxRect(1080f, shrunkHeight.toFloat(), 1920, 1200)
        val uy = video.top + cursorNormY * video.height
        val cy = shrunkHeight * 0.5f
        val sy = (uy - cy) * latestTransform.scale + cy + latestTransform.panY

        assertTrue("Expected cursor screen Y ($sy) to remain inside shrunk viewport [0, $shrunkHeight]", sy in 0f..shrunkHeight.toFloat())
    }

    @Test
    fun dictationThreeStateLifecycleBlocksDoubleTapsWhileTranscribing() {
        assertEquals(DictationPhase.IDLE, ScreenOverlayState().dictationPhase)
        assertFalse(ScreenOverlayState().dictating)

        assertEquals(DictationPhase.IDLE, resolveDictationPhase(isRecording = false, isTranscribing = false))
        assertEquals(DictationPhase.RECORDING, resolveDictationPhase(isRecording = true, isTranscribing = false))
        assertEquals(DictationPhase.TRANSCRIBING, resolveDictationPhase(isRecording = false, isTranscribing = true))
        // Recording takes precedence if ever transiently both true.
        assertEquals(DictationPhase.RECORDING, resolveDictationPhase(isRecording = true, isTranscribing = true))

        assertEquals(DictationPhase.IDLE, MacDictationState().phase)
        assertEquals(DictationPhase.RECORDING, MacDictationState(isRecording = true).phase)
        assertEquals(DictationPhase.TRANSCRIBING, MacDictationState(isTranscribing = true).phase)

        assertEquals(DictationToggleAction.START, nextDictationActionOnToggle(DictationPhase.IDLE))
        assertEquals(DictationToggleAction.STOP_TO_TRANSCRIBING, nextDictationActionOnToggle(DictationPhase.RECORDING))
        assertEquals(DictationToggleAction.IGNORE, nextDictationActionOnToggle(DictationPhase.TRANSCRIBING))
    }

    @Test
    fun selectAllShortcutMatchesCmdAOnMacAndCtrlAOnWindows() {
        val macSelectAll = selectAllChordSpec("darwin")
        assertEquals("Select All", macSelectAll.name)
        assertEquals(MacKeyMap.KVK_ANSI_A, macSelectAll.keyCode)
        assertEquals(MdConstants.MOD_CMD, macSelectAll.modifiers)

        val winSelectAll = selectAllChordSpec("windows")
        assertEquals("Select All", winSelectAll.name)
        assertEquals(MacKeyMap.KVK_ANSI_A, winSelectAll.keyCode)
        assertEquals(MdConstants.MOD_CTRL, winSelectAll.modifiers)
    }
}
