package net.siraj.fastcontrol.input

import android.view.KeyCharacterMap
import android.view.KeyEvent
import android.view.inputmethod.EditorInfo
import net.siraj.fastcontrol.bridge.MdConstants
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class RemoteKeyboardInputTest {

    private sealed class Emitted {
        data class Key(val code: Int, val mods: Int) : Emitted()
        data class Text(val value: String) : Emitted()
    }

    private class Harness(var hostPlatform: String = "darwin") {
        val events = ArrayList<Emitted>()
        val dispatcher = RemoteInputDispatcher(
            hostPlatformProvider = { hostPlatform },
            onSendKey = { code, mods -> events.add(Emitted.Key(code, mods)) },
            onSendText = { text -> events.add(Emitted.Text(text)) },
        )
        val bridge = RemoteImeInputBridge(
            object : RemoteKeyboardCallbacks {
                override fun onDelete() = dispatcher.dispatchKey(MacKeyMap.KVK_DELETE, 0)
                override fun onForwardDelete() = dispatcher.dispatchKey(MacKeyMap.KVK_FORWARD_DELETE, 0)
                override fun onReturn() = dispatcher.dispatchKey(MacKeyMap.KVK_RETURN, 0)
                override fun onKey(macKeyCode: Int, modifiers: Int) = dispatcher.dispatchKey(macKeyCode, modifiers)
                override fun onText(text: String) = dispatcher.dispatchText(text)
            },
        )

        fun simulateRenderedAscii(): String {
            val sb = StringBuilder()
            for (ev in events) {
                when (ev) {
                    is Emitted.Key -> when {
                        ev.code == MacKeyMap.KVK_DELETE && ev.mods == 0 -> {
                            if (sb.isNotEmpty()) sb.deleteCharAt(sb.length - 1)
                        }
                        ev.code == MacKeyMap.KVK_RETURN && ev.mods == 0 -> sb.append('\n')
                        ev.code == MacKeyMap.KVK_TAB && ev.mods == 0 -> sb.append('\t')
                        ev.mods == 0 || ev.mods == MdConstants.MOD_SHIFT -> {
                            val ch = reverseAscii(ev.code, (ev.mods and MdConstants.MOD_SHIFT) != 0)
                            if (ch != null) sb.append(ch)
                        }
                    }
                    is Emitted.Text -> sb.append(ev.value)
                }
            }
            return sb.toString()
        }

        private fun reverseAscii(code: Int, shift: Boolean): Char? {
            for (c in ' '..'~') {
                val mapped = MacKeyMap.charToMacKey(c) ?: continue
                if (mapped.first == code && ((mapped.second and MdConstants.MOD_SHIFT) != 0) == shift) {
                    return c
                }
            }
            return null
        }
    }

    @Test
    fun cmdKFollowedByLAndOEmitsExactOneToOneEventsOnMac() {
        val h = Harness(hostPlatform = "darwin")

        // Exact user repro: tap Cmd+K in MacKeysTray, then immediately type L and O.
        h.dispatcher.dispatchKey(MacKeyMap.KVK_ANSI_K, MdConstants.MOD_CMD)
        h.bridge.reset()

        h.bridge.commitText("L")
        h.bridge.commitText("O")

        assertEquals(
            listOf(
                Emitted.Key(MacKeyMap.KVK_ANSI_K, MdConstants.MOD_CMD),
                Emitted.Key(MacKeyMap.KVK_ANSI_L, MdConstants.MOD_SHIFT),
                Emitted.Key(MacKeyMap.KVK_ANSI_O, MdConstants.MOD_SHIFT),
            ),
            h.events,
        )
        assertEquals(0, h.dispatcher.latchedModifiers)
        assertEquals("LO", h.simulateRenderedAscii())
    }

    @Test
    fun cmdKAfterStaleComposingWordNeverBackspacesOrReplaysIntoNewField() {
        val h = Harness(hostPlatform = "darwin")

        // User was mid-word in an earlier editor field before tapping Cmd+K.
        h.bridge.setComposingText("al")
        assertEquals("al", h.bridge.currentComposingText)
        h.events.clear()

        // Tapping Cmd+K sends the shortcut and resets local IME composing state.
        h.dispatcher.dispatchKey(MacKeyMap.KVK_ANSI_K, MdConstants.MOD_CMD)
        h.bridge.reset()
        assertEquals("", h.bridge.currentComposingText)

        // Pressing L and O in the fresh Cmd+K field must emit zero stray deletes and exact L, O.
        h.bridge.setComposingText("L")
        h.bridge.commitText("L")
        h.bridge.setComposingText("O")
        h.bridge.commitText("O")

        assertEquals(
            listOf(
                Emitted.Key(MacKeyMap.KVK_ANSI_K, MdConstants.MOD_CMD),
                Emitted.Key(MacKeyMap.KVK_ANSI_L, MdConstants.MOD_SHIFT),
                Emitted.Key(MacKeyMap.KVK_ANSI_O, MdConstants.MOD_SHIFT),
            ),
            h.events,
        )
        assertEquals("LO", h.simulateRenderedAscii())
    }

    @Test
    fun composingEvolutionAndSuggestionReplacementProducesExactFinalWord() {
        val h = Harness(hostPlatform = "darwin")

        h.bridge.setComposingText("h")
        h.bridge.setComposingText("he")
        h.bridge.setComposingText("hel")
        // IME replaces composing "hel" with correction "hi" and commits.
        h.bridge.commitText("hi")

        assertEquals("", h.bridge.currentComposingText)
        assertEquals("hi", h.simulateRenderedAscii())
        // Verify minimal diff: 'h', 'e', 'l', DEL, DEL, 'i' (6 events total).
        assertEquals(6, h.events.size)
        assertEquals(Emitted.Key(MacKeyMap.KVK_DELETE, 0), h.events[3])
        assertEquals(Emitted.Key(MacKeyMap.KVK_DELETE, 0), h.events[4])
    }

    @Test
    fun composingWithEmojiSurrogatePairDeletesSingleCodePoint() {
        val h = Harness(hostPlatform = "darwin")

        h.bridge.setComposingText("a\uD83D\uDE00")
        h.events.clear()
        h.bridge.commitText("a\uD83D\uDE80")

        assertEquals(
            listOf(
                Emitted.Key(MacKeyMap.KVK_DELETE, 0),
                Emitted.Text("\uD83D\uDE80"),
            ),
            h.events,
        )
    }

    @Test
    fun backspaceViaDeleteSurroundingAndKeyEventNeverDoubleDeletes() {
        val h = Harness(hostPlatform = "darwin")

        h.bridge.setComposingText("ab")
        h.events.clear()

        // Delete 1 char via deleteSurroundingText updates composing and emits 1 delete.
        h.bridge.deleteSurroundingText(1, 0)
        assertEquals("a", h.bridge.currentComposingText)
        assertEquals(listOf(Emitted.Key(MacKeyMap.KVK_DELETE, 0)), h.events)

        // Delete via sendKeyEvent DOWN + UP emits exactly 1 delete and consumes UP.
        h.events.clear()
        assertTrue(h.bridge.handleKeyEvent(KeyEvent.ACTION_DOWN, KeyEvent.KEYCODE_DEL, 0, 0))
        assertTrue(h.bridge.handleKeyEvent(KeyEvent.ACTION_UP, KeyEvent.KEYCODE_DEL, 0, 0))
        assertEquals("", h.bridge.currentComposingText)
        assertEquals(listOf(Emitted.Key(MacKeyMap.KVK_DELETE, 0)), h.events)

        // Code-point delete when composing is empty still forwards deletes cleanly.
        h.events.clear()
        h.bridge.deleteSurroundingTextInCodePoints(2, 1)
        assertEquals(
            listOf(
                Emitted.Key(MacKeyMap.KVK_DELETE, 0),
                Emitted.Key(MacKeyMap.KVK_DELETE, 0),
                Emitted.Key(MacKeyMap.KVK_FORWARD_DELETE, 0),
            ),
            h.events,
        )
    }

    @Test
    fun enterTabArrowsAndMultilineCommitEmitExpectedKeysAndText() {
        val h = Harness(hostPlatform = "darwin")

        h.bridge.commitText("hi\nthere\tok")
        assertEquals("hi\nthere\tok", h.simulateRenderedAscii())
        // Verify Return and Tab were emitted as real virtual keys between the ASCII runs.
        assertEquals(Emitted.Key(MacKeyMap.KVK_RETURN, 0), h.events[2])
        assertEquals(Emitted.Key(MacKeyMap.KVK_TAB, 0), h.events[8])

        h.events.clear()
        assertTrue(h.bridge.performEditorAction(EditorInfo.IME_ACTION_DONE))
        assertTrue(h.bridge.handleKeyEvent(KeyEvent.ACTION_DOWN, KeyEvent.KEYCODE_DPAD_LEFT, 0, 0))
        assertTrue(h.bridge.handleKeyEvent(KeyEvent.ACTION_DOWN, KeyEvent.KEYCODE_SHIFT_LEFT, 0, KeyEvent.META_SHIFT_ON))
        assertFalse(h.bridge.handleKeyEvent(KeyEvent.ACTION_DOWN, KeyEvent.KEYCODE_BACK, 0, 0))
        assertFalse(h.bridge.handleKeyEvent(KeyEvent.ACTION_DOWN, KeyEvent.KEYCODE_VOLUME_UP, 0, 0))

        assertEquals(
            listOf(
                Emitted.Key(MacKeyMap.KVK_RETURN, 0),
                Emitted.Key(MacKeyMap.KVK_LEFT_ARROW, 0),
            ),
            h.events,
        )
    }

    @Test
    fun macShortAsciiBatchesUseVirtualKeysWhileNonAsciiAndLongPastesUseText() {
        val mac = Harness(hostPlatform = "darwin")

        // Fast Gboard multi-char ASCII batch (e.g. "LO" or swipe word) uses real kVK_* keys.
        mac.bridge.commitText("Lo!")
        assertEquals(
            listOf(
                Emitted.Key(MacKeyMap.KVK_ANSI_L, MdConstants.MOD_SHIFT),
                Emitted.Key(MacKeyMap.KVK_ANSI_O, 0),
                Emitted.Key(MacKeyMap.KVK_ANSI_1, MdConstants.MOD_SHIFT),
            ),
            mac.events,
        )

        // Non-ASCII text routes via UTF-8 text injection.
        mac.events.clear()
        mac.bridge.commitText("caf\u00E9")
        assertEquals(listOf(Emitted.Text("caf\u00E9")), mac.events)

        // Long pastes (> 64 chars) route via UTF-8 text injection.
        mac.events.clear()
        val longPaste = "a".repeat(80)
        mac.bridge.commitText(longPaste)
        assertEquals(listOf(Emitted.Text(longPaste)), mac.events)

        // Latched modifier clears cleanly even when a multi-char commit arrives.
        mac.events.clear()
        mac.dispatcher.toggleLatch(MdConstants.MOD_CMD)
        mac.bridge.commitText("ok")
        assertEquals(0, mac.dispatcher.latchedModifiers)
        assertEquals(
            listOf(
                Emitted.Key(MacKeyMap.KVK_ANSI_O, 0),
                Emitted.Key(MacKeyMap.KVK_ANSI_K, 0),
            ),
            mac.events,
        )
    }

    @Test
    fun latchedModifiersApplyOnceAndWindowsRoutesUnmodifiedTextAsUnicode() {
        val mac = Harness(hostPlatform = "darwin")
        assertEquals(MdConstants.MOD_CMD, mac.dispatcher.toggleLatch(MdConstants.MOD_CMD))
        mac.bridge.commitText("k")
        mac.bridge.commitText("l")
        assertEquals(
            listOf(
                Emitted.Key(MacKeyMap.KVK_ANSI_K, MdConstants.MOD_CMD),
                Emitted.Key(MacKeyMap.KVK_ANSI_L, 0),
            ),
            mac.events,
        )
        assertEquals(0, mac.dispatcher.latchedModifiers)

        val win = Harness(hostPlatform = "windows")
        win.bridge.commitText("L")
        win.dispatcher.toggleLatch(MdConstants.MOD_CTRL)
        win.bridge.commitText("c")
        assertEquals(
            listOf(
                Emitted.Text("L"),
                Emitted.Key(MacKeyMap.KVK_ANSI_C, MdConstants.MOD_CTRL),
            ),
            win.events,
        )
        assertEquals(0, win.dispatcher.latchedModifiers)
    }

    @Test
    fun softwareKeyEventGuardDistinguishesVirtualImeFromHardwareKeyboard() {
        assertTrue(isSoftwareKeyEvent(KeyCharacterMap.VIRTUAL_KEYBOARD, 0))
        assertTrue(isSoftwareKeyEvent(7, KeyEvent.FLAG_SOFT_KEYBOARD))
        assertFalse(isSoftwareKeyEvent(7, 0))
        assertEquals(350L, BACKSPACE_REPEAT_INITIAL_DELAY_MS)
        assertEquals(55L, BACKSPACE_REPEAT_INTERVAL_MS)
    }

    @Test
    fun latchedPasteChordRoutesToAndroidClipboardPasteAndClearsLatch() {
        val macEvents = ArrayList<Emitted>()
        var macPasteCount = 0
        val macDispatcher = RemoteInputDispatcher(
            hostPlatformProvider = { "darwin" },
            onSendKey = { code, mods -> macEvents.add(Emitted.Key(code, mods)) },
            onSendText = { text -> macEvents.add(Emitted.Text(text)) },
            onPasteShortcut = { macPasteCount++ },
        )

        macDispatcher.toggleLatch(MdConstants.MOD_CMD)
        macDispatcher.dispatchText("v")
        assertEquals(1, macPasteCount)
        assertEquals(0, macDispatcher.latchedModifiers)
        assertTrue(macEvents.isEmpty())

        // Cmd+Shift+V preserves the shift-modified key chord without hijacking Paste Without Formatting.
        macDispatcher.toggleLatch(MdConstants.MOD_CMD)
        macDispatcher.toggleLatch(MdConstants.MOD_SHIFT)
        macDispatcher.dispatchText("v")
        assertEquals(1, macPasteCount)
        assertEquals(0, macDispatcher.latchedModifiers)
        assertEquals(
            listOf(Emitted.Key(MacKeyMap.KVK_ANSI_V, MdConstants.MOD_CMD or MdConstants.MOD_SHIFT)),
            macEvents,
        )

        var winPasteCount = 0
        val winDispatcher = RemoteInputDispatcher(
            hostPlatformProvider = { "windows" },
            onSendKey = { _, _ -> },
            onSendText = { _ -> },
            onPasteShortcut = { winPasteCount++ },
        )
        winDispatcher.toggleLatch(MdConstants.MOD_CTRL)
        winDispatcher.dispatchText("V")
        assertEquals(1, winPasteCount)
        assertEquals(0, winDispatcher.latchedModifiers)
    }
}
