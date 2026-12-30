package net.siraj.fastcontrol.host

import android.view.KeyEvent
import net.siraj.fastcontrol.bridge.MdConstants
import net.siraj.fastcontrol.input.MacKeyMap

internal data class AndroidMappedKey(
    val keyCode: Int,
    val metaState: Int,
)

/**
 * Translates incoming FastControl UDP MD_CTRL_INPUT_KEY (macOS kVK_* virtual keycodes +
 * MdConstants.MOD_* bitmask) to Android KeyEvent keycodes and meta states.
 *
 * Unmodified Escape maps to KEYCODE_BACK for natural Mac-to-Android navigation; numpad and
 * top-row digits map cleanly for lockscreen PIN entry; Ctrl+C/V/A/X/Z map via META_CTRL_ON.
 */
internal object MacKeycodeToAndroid {
    private const val KVK_KEYPAD_DECIMAL = 0x41
    private const val KVK_KEYPAD_MULTIPLY = 0x43
    private const val KVK_KEYPAD_PLUS = 0x45
    private const val KVK_KEYPAD_DIVIDE = 0x4B
    private const val KVK_KEYPAD_ENTER = 0x4C
    private const val KVK_KEYPAD_MINUS = 0x4E
    private const val KVK_KEYPAD_EQUALS = 0x51
    private const val KVK_KEYPAD_0 = 0x52
    private const val KVK_KEYPAD_1 = 0x53
    private const val KVK_KEYPAD_2 = 0x54
    private const val KVK_KEYPAD_3 = 0x55
    private const val KVK_KEYPAD_4 = 0x56
    private const val KVK_KEYPAD_5 = 0x57
    private const val KVK_KEYPAD_6 = 0x58
    private const val KVK_KEYPAD_7 = 0x59
    private const val KVK_KEYPAD_8 = 0x5B
    private const val KVK_KEYPAD_9 = 0x5C

    private const val KVK_RIGHT_COMMAND = 0x36
    private const val KVK_RIGHT_SHIFT = 0x3C
    private const val KVK_RIGHT_OPTION = 0x3D
    private const val KVK_RIGHT_CONTROL = 0x3E

    fun map(macKeycode: Int, modifiers: Int): AndroidMappedKey? {
        val androidCode = mapKeycode(macKeycode, modifiers) ?: return null
        val meta = mapModifiers(modifiers)
        return AndroidMappedKey(keyCode = androidCode, metaState = meta)
    }

    fun mapModifiers(modifiers: Int): Int {
        var meta = 0
        if ((modifiers and MdConstants.MOD_SHIFT) != 0) {
            meta = meta or KeyEvent.META_SHIFT_ON or KeyEvent.META_SHIFT_LEFT_ON
        }
        if ((modifiers and MdConstants.MOD_CTRL) != 0) {
            meta = meta or KeyEvent.META_CTRL_ON or KeyEvent.META_CTRL_LEFT_ON
        }
        if ((modifiers and MdConstants.MOD_OPT) != 0) {
            meta = meta or KeyEvent.META_ALT_ON or KeyEvent.META_ALT_LEFT_ON
        }
        if ((modifiers and MdConstants.MOD_CMD) != 0) {
            meta = meta or KeyEvent.META_META_ON or KeyEvent.META_META_LEFT_ON
        }
        return meta
    }

