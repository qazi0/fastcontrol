package net.siraj.fastcontrol.ui

import android.view.HapticFeedbackConstants
import androidx.compose.foundation.background
import androidx.compose.foundation.gestures.detectTapGestures
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.RowScope
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.widthIn
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.rememberUpdatedState
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.vector.ImageVector
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.platform.LocalClipboardManager
import androidx.compose.ui.platform.LocalView
import androidx.compose.ui.semantics.Role
import androidx.compose.ui.semantics.contentDescription
import androidx.compose.ui.semantics.onClick
import androidx.compose.ui.semantics.role
import androidx.compose.ui.semantics.selected
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.unit.dp
import kotlinx.coroutines.delay
import kotlinx.coroutines.launch
import net.siraj.fastcontrol.bridge.MdConstants
import net.siraj.fastcontrol.input.MacKeyMap

private const val REPEAT_DELAY_MS = 400L
private const val REPEAT_INTERVAL_MS = 50L

private class LatchKey(val bit: Int, val name: String, val icon: ImageVector)
private class ChordKey(val name: String, val code: Int, val modifier: Int, val letter: String? = null, val icon: ImageVector? = null)

private val LatchKeys = listOf(
    LatchKey(MdConstants.MOD_CMD, "Command", FcIcons.Command),
    LatchKey(MdConstants.MOD_CTRL, "Control", FcIcons.Control),
    LatchKey(MdConstants.MOD_OPT, "Option", FcIcons.Option),
    LatchKey(MdConstants.MOD_SHIFT, "Shift", FcIcons.Shift),
)
private val CommandKeys = listOf(
    ChordKey("Copy", MacKeyMap.KVK_ANSI_C, MdConstants.MOD_CMD, letter = "C"),
    ChordKey("Paste", MacKeyMap.KVK_ANSI_V, MdConstants.MOD_CMD, letter = "V"),
    ChordKey("Undo", MacKeyMap.KVK_ANSI_Z, MdConstants.MOD_CMD, letter = "Z"),
    ChordKey("Command K", MacKeyMap.KVK_ANSI_K, MdConstants.MOD_CMD, letter = "K"),
    ChordKey("Spotlight", MacKeyMap.KVK_SPACE, MdConstants.MOD_CMD, icon = FcIcons.Space),
    ChordKey("Switch App", MacKeyMap.KVK_TAB, MdConstants.MOD_CMD, icon = FcIcons.Tab),
)
private val SymbolRows = listOf("/\\|{}[", "]`~-_=")

/**
 * Six columns by four rows. Modifiers latch for one key and fill with ink while latched.
 * Code Symbols replaces the lower three rows at the same height, so the tray never resizes.
 */
@Composable
internal fun MacKeysTray(
    latched: Int,
    onLatch: (Int) -> Unit,
    onKey: (code: Int, modifiers: Int) -> Unit,
    onSymbol: (Char) -> Unit,
    onText: (String) -> Unit,
    modifier: Modifier = Modifier,
) {
    var symbols by remember { mutableStateOf(false) }
    @Suppress("DEPRECATION")
    val clipboard = LocalClipboardManager.current
    Column(
        modifier = modifier
            .widthIn(max = 344.dp)
            .fillMaxWidth()
            .fcFloating(FcRadius.Lg)
            .padding(FcSpace.S1),
        verticalArrangement = Arrangement.spacedBy(FcSpace.S1),
    ) {
        KeyRow {
            LatchKeys.forEach { key ->
                val on = latched and key.bit != 0
                KeyCap(key.name, { onLatch(key.bit) }, latched = on) { KeyGlyph(key.icon, on) }
            }
            KeyCap("Escape", { onKey(MacKeyMap.KVK_ESCAPE, 0) }) { KeyGlyph(FcIcons.Escape) }
            KeyCap("Tab", { onKey(MacKeyMap.KVK_TAB, 0) }) { KeyGlyph(FcIcons.Tab) }
        }
        if (symbols) {
            SymbolRows.forEach { row -> KeyRow { row.forEach { SymbolKey(it, onSymbol) } } }
            KeyRow {
                SymbolKey('<', onSymbol)
                SymbolKey('>', onSymbol)
                KeyCap("Space", { onKey(MacKeyMap.KVK_SPACE, 0) }) { KeyGlyph(FcIcons.Space) }
                KeyCap("Delete", { onKey(MacKeyMap.KVK_DELETE, 0) }, repeats = true) { KeyGlyph(FcIcons.Delete) }
                KeyCap("Return", { onKey(MacKeyMap.KVK_RETURN, 0) }) { KeyGlyph(FcIcons.Return) }
                SymbolToggle(true) { symbols = false }
            }
        } else {
            KeyRow {
                KeyCap("Left Arrow", { onKey(MacKeyMap.KVK_LEFT_ARROW, 0) }, repeats = true) { KeyGlyph(FcIcons.Left) }
                KeyCap("Down Arrow", { onKey(MacKeyMap.KVK_DOWN_ARROW, 0) }, repeats = true) { KeyGlyph(FcIcons.ArrowDown) }
                KeyCap("Up Arrow", { onKey(MacKeyMap.KVK_UP_ARROW, 0) }, repeats = true) { KeyGlyph(FcIcons.ArrowUp) }
                KeyCap("Right Arrow", { onKey(MacKeyMap.KVK_RIGHT_ARROW, 0) }, repeats = true) { KeyGlyph(FcIcons.Right) }
                KeyCap("Delete", { onKey(MacKeyMap.KVK_DELETE, 0) }, repeats = true) { KeyGlyph(FcIcons.Delete) }
                KeyCap("Return", { onKey(MacKeyMap.KVK_RETURN, 0) }) { KeyGlyph(FcIcons.Return) }
            }
            KeyRow { CommandKeys.forEach { ChordCap(it, FcIcons.Command, onKey) } }
            KeyRow {
                ChordCap(ChordKey("Control C", MacKeyMap.KVK_ANSI_C, MdConstants.MOD_CTRL, letter = "C"), FcIcons.Control, onKey)
                KeyCap("Type Phone Clipboard", {
                    clipboard.getText()?.text?.takeIf { it.isNotEmpty() }?.let(onText)
                }) { KeyGlyph(FcIcons.Paste) }
                KeyCap("Previous Space", { onKey(MacKeyMap.KVK_LEFT_ARROW, MdConstants.MOD_CTRL) }) { ChordGlyph(FcIcons.Control, icon = FcIcons.Left) }
                KeyCap("Next Space", { onKey(MacKeyMap.KVK_RIGHT_ARROW, MdConstants.MOD_CTRL) }) { ChordGlyph(FcIcons.Control, icon = FcIcons.Right) }
                KeyCap("Mission Control", { onKey(MacKeyMap.KVK_UP_ARROW, MdConstants.MOD_CTRL) }) { ChordGlyph(FcIcons.Control, icon = FcIcons.ArrowUp) }
                SymbolToggle(false) { symbols = true }
            }
        }
    }
}

