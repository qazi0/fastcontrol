package net.siraj.fastcontrol.input

import android.content.Context
import android.graphics.Rect
import android.text.InputType
import android.view.KeyCharacterMap
import android.view.KeyEvent
import android.view.View
import android.view.inputmethod.BaseInputConnection
import android.view.inputmethod.EditorInfo
import android.view.inputmethod.ExtractedText
import android.view.inputmethod.ExtractedTextRequest
import android.view.inputmethod.InputConnection
import android.view.inputmethod.InputMethodManager
import net.siraj.fastcontrol.bridge.MdConstants
import net.siraj.fastcontrol.session.pasteModifierForPlatform

internal const val BACKSPACE_REPEAT_INITIAL_DELAY_MS = 350L
internal const val BACKSPACE_REPEAT_INTERVAL_MS = 55L
private const val MAX_DELETE_BURST = 64
private const val MAX_MAC_KEYCODE_ASCII_RUN = 64

/**
 * Returns true when an Android KeyEvent originated from a soft/virtual keyboard IME
 * rather than a physical Bluetooth/USB keyboard.
 */
internal fun isSoftwareKeyEvent(deviceId: Int, flags: Int): Boolean =
    deviceId == KeyCharacterMap.VIRTUAL_KEYBOARD ||
        (flags and KeyEvent.FLAG_SOFT_KEYBOARD) != 0

interface RemoteKeyboardCallbacks {
    fun onDelete()
    fun onForwardDelete()
    fun onReturn()
    fun onKey(macKeyCode: Int, modifiers: Int)
    fun onText(text: String)
}

/**
 * Pure, composing-safe IME input state machine for remote desktop typing.
 *
 * Unlike a hidden EditText/BasicTextField backed by a growing multi-word sentinel buffer,
 * this bridge tracks ONLY the currently active uncommitted IME composing span. Every
 * committed character flows 1:1 with zero stale-buffer diffing, and calling [reset] on
 * hotkey presses (such as Cmd+K) or focus changes guarantees nothing ever replays or
 * backspaces into a newly focused remote field.
 */
