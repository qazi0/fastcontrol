package net.siraj.fastcontrol.input

import android.view.KeyEvent
import net.siraj.fastcontrol.bridge.MdConstants

/**
 * Maps Android physical/IME KeyEvents and common shortcuts to macOS virtual kVK_* keycodes
 * and FastControl screen modifier bitmasks.
 */
object MacKeyMap {
    const val KVK_ANSI_A = 0x00
    const val KVK_ANSI_S = 0x01
    const val KVK_ANSI_D = 0x02
    const val KVK_ANSI_F = 0x03
    const val KVK_ANSI_H = 0x04
    const val KVK_ANSI_G = 0x05
    const val KVK_ANSI_Z = 0x06
    const val KVK_ANSI_X = 0x07
    const val KVK_ANSI_C = 0x08
    const val KVK_ANSI_V = 0x09
    const val KVK_ANSI_B = 0x0B
    const val KVK_ANSI_Q = 0x0C
    const val KVK_ANSI_W = 0x0D
    const val KVK_ANSI_E = 0x0E
    const val KVK_ANSI_R = 0x0F
    const val KVK_ANSI_Y = 0x10
    const val KVK_ANSI_T = 0x11
    const val KVK_ANSI_1 = 0x12
    const val KVK_ANSI_2 = 0x13
    const val KVK_ANSI_3 = 0x14
    const val KVK_ANSI_4 = 0x15
    const val KVK_ANSI_6 = 0x16
    const val KVK_ANSI_5 = 0x17
    const val KVK_ANSI_EQUAL = 0x18
    const val KVK_ANSI_9 = 0x19
    const val KVK_ANSI_7 = 0x1A
    const val KVK_ANSI_MINUS = 0x1B
    const val KVK_ANSI_8 = 0x1C
    const val KVK_ANSI_0 = 0x1D
    const val KVK_ANSI_RIGHT_BRACKET = 0x1E
    const val KVK_ANSI_O = 0x1F
    const val KVK_ANSI_U = 0x20
    const val KVK_ANSI_LEFT_BRACKET = 0x21
    const val KVK_ANSI_I = 0x22
    const val KVK_ANSI_P = 0x23
    const val KVK_RETURN = 0x24
    const val KVK_ANSI_L = 0x25
    const val KVK_ANSI_J = 0x26
    const val KVK_ANSI_QUOTE = 0x27
    const val KVK_ANSI_K = 0x28
    const val KVK_ANSI_SEMICOLON = 0x29
    const val KVK_ANSI_BACKSLASH = 0x2A
    const val KVK_ANSI_COMMA = 0x2B
    const val KVK_ANSI_SLASH = 0x2C
    const val KVK_ANSI_N = 0x2D
    const val KVK_ANSI_M = 0x2E
    const val KVK_ANSI_PERIOD = 0x2F
    const val KVK_TAB = 0x30
    const val KVK_SPACE = 0x31
    const val KVK_ANSI_GRAVE = 0x32
    const val KVK_DELETE = 0x33
    const val KVK_ESCAPE = 0x35
    const val KVK_COMMAND = 0x37
    const val KVK_SHIFT = 0x38
    const val KVK_OPTION = 0x3A
    const val KVK_CONTROL = 0x3B
    const val KVK_F5 = 0x60
    const val KVK_F6 = 0x61
    const val KVK_F7 = 0x62
    const val KVK_F3 = 0x63
    const val KVK_F8 = 0x64
    const val KVK_F9 = 0x65
    const val KVK_F11 = 0x67
    const val KVK_F10 = 0x6D
    const val KVK_F12 = 0x6F
    const val KVK_HOME = 0x73
    const val KVK_PAGE_UP = 0x74
    const val KVK_FORWARD_DELETE = 0x75
    const val KVK_F4 = 0x76
    const val KVK_END = 0x77
    const val KVK_F2 = 0x78
    const val KVK_PAGE_DOWN = 0x79
    const val KVK_F1 = 0x7A
    const val KVK_LEFT_ARROW = 0x7B
    const val KVK_RIGHT_ARROW = 0x7C
    const val KVK_DOWN_ARROW = 0x7D
    const val KVK_UP_ARROW = 0x7E