@Composable
private fun KeyRow(content: @Composable RowScope.() -> Unit) {
    Row(Modifier.fillMaxWidth(), horizontalArrangement = Arrangement.spacedBy(FcSpace.S1), content = content)
}

@Composable
private fun RowScope.ChordCap(key: ChordKey, modifierIcon: ImageVector, onKey: (Int, Int) -> Unit) {
    KeyCap(key.name, { onKey(key.code, key.modifier) }) { ChordGlyph(modifierIcon, key.letter, key.icon) }
}

@Composable
private fun RowScope.SymbolKey(symbol: Char, onSymbol: (Char) -> Unit) {
    KeyCap(symbol.toString(), { onSymbol(symbol) }) { FcText(symbol.toString(), Fc.type.keyMono, maxLines = 1) }
}

@Composable
private fun RowScope.SymbolToggle(on: Boolean, onClick: () -> Unit) {
    KeyCap("Code Symbols", onClick, latched = on) {
        FcText("{ }", Fc.type.keyMono, color = if (on) Fc.colors.onInk else Fc.colors.ink, maxLines = 1)
    }
}

@Composable
private fun KeyGlyph(icon: ImageVector, latched: Boolean = false) =
    FcIcon(icon, tint = if (latched) Fc.colors.onInk else Fc.colors.ink, size = 20.dp)

@Composable
private fun ChordGlyph(modifierIcon: ImageVector, letter: String? = null, icon: ImageVector? = null) {
    Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(2.dp)) {
        FcIcon(modifierIcon, tint = Fc.colors.muted, size = 14.dp)
        if (letter != null) FcText(letter, Fc.type.keyMono, maxLines = 1)
        if (icon != null) FcIcon(icon, tint = Fc.colors.ink, size = 16.dp)
    }
}

/** One key, at least 48dp tall and wide. A key that [repeats] fires again while held. */
@Composable
private fun RowScope.KeyCap(
    name: String,
    onPress: () -> Unit,
    latched: Boolean = false,
    repeats: Boolean = false,
    content: @Composable () -> Unit,
) {
    val view = LocalView.current
    val scope = rememberCoroutineScope()
    val press by rememberUpdatedState(onPress)
    var down by remember { mutableStateOf(false) }
    val fill = if (latched) Fc.colors.ink else if (down) Fc.colors.high else Fc.colors.raised
    Box(
        modifier = Modifier
            .weight(1f)
            .height(48.dp)
            .clip(FcRadius.Sm)
            .background(fill)
            .semantics {
                role = Role.Button
                contentDescription = name
                selected = latched
                onClick { press(); true }
            }
            .pointerInput(repeats) {
                detectTapGestures(
                    onPress = {
                        down = true
                        var repeated = false
                        val job = if (repeats) {
                            scope.launch {
                                delay(REPEAT_DELAY_MS)
                                repeated = true
                                while (true) {
                                    press()
                                    delay(REPEAT_INTERVAL_MS)
                                }
                            }
                        } else {
                            null
                        }
                        val released = tryAwaitRelease()
                        job?.cancel()
                        down = false
                        // A held key already fired, so lifting the finger must not send one more.
                        if (released && !repeated) {
                            view.performHapticFeedback(HapticFeedbackConstants.KEYBOARD_TAP)
                            press()
                        }
                    },
                )
            },
        contentAlignment = Alignment.Center,
    ) { content() }
}