internal class RemoteImeInputBridge(
    private val callbacks: RemoteKeyboardCallbacks,
) {
    private var composing: String = ""

    val currentComposingText: String
        get() = composing

    /** Clears local composing state without sending any events to the remote host. */
    fun reset() {
        composing = ""
    }

    fun textBeforeCursor(length: Int): CharSequence {
        if (length <= 0 || composing.isEmpty()) return ""
        val start = (composing.length - length).coerceAtLeast(0)
        return composing.substring(start)
    }

    fun commitText(text: CharSequence?) {
        val incoming = text?.toString().orEmpty()
        applyComposingDelta(incoming)
        composing = ""
    }

    fun setComposingText(text: CharSequence?) {
        val incoming = text?.toString().orEmpty()
        applyComposingDelta(incoming)
        composing = incoming
    }

    fun finishComposingText() {
        composing = ""
    }

    fun deleteSurroundingText(beforeLength: Int, afterLength: Int) {
        if (beforeLength > 0) {
            var remainingUtf16 = beforeLength
            var deletes = 0
            while (remainingUtf16 > 0 && composing.isNotEmpty() && deletes < MAX_DELETE_BURST) {
                val lastCp = composing.codePointBefore(composing.length)
                val cpChars = Character.charCount(lastCp)
                composing = composing.substring(0, (composing.length - cpChars).coerceAtLeast(0))
                remainingUtf16 = (remainingUtf16 - cpChars).coerceAtLeast(0)
                deletes++
            }
            val totalDeletes = (deletes + remainingUtf16).coerceAtMost(MAX_DELETE_BURST)
            repeat(totalDeletes) { callbacks.onDelete() }
        }
        if (afterLength > 0) {
            repeat(afterLength.coerceAtMost(MAX_DELETE_BURST)) { callbacks.onForwardDelete() }
        }
    }

    fun deleteSurroundingTextInCodePoints(beforeLength: Int, afterLength: Int) {
        if (beforeLength > 0) {
            val capped = beforeLength.coerceAtMost(MAX_DELETE_BURST)
            trimComposingCodePoints(capped)
            repeat(capped) { callbacks.onDelete() }
        }
        if (afterLength > 0) {
            repeat(afterLength.coerceAtMost(MAX_DELETE_BURST)) { callbacks.onForwardDelete() }
        }
    }

    fun performEditorAction(editorAction: Int): Boolean = when (editorAction) {
        EditorInfo.IME_ACTION_UNSPECIFIED,
        EditorInfo.IME_ACTION_DONE,
        EditorInfo.IME_ACTION_GO,
        EditorInfo.IME_ACTION_NEXT,
        EditorInfo.IME_ACTION_SEARCH,
        EditorInfo.IME_ACTION_SEND,
        -> {
            composing = ""
            callbacks.onReturn()
            true
        }
        else -> false
    }

    fun handleKeyEvent(
        action: Int,
        keyCode: Int,
        unicodeChar: Int,
        metaState: Int,
        multipleCharacters: String? = null,
    ): Boolean {
        if (isSystemPassThroughKey(keyCode)) return false

        @Suppress("DEPRECATION")
        if (action == KeyEvent.ACTION_MULTIPLE) {
            if (keyCode == KeyEvent.KEYCODE_UNKNOWN && !multipleCharacters.isNullOrEmpty()) {
                composing = ""
                emitTextWithControlChars(multipleCharacters)
                return true
            }
            return false
        }

        if (isBareModifierKey(keyCode)) return true

        if (action == KeyEvent.ACTION_UP) {
            // Consume UP for keys handled on DOWN so nothing leaks to Activity.dispatchKeyEvent.
            return keyCode == KeyEvent.KEYCODE_DEL ||
                keyCode == KeyEvent.KEYCODE_FORWARD_DEL ||
                keyCode == KeyEvent.KEYCODE_ENTER ||
                keyCode == KeyEvent.KEYCODE_NUMPAD_ENTER ||
                MacKeyMap.androidKeyCodeToMac(keyCode) != null ||
                (unicodeChar > 0 && !Character.isISOControl(unicodeChar))
        }

        if (action != KeyEvent.ACTION_DOWN) return false

        when (keyCode) {
            KeyEvent.KEYCODE_DEL -> {
                trimComposingCodePoints(1)
                callbacks.onDelete()
                return true
            }
            KeyEvent.KEYCODE_FORWARD_DEL -> {
                callbacks.onForwardDelete()
                return true
            }
            KeyEvent.KEYCODE_ENTER, KeyEvent.KEYCODE_NUMPAD_ENTER -> {
                composing = ""
                callbacks.onReturn()
                return true
            }
            KeyEvent.KEYCODE_TAB -> {
                composing = ""
                callbacks.onKey(MacKeyMap.KVK_TAB, MacKeyMap.androidMetaToModifiers(metaState))
                return true
            }
            KeyEvent.KEYCODE_ESCAPE -> {
                composing = ""
                callbacks.onKey(MacKeyMap.KVK_ESCAPE, MacKeyMap.androidMetaToModifiers(metaState))
                return true
            }
        }

        val mods = MacKeyMap.androidMetaToModifiers(metaState)
        val hasCommandModifier = (mods and (MdConstants.MOD_CTRL or MdConstants.MOD_OPT or MdConstants.MOD_CMD)) != 0
        val cleanUnicode = unicodeChar and KeyCharacterMap.COMBINING_ACCENT_MASK
        val isAccent = (unicodeChar and KeyCharacterMap.COMBINING_ACCENT) != 0

        if (!hasCommandModifier && !isAccent && cleanUnicode > 0 && !Character.isISOControl(cleanUnicode)) {
            composing = ""
            callbacks.onText(String(Character.toChars(cleanUnicode)))
            return true
        }

        val macCode = MacKeyMap.androidKeyCodeToMac(keyCode)
        if (macCode != null) {
            composing = ""
            callbacks.onKey(macCode, mods)
            return true
        }
        return false
    }

    private fun applyComposingDelta(incoming: String) {
        val sharedIdx = commonCodePointPrefixEnd(composing, incoming)
        val deletesNeeded = if (sharedIdx < composing.length) {
            composing.codePointCount(sharedIdx, composing.length).coerceAtMost(MAX_DELETE_BURST)
        } else {
            0
        }
        repeat(deletesNeeded) { callbacks.onDelete() }
        if (sharedIdx < incoming.length) {
            emitTextWithControlChars(incoming.substring(sharedIdx))
        }
    }

    private fun trimComposingCodePoints(count: Int) {
        var remaining = count
        while (remaining > 0 && composing.isNotEmpty()) {
            val cp = composing.codePointBefore(composing.length)
            val cpChars = Character.charCount(cp)
            composing = composing.substring(0, (composing.length - cpChars).coerceAtLeast(0))
            remaining--
        }
    }

    private fun emitTextWithControlChars(raw: String) {
        val normalized = raw.replace("\r\n", "\n").replace('\r', '\n')
        val run = StringBuilder(normalized.length)
        fun flushRun() {
            if (run.isNotEmpty()) {
                callbacks.onText(run.toString())
                run.setLength(0)
            }
        }
        for (ch in normalized) {
            when (ch) {
                '\n' -> {
                    flushRun()
                    callbacks.onReturn()
                }
                '\t' -> {
                    flushRun()
                    callbacks.onKey(MacKeyMap.KVK_TAB, 0)
                }
                else -> run.append(ch)
            }
        }
        flushRun()
    }

    private fun commonCodePointPrefixEnd(a: String, b: String): Int {
        var i = 0
        val limit = minOf(a.length, b.length)
        while (i < limit) {
            val cpA = a.codePointAt(i)
            val cpB = b.codePointAt(i)
            if (cpA != cpB) break
            val step = Character.charCount(cpA)
            if (i + step > limit) break
            i += step
        }
        return i
    }

    private fun isSystemPassThroughKey(keyCode: Int): Boolean = when (keyCode) {
        KeyEvent.KEYCODE_BACK,
        KeyEvent.KEYCODE_VOLUME_UP,
        KeyEvent.KEYCODE_VOLUME_DOWN,
        KeyEvent.KEYCODE_VOLUME_MUTE,
        KeyEvent.KEYCODE_HOME,
        KeyEvent.KEYCODE_APP_SWITCH,
        KeyEvent.KEYCODE_POWER,
        -> true
        else -> false
    }

    private fun isBareModifierKey(keyCode: Int): Boolean = when (keyCode) {
        KeyEvent.KEYCODE_SHIFT_LEFT,
        KeyEvent.KEYCODE_SHIFT_RIGHT,
        KeyEvent.KEYCODE_CTRL_LEFT,
        KeyEvent.KEYCODE_CTRL_RIGHT,
        KeyEvent.KEYCODE_ALT_LEFT,
        KeyEvent.KEYCODE_ALT_RIGHT,
        KeyEvent.KEYCODE_META_LEFT,
        KeyEvent.KEYCODE_META_RIGHT,
        KeyEvent.KEYCODE_CAPS_LOCK,
        KeyEvent.KEYCODE_NUM_LOCK,
        KeyEvent.KEYCODE_SYM,
        KeyEvent.KEYCODE_FUNCTION,
        -> true
        else -> false
    }
}