    fun androidKeyCodeToMac(androidKeyCode: Int): Int? = when (androidKeyCode) {
        KeyEvent.KEYCODE_A -> KVK_ANSI_A
        KeyEvent.KEYCODE_B -> KVK_ANSI_B
        KeyEvent.KEYCODE_C -> KVK_ANSI_C
        KeyEvent.KEYCODE_D -> KVK_ANSI_D
        KeyEvent.KEYCODE_E -> KVK_ANSI_E
        KeyEvent.KEYCODE_F -> KVK_ANSI_F
        KeyEvent.KEYCODE_G -> KVK_ANSI_G
        KeyEvent.KEYCODE_H -> KVK_ANSI_H
        KeyEvent.KEYCODE_I -> KVK_ANSI_I
        KeyEvent.KEYCODE_J -> KVK_ANSI_J
        KeyEvent.KEYCODE_K -> KVK_ANSI_K
        KeyEvent.KEYCODE_L -> KVK_ANSI_L
        KeyEvent.KEYCODE_M -> KVK_ANSI_M
        KeyEvent.KEYCODE_N -> KVK_ANSI_N
        KeyEvent.KEYCODE_O -> KVK_ANSI_O
        KeyEvent.KEYCODE_P -> KVK_ANSI_P
        KeyEvent.KEYCODE_Q -> KVK_ANSI_Q
        KeyEvent.KEYCODE_R -> KVK_ANSI_R
        KeyEvent.KEYCODE_S -> KVK_ANSI_S
        KeyEvent.KEYCODE_T -> KVK_ANSI_T
        KeyEvent.KEYCODE_U -> KVK_ANSI_U
        KeyEvent.KEYCODE_V -> KVK_ANSI_V
        KeyEvent.KEYCODE_W -> KVK_ANSI_W
        KeyEvent.KEYCODE_X -> KVK_ANSI_X
        KeyEvent.KEYCODE_Y -> KVK_ANSI_Y
        KeyEvent.KEYCODE_Z -> KVK_ANSI_Z
        KeyEvent.KEYCODE_0 -> KVK_ANSI_0
        KeyEvent.KEYCODE_1 -> KVK_ANSI_1
        KeyEvent.KEYCODE_2 -> KVK_ANSI_2
        KeyEvent.KEYCODE_3 -> KVK_ANSI_3
        KeyEvent.KEYCODE_4 -> KVK_ANSI_4
        KeyEvent.KEYCODE_5 -> KVK_ANSI_5
        KeyEvent.KEYCODE_6 -> KVK_ANSI_6
        KeyEvent.KEYCODE_7 -> KVK_ANSI_7
        KeyEvent.KEYCODE_8 -> KVK_ANSI_8
        KeyEvent.KEYCODE_9 -> KVK_ANSI_9
        KeyEvent.KEYCODE_ENTER, KeyEvent.KEYCODE_NUMPAD_ENTER -> KVK_RETURN
        KeyEvent.KEYCODE_TAB -> KVK_TAB
        KeyEvent.KEYCODE_SPACE -> KVK_SPACE
        KeyEvent.KEYCODE_DEL -> KVK_DELETE
        KeyEvent.KEYCODE_FORWARD_DEL -> KVK_FORWARD_DELETE
        KeyEvent.KEYCODE_ESCAPE -> KVK_ESCAPE
        KeyEvent.KEYCODE_MINUS -> KVK_ANSI_MINUS
        KeyEvent.KEYCODE_EQUALS -> KVK_ANSI_EQUAL
        KeyEvent.KEYCODE_LEFT_BRACKET -> KVK_ANSI_LEFT_BRACKET
        KeyEvent.KEYCODE_RIGHT_BRACKET -> KVK_ANSI_RIGHT_BRACKET
        KeyEvent.KEYCODE_BACKSLASH -> KVK_ANSI_BACKSLASH
        KeyEvent.KEYCODE_SEMICOLON -> KVK_ANSI_SEMICOLON
        KeyEvent.KEYCODE_APOSTROPHE -> KVK_ANSI_QUOTE
        KeyEvent.KEYCODE_GRAVE -> KVK_ANSI_GRAVE
        KeyEvent.KEYCODE_COMMA -> KVK_ANSI_COMMA
        KeyEvent.KEYCODE_PERIOD -> KVK_ANSI_PERIOD
        KeyEvent.KEYCODE_SLASH -> KVK_ANSI_SLASH
        KeyEvent.KEYCODE_DPAD_LEFT -> KVK_LEFT_ARROW
        KeyEvent.KEYCODE_DPAD_RIGHT -> KVK_RIGHT_ARROW
        KeyEvent.KEYCODE_DPAD_UP -> KVK_UP_ARROW
        KeyEvent.KEYCODE_DPAD_DOWN -> KVK_DOWN_ARROW
        KeyEvent.KEYCODE_MOVE_HOME -> KVK_HOME
        KeyEvent.KEYCODE_MOVE_END -> KVK_END
        KeyEvent.KEYCODE_PAGE_UP -> KVK_PAGE_UP
        KeyEvent.KEYCODE_PAGE_DOWN -> KVK_PAGE_DOWN
        KeyEvent.KEYCODE_F1 -> KVK_F1
        KeyEvent.KEYCODE_F2 -> KVK_F2
        KeyEvent.KEYCODE_F3 -> KVK_F3
        KeyEvent.KEYCODE_F4 -> KVK_F4
        KeyEvent.KEYCODE_F5 -> KVK_F5
        KeyEvent.KEYCODE_F6 -> KVK_F6
        KeyEvent.KEYCODE_F7 -> KVK_F7
        KeyEvent.KEYCODE_F8 -> KVK_F8
        KeyEvent.KEYCODE_F9 -> KVK_F9
        KeyEvent.KEYCODE_F10 -> KVK_F10
        KeyEvent.KEYCODE_F11 -> KVK_F11
        KeyEvent.KEYCODE_F12 -> KVK_F12
        KeyEvent.KEYCODE_META_LEFT, KeyEvent.KEYCODE_META_RIGHT -> KVK_COMMAND
        KeyEvent.KEYCODE_CTRL_LEFT, KeyEvent.KEYCODE_CTRL_RIGHT -> KVK_CONTROL
        KeyEvent.KEYCODE_ALT_LEFT, KeyEvent.KEYCODE_ALT_RIGHT -> KVK_OPTION
        KeyEvent.KEYCODE_SHIFT_LEFT, KeyEvent.KEYCODE_SHIFT_RIGHT -> KVK_SHIFT
        else -> null
    }

