package net.siraj.fastcontrol.host

import android.view.KeyEvent
import net.siraj.fastcontrol.bridge.MdConstants
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Test

class MacKeycodeToAndroidTest {

    @Test
    fun mapsLettersAndTopRowAndNumpadDigitsForPinUnlock() {
        val a = MacKeycodeToAndroid.map(0x00, 0)
        assertEquals(KeyEvent.KEYCODE_A, a?.keyCode)
        assertEquals(0, a?.metaState)

        val shiftZ = MacKeycodeToAndroid.map(0x06, MdConstants.MOD_SHIFT)
        assertEquals(KeyEvent.KEYCODE_Z, shiftZ?.keyCode)
        assertEquals(KeyEvent.META_SHIFT_ON or KeyEvent.META_SHIFT_LEFT_ON, shiftZ?.metaState)

        // Top row digits 0..9
        val topDigits = mapOf(
            0x1D to KeyEvent.KEYCODE_0,
            0x12 to KeyEvent.KEYCODE_1,
            0x13 to KeyEvent.KEYCODE_2,
            0x14 to KeyEvent.KEYCODE_3,
            0x15 to KeyEvent.KEYCODE_4,
            0x17 to KeyEvent.KEYCODE_5,
            0x16 to KeyEvent.KEYCODE_6,
            0x1A to KeyEvent.KEYCODE_7,
            0x1C to KeyEvent.KEYCODE_8,
            0x19 to KeyEvent.KEYCODE_9,
        )
        for ((kVK, expected) in topDigits) {
            assertEquals("Top digit 0x${kVK.toString(16)}", expected, MacKeycodeToAndroid.map(kVK, 0)?.keyCode)
        }

        // Numpad digits map cleanly to standard Android digits for lockscreen PIN entry.
        assertEquals(KeyEvent.KEYCODE_0, MacKeycodeToAndroid.map(0x52, 0)?.keyCode)
        assertEquals(KeyEvent.KEYCODE_5, MacKeycodeToAndroid.map(0x57, 0)?.keyCode)
        assertEquals(KeyEvent.KEYCODE_9, MacKeycodeToAndroid.map(0x5C, 0)?.keyCode)
    }

    @Test
    fun mapsEscapeEnterBackspaceArrowsAndCtrlShortcuts() {
        // Unmodified Escape -> Android BACK; modified Escape -> ESCAPE
        assertEquals(KeyEvent.KEYCODE_BACK, MacKeycodeToAndroid.map(0x35, 0)?.keyCode)
        assertEquals(KeyEvent.KEYCODE_ESCAPE, MacKeycodeToAndroid.map(0x35, MdConstants.MOD_CTRL)?.keyCode)

        assertEquals(KeyEvent.KEYCODE_ENTER, MacKeycodeToAndroid.map(0x24, 0)?.keyCode)
        assertEquals(KeyEvent.KEYCODE_ENTER, MacKeycodeToAndroid.map(0x4C, 0)?.keyCode)
        assertEquals(KeyEvent.KEYCODE_DEL, MacKeycodeToAndroid.map(0x33, 0)?.keyCode)
        assertEquals(KeyEvent.KEYCODE_FORWARD_DEL, MacKeycodeToAndroid.map(0x75, 0)?.keyCode)
        assertEquals(KeyEvent.KEYCODE_DPAD_LEFT, MacKeycodeToAndroid.map(0x7B, 0)?.keyCode)
        assertEquals(KeyEvent.KEYCODE_DPAD_RIGHT, MacKeycodeToAndroid.map(0x7C, 0)?.keyCode)
        assertEquals(KeyEvent.KEYCODE_DPAD_DOWN, MacKeycodeToAndroid.map(0x7D, 0)?.keyCode)
        assertEquals(KeyEvent.KEYCODE_DPAD_UP, MacKeycodeToAndroid.map(0x7E, 0)?.keyCode)

        // Ctrl+C / Ctrl+V / Ctrl+A
        val ctrlC = MacKeycodeToAndroid.map(0x08, MdConstants.MOD_CTRL)
        assertNotNull(ctrlC)
        assertEquals(KeyEvent.KEYCODE_C, ctrlC!!.keyCode)
        assertEquals(KeyEvent.META_CTRL_ON or KeyEvent.META_CTRL_LEFT_ON, ctrlC.metaState)

        val ctrlV = MacKeycodeToAndroid.map(0x09, MdConstants.MOD_CTRL)
        assertEquals(KeyEvent.KEYCODE_V, ctrlV?.keyCode)
        assertEquals(KeyEvent.META_CTRL_ON or KeyEvent.META_CTRL_LEFT_ON, ctrlV?.metaState)

        // Unknown keycode returns null cleanly.
        assertNull(MacKeycodeToAndroid.map(0xFFFF, 0))
    }
}