/**
 * Coordinates latched modifiers and host-platform key vs text routing.
 *
 * On macOS, single printable ASCII keystrokes route through [onSendKey] with explicit virtual
 * kVK_* keycodes and clean CGEventFlags so Electron/VS Code/Antigravity prompts (such as Cmd+K)
 * receive exact keycodes instead of keycode 0 (kVK_ANSI_A) unicode synthesis.
 */
internal class RemoteInputDispatcher(
    private val hostPlatformProvider: () -> String,
    private val onSendKey: (code: Int, modifiers: Int) -> Unit,
    private val onSendText: (text: String) -> Unit,
    private val onPasteShortcut: (() -> Unit)? = null,
) {
    var latchedModifiers: Int = 0
        private set

    fun toggleLatch(bit: Int): Int {
        latchedModifiers = latchedModifiers xor bit
        return latchedModifiers
    }

    fun clearLatch() {
        latchedModifiers = 0
    }

    fun dispatchKey(code: Int, modifiers: Int = 0) {
        val effective = modifiers or latchedModifiers
        latchedModifiers = 0
        onSendKey(code, effective)
    }

    fun dispatchText(text: String) {
        if (text.isEmpty()) return
        val latched = latchedModifiers
        if (latched != 0) {
            latchedModifiers = 0
            if (text.length == 1) {
                val pasteMod = pasteModifierForPlatform(hostPlatformProvider())
                if (latched == pasteMod && (text[0] == 'v' || text[0] == 'V') && onPasteShortcut != null) {
                    onPasteShortcut.invoke()
                    return
                }
                val mapped = MacKeyMap.charToMacKey(text[0])
                if (mapped != null) {
                    onSendKey(mapped.first, mapped.second or latched)
                    return
                }
            }
        }
        // On macOS, short pure-ASCII commits (single taps, fast Gboard batches, swipe words)
        // route through real kVK_* key events with explicit CGEventFlags instead of keycode 0
        // (kVK_ANSI_A) unicode synthesis. Non-ASCII and long pastes still use onSendText.
        if (hostPlatformProvider() != "windows" && text.length in 1..MAX_MAC_KEYCODE_ASCII_RUN) {
            val mappedKeys = ArrayList<Pair<Int, Int>>(text.length)
            var allMapped = true
            for (ch in text) {
                val mapped = MacKeyMap.charToMacKey(ch)
                if (mapped == null) {
                    allMapped = false
                    break
                }
                mappedKeys.add(mapped)
            }
            if (allMapped) {
                for ((code, mods) in mappedKeys) {
                    onSendKey(code, mods)
                }
                return
            }
        }
        onSendText(text)
    }
}