    fun androidMetaToModifiers(metaState: Int, latchedModifiers: Int = 0): Int {
        var mod = latchedModifiers
        if ((metaState and KeyEvent.META_SHIFT_ON) != 0) mod = mod or MdConstants.MOD_SHIFT
        if ((metaState and KeyEvent.META_CTRL_ON) != 0) mod = mod or MdConstants.MOD_CTRL
        if ((metaState and KeyEvent.META_ALT_ON) != 0) mod = mod or MdConstants.MOD_OPT
        if ((metaState and KeyEvent.META_META_ON) != 0) mod = mod or MdConstants.MOD_CMD
        return mod
    }

    fun charToMacKey(ch: Char): Pair<Int, Int>? = when (ch) {
        in 'a'..'z' -> androidKeyCodeToMac(KeyEvent.KEYCODE_A + (ch - 'a'))?.let { it to 0 }
        in 'A'..'Z' -> androidKeyCodeToMac(KeyEvent.KEYCODE_A + (ch - 'A'))?.let { it to MdConstants.MOD_SHIFT }
        in '0'..'9' -> androidKeyCodeToMac(KeyEvent.KEYCODE_0 + (ch - '0'))?.let { it to 0 }
        ' ' -> KVK_SPACE to 0
        '\n', '\r' -> KVK_RETURN to 0
        '\t' -> KVK_TAB to 0
        '-' -> KVK_ANSI_MINUS to 0
        '_' -> KVK_ANSI_MINUS to MdConstants.MOD_SHIFT
        '=' -> KVK_ANSI_EQUAL to 0
        '+' -> KVK_ANSI_EQUAL to MdConstants.MOD_SHIFT
        '[' -> KVK_ANSI_LEFT_BRACKET to 0
        '{' -> KVK_ANSI_LEFT_BRACKET to MdConstants.MOD_SHIFT
        ']' -> KVK_ANSI_RIGHT_BRACKET to 0
        '}' -> KVK_ANSI_RIGHT_BRACKET to MdConstants.MOD_SHIFT
        '\\' -> KVK_ANSI_BACKSLASH to 0
        '|' -> KVK_ANSI_BACKSLASH to MdConstants.MOD_SHIFT
        ';' -> KVK_ANSI_SEMICOLON to 0
        ':' -> KVK_ANSI_SEMICOLON to MdConstants.MOD_SHIFT
        '\'' -> KVK_ANSI_QUOTE to 0
        '"' -> KVK_ANSI_QUOTE to MdConstants.MOD_SHIFT
        '`' -> KVK_ANSI_GRAVE to 0
        '~' -> KVK_ANSI_GRAVE to MdConstants.MOD_SHIFT
        ',' -> KVK_ANSI_COMMA to 0
        '<' -> KVK_ANSI_COMMA to MdConstants.MOD_SHIFT
        '.' -> KVK_ANSI_PERIOD to 0
        '>' -> KVK_ANSI_PERIOD to MdConstants.MOD_SHIFT
        '/' -> KVK_ANSI_SLASH to 0
        '?' -> KVK_ANSI_SLASH to MdConstants.MOD_SHIFT
        '!' -> KVK_ANSI_1 to MdConstants.MOD_SHIFT
        '@' -> KVK_ANSI_2 to MdConstants.MOD_SHIFT
        '#' -> KVK_ANSI_3 to MdConstants.MOD_SHIFT
        '$' -> KVK_ANSI_4 to MdConstants.MOD_SHIFT
        '%' -> KVK_ANSI_5 to MdConstants.MOD_SHIFT
        '^' -> KVK_ANSI_6 to MdConstants.MOD_SHIFT
        '&' -> KVK_ANSI_7 to MdConstants.MOD_SHIFT
        '*' -> KVK_ANSI_8 to MdConstants.MOD_SHIFT
        '(' -> KVK_ANSI_9 to MdConstants.MOD_SHIFT
        ')' -> KVK_ANSI_0 to MdConstants.MOD_SHIFT
        else -> null
    }
}
