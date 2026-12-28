package net.siraj.fastcontrol.input

import android.view.KeyEvent
import android.view.MotionEvent
import net.siraj.fastcontrol.bridge.MdConstants
import net.siraj.fastcontrol.session.MouseMode
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class TrackpadAndKeysTest {
    private class FakeTimerScheduler : TouchTimerScheduler {
        val scheduled = ArrayList<Runnable>()
        override fun postDelayed(delayMs: Long, runnable: Runnable) {
            scheduled.add(runnable)
        }

        override fun removeCallbacks(runnable: Runnable) {
            scheduled.remove(runnable)
        }
    }

    @Test
    fun trackpadTapAndCancelTimersTeardownWorkCleanly() {
        val scheduler = FakeTimerScheduler()
        val events = ArrayList<Int>()
        val engine = TrackpadTouchEngine(
            density = 2f,
            callbacks = object : TouchInputCallbacks {
                override fun onMouseEvent(action: Int, button: Int, clickCount: Int, modifiers: Int, x: Int, y: Int) {
                    events.add(action)
                }

                override fun onScrollEvent(dxPx: Int, dyPx: Int, modifiers: Int, phase: Int) = Unit
                override fun onMacro(macroKind: Int) = Unit
                override fun onViewportTransformChanged(transform: ViewportTransform) = Unit
                override fun onDirectLoupeChanged(loupe: LoupeIndicator) = Unit
                override fun onHapticFeedback() = Unit
            },
            timerScheduler = scheduler,
        )
        engine.mouseMode = MouseMode.DIRECT
        engine.updateViewSize(1080, 2400)
        engine.updateVideoSize(1920, 1080)

        engine.onTouchEventData(
            TouchEventData(
                actionMasked = MotionEvent.ACTION_DOWN,
                actionIndex = 0,
                eventTimeMs = 100L,
                pointers = listOf(TouchPointer(0, 500f, 900f)),
            ),
        )
        assertEquals(1, scheduler.scheduled.size)

        // Cancelling timers during overlay close removes pending long-press runnable cleanly.
        engine.cancelTimers()
        assertTrue(scheduler.scheduled.isEmpty())

        // Fresh trackpad tap produces down+up at cursor.
        engine.mouseMode = MouseMode.TRACKPAD
        engine.onTouchEventData(
            TouchEventData(
                actionMasked = MotionEvent.ACTION_DOWN,
                actionIndex = 0,
                eventTimeMs = 500L,
                pointers = listOf(TouchPointer(0, 500f, 900f)),
            ),
        )
        engine.onTouchEventData(
            TouchEventData(
                actionMasked = MotionEvent.ACTION_UP,
                actionIndex = 0,
                eventTimeMs = 560L,
                pointers = listOf(TouchPointer(0, 502f, 901f)),
            ),
        )
        assertEquals(listOf(MdConstants.MOUSE_DOWN_AT_CURSOR, MdConstants.MOUSE_UP_AT_CURSOR), events)
    }

    @Test
    fun macKeyMapMapsCommonKeysAndModifiers() {
        assertEquals(MacKeyMap.KVK_RETURN, MacKeyMap.androidKeyCodeToMac(KeyEvent.KEYCODE_ENTER))
        assertEquals(MacKeyMap.KVK_ESCAPE, MacKeyMap.androidKeyCodeToMac(KeyEvent.KEYCODE_ESCAPE))
        assertEquals(MacKeyMap.KVK_ANSI_C, MacKeyMap.androidKeyCodeToMac(KeyEvent.KEYCODE_C))
        val mods = MacKeyMap.androidMetaToModifiers(KeyEvent.META_CTRL_ON or KeyEvent.META_SHIFT_ON)
        assertTrue((mods and MdConstants.MOD_CTRL) != 0)
        assertTrue((mods and MdConstants.MOD_SHIFT) != 0)
        assertFalse((mods and MdConstants.MOD_CMD) != 0)
        assertEquals(MacKeyMap.KVK_ANSI_A to MdConstants.MOD_SHIFT, MacKeyMap.charToMacKey('A'))
    }
}