/**
 * Dedicated invisible Android View owning the remote desktop InputConnection directly.
 *
 * Uses TYPE_TEXT_FLAG_NO_SUGGESTIONS | TYPE_TEXT_VARIATION_VISIBLE_PASSWORD and
 * IME_FLAG_NO_FULLSCREEN | IME_FLAG_NO_EXTRACT_UI so Gboard and Samsung Keyboard emit
 * clean, direct characters without autocorrect/prediction replay or landscape extract overlays.
 */
internal class RemoteKeyboardSinkView(
    context: Context,
) : View(context) {

    @Volatile
    var callbacks: RemoteKeyboardCallbacks = NoOpCallbacks

    private val bridge = RemoteImeInputBridge(
        object : RemoteKeyboardCallbacks {
            override fun onDelete() = callbacks.onDelete()
            override fun onForwardDelete() = callbacks.onForwardDelete()
            override fun onReturn() = callbacks.onReturn()
            override fun onKey(macKeyCode: Int, modifiers: Int) = callbacks.onKey(macKeyCode, modifiers)
            override fun onText(text: String) = callbacks.onText(text)
        },
    )

    init {
        isFocusable = true
        isFocusableInTouchMode = true
        importantForAccessibility = IMPORTANT_FOR_ACCESSIBILITY_NO
    }

    override fun onCheckIsTextEditor(): Boolean = true

    override fun onCreateInputConnection(outAttrs: EditorInfo): InputConnection {
        outAttrs.inputType =
            InputType.TYPE_CLASS_TEXT or
                InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS or
                InputType.TYPE_TEXT_VARIATION_VISIBLE_PASSWORD
        outAttrs.imeOptions =
            EditorInfo.IME_FLAG_NO_FULLSCREEN or
                EditorInfo.IME_FLAG_NO_EXTRACT_UI or
                EditorInfo.IME_ACTION_NONE
        outAttrs.initialSelStart = 0
        outAttrs.initialSelEnd = 0
        bridge.reset()
        return RemoteInputConnection(this, bridge)
    }

    override fun onFocusChanged(gainFocus: Boolean, direction: Int, previouslyFocusedRect: Rect?) {
        super.onFocusChanged(gainFocus, direction, previouslyFocusedRect)
        bridge.reset()
    }

    override fun onKeyDown(keyCode: Int, event: KeyEvent?): Boolean {
        if (event != null && bridge.handleKeyEvent(KeyEvent.ACTION_DOWN, keyCode, event.unicodeChar, event.metaState)) {
            return true
        }
        return super.onKeyDown(keyCode, event)
    }

    override fun onKeyUp(keyCode: Int, event: KeyEvent?): Boolean {
        if (event != null && bridge.handleKeyEvent(KeyEvent.ACTION_UP, keyCode, event.unicodeChar, event.metaState)) {
            return true
        }
        return super.onKeyUp(keyCode, event)
    }

    @Suppress("DEPRECATION")
    override fun onKeyMultiple(keyCode: Int, repeatCount: Int, event: KeyEvent?): Boolean {
        if (event != null && bridge.handleKeyEvent(
                KeyEvent.ACTION_MULTIPLE,
                keyCode,
                event.unicodeChar,
                event.metaState,
                event.characters,
            )
        ) {
            return true
        }
        return super.onKeyMultiple(keyCode, repeatCount, event)
    }

    override fun onDetachedFromWindow() {
        cancelPendingShow()
        bridge.reset()
        super.onDetachedFromWindow()
    }

    private var pendingShowRunnable: Runnable? = null
    private var pendingVerifyRunnable: Runnable? = null

    fun showKeyboard() {
        bridge.reset()
        cancelPendingShow()
        isFocusable = true
        isFocusableInTouchMode = true
        requestFocus()
        val showNow = Runnable {
            if (!isAttachedToWindow) return@Runnable
            if (!hasFocus()) {
                requestFocus()
            }
            val imm = context.getSystemService(Context.INPUT_METHOD_SERVICE) as? InputMethodManager
            val shown = imm?.showSoftInput(this, InputMethodManager.SHOW_IMPLICIT) == true
            if (!shown) {
                imm?.showSoftInput(this, 0)
            }
        }
        val verifyActive = Runnable {
            if (!isAttachedToWindow || !hasFocus()) return@Runnable
            val imm = context.getSystemService(Context.INPUT_METHOD_SERVICE) as? InputMethodManager
            if (imm != null && !imm.isActive(this)) {
                imm.showSoftInput(this, InputMethodManager.SHOW_IMPLICIT)
            }
        }
        pendingShowRunnable = showNow
        pendingVerifyRunnable = verifyActive
        post(showNow)
        postDelayed(verifyActive, 80L)
    }

    fun hideKeyboard() {
        cancelPendingShow()
        bridge.reset()
        val imm = context.getSystemService(Context.INPUT_METHOD_SERVICE) as? InputMethodManager
        imm?.hideSoftInputFromWindow(windowToken, 0)
        clearFocus()
    }

    private fun cancelPendingShow() {
        pendingShowRunnable?.let { removeCallbacks(it) }
        pendingVerifyRunnable?.let { removeCallbacks(it) }
        pendingShowRunnable = null
        pendingVerifyRunnable = null
    }

    /**
     * Resets local IME composing state after a Command tray hotkey (e.g. Cmd+K) or
     * remote focus click without dropping keyboard focus or hiding the soft keyboard.
     */
    fun resetComposingState(keepKeyboardOpen: Boolean) {
        val hadComposing = bridge.currentComposingText.isNotEmpty()
        bridge.reset()
        if (!keepKeyboardOpen || !isAttachedToWindow) return
        if (!hasFocus()) {
            requestFocus()
        }
        val imm = context.getSystemService(Context.INPUT_METHOD_SERVICE) as? InputMethodManager
        if (hadComposing) {
            imm?.restartInput(this)
        } else if (imm != null && !imm.isActive(this)) {
            imm.showSoftInput(this, InputMethodManager.SHOW_IMPLICIT)
        }
    }

    private class RemoteInputConnection(
        targetView: View,
        private val bridge: RemoteImeInputBridge,
    ) : BaseInputConnection(targetView, false) {

        override fun commitText(text: CharSequence?, newCursorPosition: Int): Boolean {
            bridge.commitText(text)
            return true
        }

        override fun setComposingText(text: CharSequence?, newCursorPosition: Int): Boolean {
            bridge.setComposingText(text)
            return true
        }

        override fun setComposingRegion(start: Int, end: Int): Boolean = true

        override fun finishComposingText(): Boolean {
            bridge.finishComposingText()
            return true
        }

        override fun deleteSurroundingText(beforeLength: Int, afterLength: Int): Boolean {
            bridge.deleteSurroundingText(beforeLength, afterLength)
            return true
        }

        override fun deleteSurroundingTextInCodePoints(beforeLength: Int, afterLength: Int): Boolean {
            bridge.deleteSurroundingTextInCodePoints(beforeLength, afterLength)
            return true
        }

        override fun sendKeyEvent(event: KeyEvent?): Boolean {
            if (event == null) return false
            @Suppress("DEPRECATION")
            val chars = if (event.action == KeyEvent.ACTION_MULTIPLE) event.characters else null
            if (bridge.handleKeyEvent(event.action, event.keyCode, event.unicodeChar, event.metaState, chars)) {
                return true
            }
            return super.sendKeyEvent(event)
        }

        override fun performEditorAction(editorAction: Int): Boolean =
            bridge.performEditorAction(editorAction)

        override fun getTextBeforeCursor(length: Int, flags: Int): CharSequence =
            bridge.textBeforeCursor(length)

        override fun getTextAfterCursor(length: Int, flags: Int): CharSequence = ""

        override fun getSelectedText(flags: Int): CharSequence? = null

        override fun getExtractedText(request: ExtractedTextRequest?, flags: Int): ExtractedText? = null

        override fun beginBatchEdit(): Boolean = true

        override fun endBatchEdit(): Boolean = true

        override fun closeConnection() {
            bridge.reset()
            super.closeConnection()
        }
    }

    private object NoOpCallbacks : RemoteKeyboardCallbacks {
        override fun onDelete() = Unit
        override fun onForwardDelete() = Unit
        override fun onReturn() = Unit
        override fun onKey(macKeyCode: Int, modifiers: Int) = Unit
        override fun onText(text: String) = Unit
    }
}