    fun mapKeycode(macKeycode: Int, modifiers: Int = 0): Int? = when (macKeycode) {
        MacKeyMap.KVK_ANSI_A -> KeyEvent.KEYCODE_A
        MacKeyMap.KVK_ANSI_B -> KeyEvent.KEYCODE_B
        MacKeyMap.KVK_ANSI_C -> KeyEvent.KEYCODE_C
        MacKeyMap.KVK_ANSI_D -> KeyEvent.KEYCODE_D
        MacKeyMap.KVK_ANSI_E -> KeyEvent.KEYCODE_E
        MacKeyMap.KVK_ANSI_F -> KeyEvent.KEYCODE_F
        MacKeyMap.KVK_ANSI_G -> KeyEvent.KEYCODE_G
        MacKeyMap.KVK_ANSI_H -> KeyEvent.KEYCODE_H
        MacKeyMap.KVK_ANSI_I -> KeyEvent.KEYCODE_I
        MacKeyMap.KVK_ANSI_J -> KeyEvent.KEYCODE_J
        MacKeyMap.KVK_ANSI_K -> KeyEvent.KEYCODE_K
        MacKeyMap.KVK_ANSI_L -> KeyEvent.KEYCODE_L
        MacKeyMap.KVK_ANSI_M -> KeyEvent.KEYCODE_M
        MacKeyMap.KVK_ANSI_N -> KeyEvent.KEYCODE_N
        MacKeyMap.KVK_ANSI_O -> KeyEvent.KEYCODE_O
        MacKeyMap.KVK_ANSI_P -> KeyEvent.KEYCODE_P
        MacKeyMap.KVK_ANSI_Q -> KeyEvent.KEYCODE_Q
        MacKeyMap.KVK_ANSI_R -> KeyEvent.KEYCODE_R
        MacKeyMap.KVK_ANSI_S -> KeyEvent.KEYCODE_S
        MacKeyMap.KVK_ANSI_T -> KeyEvent.KEYCODE_T
        MacKeyMap.KVK_ANSI_U -> KeyEvent.KEYCODE_U
        MacKeyMap.KVK_ANSI_V -> KeyEvent.KEYCODE_V
        MacKeyMap.KVK_ANSI_W -> KeyEvent.KEYCODE_W
        MacKeyMap.KVK_ANSI_X -> KeyEvent.KEYCODE_X
        MacKeyMap.KVK_ANSI_Y -> KeyEvent.KEYCODE_Y
        MacKeyMap.KVK_ANSI_Z -> KeyEvent.KEYCODE_Z

        MacKeyMap.KVK_ANSI_0, KVK_KEYPAD_0 -> KeyEvent.KEYCODE_0
        MacKeyMap.KVK_ANSI_1, KVK_KEYPAD_1 -> KeyEvent.KEYCODE_1
        MacKeyMap.KVK_ANSI_2, KVK_KEYPAD_2 -> KeyEvent.KEYCODE_2
        MacKeyMap.KVK_ANSI_3, KVK_KEYPAD_3 -> KeyEvent.KEYCODE_3
        MacKeyMap.KVK_ANSI_4, KVK_KEYPAD_4 -> KeyEvent.KEYCODE_4
        MacKeyMap.KVK_ANSI_5, KVK_KEYPAD_5 -> KeyEvent.KEYCODE_5
        MacKeyMap.KVK_ANSI_6, KVK_KEYPAD_6 -> KeyEvent.KEYCODE_6
        MacKeyMap.KVK_ANSI_7, KVK_KEYPAD_7 -> KeyEvent.KEYCODE_7
        MacKeyMap.KVK_ANSI_8, KVK_KEYPAD_8 -> KeyEvent.KEYCODE_8
        MacKeyMap.KVK_ANSI_9, KVK_KEYPAD_9 -> KeyEvent.KEYCODE_9

        MacKeyMap.KVK_RETURN, KVK_KEYPAD_ENTER -> KeyEvent.KEYCODE_ENTER
        MacKeyMap.KVK_TAB -> KeyEvent.KEYCODE_TAB
        MacKeyMap.KVK_SPACE -> KeyEvent.KEYCODE_SPACE
        MacKeyMap.KVK_DELETE -> KeyEvent.KEYCODE_DEL
        MacKeyMap.KVK_FORWARD_DELETE -> KeyEvent.KEYCODE_FORWARD_DEL
        MacKeyMap.KVK_ESCAPE -> if (modifiers == 0) KeyEvent.KEYCODE_BACK else KeyEvent.KEYCODE_ESCAPE

        MacKeyMap.KVK_ANSI_MINUS -> KeyEvent.KEYCODE_MINUS
        MacKeyMap.KVK_ANSI_EQUAL, KVK_KEYPAD_EQUALS -> KeyEvent.KEYCODE_EQUALS
        MacKeyMap.KVK_ANSI_LEFT_BRACKET -> KeyEvent.KEYCODE_LEFT_BRACKET
        MacKeyMap.KVK_ANSI_RIGHT_BRACKET -> KeyEvent.KEYCODE_RIGHT_BRACKET
        MacKeyMap.KVK_ANSI_BACKSLASH -> KeyEvent.KEYCODE_BACKSLASH
        MacKeyMap.KVK_ANSI_SEMICOLON -> KeyEvent.KEYCODE_SEMICOLON
        MacKeyMap.KVK_ANSI_QUOTE -> KeyEvent.KEYCODE_APOSTROPHE
        MacKeyMap.KVK_ANSI_GRAVE -> KeyEvent.KEYCODE_GRAVE
        MacKeyMap.KVK_ANSI_COMMA -> KeyEvent.KEYCODE_COMMA
        MacKeyMap.KVK_ANSI_PERIOD, KVK_KEYPAD_DECIMAL -> KeyEvent.KEYCODE_PERIOD
        MacKeyMap.KVK_ANSI_SLASH -> KeyEvent.KEYCODE_SLASH

        KVK_KEYPAD_MULTIPLY -> KeyEvent.KEYCODE_NUMPAD_MULTIPLY
        KVK_KEYPAD_PLUS -> KeyEvent.KEYCODE_NUMPAD_ADD
        KVK_KEYPAD_MINUS -> KeyEvent.KEYCODE_NUMPAD_SUBTRACT
        KVK_KEYPAD_DIVIDE -> KeyEvent.KEYCODE_NUMPAD_DIVIDE

        MacKeyMap.KVK_LEFT_ARROW -> KeyEvent.KEYCODE_DPAD_LEFT
        MacKeyMap.KVK_RIGHT_ARROW -> KeyEvent.KEYCODE_DPAD_RIGHT
        MacKeyMap.KVK_UP_ARROW -> KeyEvent.KEYCODE_DPAD_UP
        MacKeyMap.KVK_DOWN_ARROW -> KeyEvent.KEYCODE_DPAD_DOWN
        MacKeyMap.KVK_HOME -> KeyEvent.KEYCODE_MOVE_HOME
        MacKeyMap.KVK_END -> KeyEvent.KEYCODE_MOVE_END
        MacKeyMap.KVK_PAGE_UP -> KeyEvent.KEYCODE_PAGE_UP
        MacKeyMap.KVK_PAGE_DOWN -> KeyEvent.KEYCODE_PAGE_DOWN

        MacKeyMap.KVK_F1 -> KeyEvent.KEYCODE_F1
        MacKeyMap.KVK_F2 -> KeyEvent.KEYCODE_F2
        MacKeyMap.KVK_F3 -> KeyEvent.KEYCODE_F3
        MacKeyMap.KVK_F4 -> KeyEvent.KEYCODE_F4
        MacKeyMap.KVK_F5 -> KeyEvent.KEYCODE_F5
        MacKeyMap.KVK_F6 -> KeyEvent.KEYCODE_F6
        MacKeyMap.KVK_F7 -> KeyEvent.KEYCODE_F7
        MacKeyMap.KVK_F8 -> KeyEvent.KEYCODE_F8
        MacKeyMap.KVK_F9 -> KeyEvent.KEYCODE_F9
        MacKeyMap.KVK_F10 -> KeyEvent.KEYCODE_F10
        MacKeyMap.KVK_F11 -> KeyEvent.KEYCODE_F11
        MacKeyMap.KVK_F12 -> KeyEvent.KEYCODE_F12

        MacKeyMap.KVK_COMMAND -> KeyEvent.KEYCODE_META_LEFT
        KVK_RIGHT_COMMAND -> KeyEvent.KEYCODE_META_RIGHT
        MacKeyMap.KVK_SHIFT -> KeyEvent.KEYCODE_SHIFT_LEFT
        KVK_RIGHT_SHIFT -> KeyEvent.KEYCODE_SHIFT_RIGHT
        MacKeyMap.KVK_OPTION -> KeyEvent.KEYCODE_ALT_LEFT
        KVK_RIGHT_OPTION -> KeyEvent.KEYCODE_ALT_RIGHT
        MacKeyMap.KVK_CONTROL -> KeyEvent.KEYCODE_CTRL_LEFT
        KVK_RIGHT_CONTROL -> KeyEvent.KEYCODE_CTRL_RIGHT
        else -> null
    }
}
