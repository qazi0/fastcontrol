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
import net.siraj.fastcontrol.input.BACKSPACE_REPEAT_INITIAL_DELAY_MS
import net.siraj.fastcontrol.input.BACKSPACE_REPEAT_INTERVAL_MS
import net.siraj.fastcontrol.input.MacKeyMap

private const val REPEAT_DELAY_MS = BACKSPACE_REPEAT_INITIAL_DELAY_MS
private const val REPEAT_INTERVAL_MS = BACKSPACE_REPEAT_INTERVAL_MS

private class LatchKey(val bit: Int, val name: String, val icon: ImageVector? = null, val label: String? = null)
private class ChordKey(
    val name: String,
    val code: Int,
    val modifier: Int,
    val modifierLabel: String? = null,
    val letter: String? = null,
    val icon: ImageVector? = null,
    val isPasteAction: Boolean = false,
)

internal data class TrayChordSpec(
    val name: String,
    val keyCode: Int,
    val modifiers: Int,
)

private val MacLatchKeys = listOf(
    LatchKey(MdConstants.MOD_CMD, "Command", icon = FcIcons.Command),
    LatchKey(MdConstants.MOD_CTRL, "Control", icon = FcIcons.Control),
    LatchKey(MdConstants.MOD_OPT, "Option", icon = FcIcons.Option),
    LatchKey(MdConstants.MOD_SHIFT, "Shift", icon = FcIcons.Shift),
)
private val WinLatchKeys = listOf(
    LatchKey(MdConstants.MOD_CTRL, "Control", label = "Ctrl"),
    LatchKey(MdConstants.MOD_CMD, "Windows", label = "Win"),
    LatchKey(MdConstants.MOD_OPT, "Alt", label = "Alt"),
    LatchKey(MdConstants.MOD_SHIFT, "Shift", icon = FcIcons.Shift),
)
private val MacCommandKeys = listOf(
    ChordKey("Copy", MacKeyMap.KVK_ANSI_C, MdConstants.MOD_CMD, letter = "C"),
    ChordKey("Paste", MacKeyMap.KVK_ANSI_V, MdConstants.MOD_CMD, letter = "V", isPasteAction = true),
    ChordKey("Undo", MacKeyMap.KVK_ANSI_Z, MdConstants.MOD_CMD, letter = "Z"),
    ChordKey("Command K", MacKeyMap.KVK_ANSI_K, MdConstants.MOD_CMD, letter = "K"),
    ChordKey("Spotlight", MacKeyMap.KVK_SPACE, MdConstants.MOD_CMD, icon = FcIcons.Space),
    ChordKey("Switch App", MacKeyMap.KVK_TAB, MdConstants.MOD_CMD, icon = FcIcons.Tab),
)
private val WinCommandKeys = listOf(
    ChordKey("Copy", MacKeyMap.KVK_ANSI_C, MdConstants.MOD_CTRL, modifierLabel = "Ctrl", letter = "C"),
    ChordKey("Paste", MacKeyMap.KVK_ANSI_V, MdConstants.MOD_CTRL, modifierLabel = "Ctrl", letter = "V", isPasteAction = true),
    ChordKey("Undo", MacKeyMap.KVK_ANSI_Z, MdConstants.MOD_CTRL, modifierLabel = "Ctrl", letter = "Z"),
    ChordKey("Control K", MacKeyMap.KVK_ANSI_K, MdConstants.MOD_CTRL, modifierLabel = "Ctrl", letter = "K"),
    ChordKey("Start Menu", MacKeyMap.KVK_COMMAND, 0, letter = "Win"),
    ChordKey("Switch App", MacKeyMap.KVK_TAB, MdConstants.MOD_OPT, modifierLabel = "Alt", icon = FcIcons.Tab),
)
private val SymbolRows = listOf("/\\|{}[", "]`~-_=")

/** Pure helper exposing modifier labels for host platform unit verification. */
internal fun modifierTrayLabels(hostPlatform: String): List<String> =
    if (hostPlatform == "windows") listOf("Ctrl", "Win", "Alt", "Shift")
    else listOf("Command", "Control", "Option", "Shift")

/** Pure helper exposing Select All shortcut chord (Cmd+A on macOS, Ctrl+A on Windows). */
internal fun selectAllChordSpec(hostPlatform: String): TrayChordSpec =
    if (hostPlatform == "windows") {
        TrayChordSpec("Select All", MacKeyMap.KVK_ANSI_A, MdConstants.MOD_CTRL)
    } else {
        TrayChordSpec("Select All", MacKeyMap.KVK_ANSI_A, MdConstants.MOD_CMD)
    }

/**
 * Six columns by four rows. Modifiers latch for one key and fill with ink while latched.
 * Adapts modifier labels and common shortcut chords to Windows (Ctrl, Win, Alt) when connected
 * to a Windows host. Code Symbols replaces the lower three rows at the same height, so the tray
 * never resizes.
 */
@Composable
internal fun MacKeysTray(
    latched: Int,
    hostPlatform: String = "darwin",
    onLatch: (Int) -> Unit,
    onKey: (code: Int, modifiers: Int) -> Unit,
    onPaste: () -> Unit,
    onSymbol: (Char) -> Unit,
    onText: (String) -> Unit,
    modifier: Modifier = Modifier,
) {
    val isWindows = hostPlatform == "windows"
    val latchKeys = if (isWindows) WinLatchKeys else MacLatchKeys
    val selectAllSpec = selectAllChordSpec(hostPlatform)
    val selectAllChord = ChordKey(
        name = selectAllSpec.name,
        code = selectAllSpec.keyCode,
        modifier = selectAllSpec.modifiers,
        modifierLabel = if (isWindows) "Ctrl" else null,
        letter = "A",
    )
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
            latchKeys.forEach { key ->
                val on = latched and key.bit != 0
                KeyCap(key.name, { onLatch(key.bit) }, latched = on) {
                    if (key.label != null) {
                        KeyLabel(key.label, on)
                    } else if (key.icon != null) {
                        KeyGlyph(key.icon, on)
                    }
                }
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
                SelectAllCap(isWindows, selectAllChord, onKey)
                KeyCap("Return", { onKey(MacKeyMap.KVK_RETURN, 0) }) { KeyGlyph(FcIcons.Return) }
                SymbolToggle(true) { symbols = false }
            }
        } else {
            KeyRow {
                KeyCap("Left Arrow", { onKey(MacKeyMap.KVK_LEFT_ARROW, 0) }, repeats = true) { KeyGlyph(FcIcons.Left) }
                KeyCap("Down Arrow", { onKey(MacKeyMap.KVK_DOWN_ARROW, 0) }, repeats = true) { KeyGlyph(FcIcons.ArrowDown) }
                KeyCap("Up Arrow", { onKey(MacKeyMap.KVK_UP_ARROW, 0) }, repeats = true) { KeyGlyph(FcIcons.ArrowUp) }
                KeyCap("Right Arrow", { onKey(MacKeyMap.KVK_RIGHT_ARROW, 0) }, repeats = true) { KeyGlyph(FcIcons.Right) }
                SelectAllCap(isWindows, selectAllChord, onKey)
                KeyCap("Return", { onKey(MacKeyMap.KVK_RETURN, 0) }) { KeyGlyph(FcIcons.Return) }
            }
            if (isWindows) {
                KeyRow { WinCommandKeys.forEach { TextChordCap(it, onKey, onPaste) } }
                KeyRow {
                    TextChordCap(
                        ChordKey("Find", MacKeyMap.KVK_ANSI_F, MdConstants.MOD_CTRL, modifierLabel = "Ctrl", letter = "F"),
                        onKey,
                        onPaste,
                    )
                    KeyCap("Type Phone Clipboard", {
                        clipboard.getText()?.text?.takeIf { it.isNotEmpty() }?.let(onText)
                    }) { KeyGlyph(FcIcons.Paste) }
                    KeyCap("Previous Desktop", { onKey(MacKeyMap.KVK_LEFT_ARROW, MdConstants.MOD_CMD or MdConstants.MOD_CTRL) }) {
                        TextChordGlyph("Win", icon = FcIcons.Left)
                    }
                    KeyCap("Next Desktop", { onKey(MacKeyMap.KVK_RIGHT_ARROW, MdConstants.MOD_CMD or MdConstants.MOD_CTRL) }) {
                        TextChordGlyph("Win", icon = FcIcons.Right)
                    }
                    KeyCap("Task View", { onKey(MacKeyMap.KVK_TAB, MdConstants.MOD_CMD) }) {
                        TextChordGlyph("Win", icon = FcIcons.Tab)
                    }
                    SymbolToggle(false) { symbols = true }
                }
            } else {
                KeyRow { MacCommandKeys.forEach { ChordCap(it, FcIcons.Command, onKey, onPaste) } }
                KeyRow {
                    ChordCap(
                        ChordKey("Control C", MacKeyMap.KVK_ANSI_C, MdConstants.MOD_CTRL, letter = "C"),
                        FcIcons.Control,
                        onKey,
                        onPaste,
                    )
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
}

@Composable
private fun KeyRow(content: @Composable RowScope.() -> Unit) {
    Row(Modifier.fillMaxWidth(), horizontalArrangement = Arrangement.spacedBy(FcSpace.S1), content = content)
}

@Composable
private fun RowScope.SelectAllCap(
    isWindows: Boolean,
    chord: ChordKey,
    onKey: (Int, Int) -> Unit,
) {
    if (isWindows) {
        ChordCap(chord, FcIcons.Control, onKey, onPaste = {})
    } else {
        ChordCap(chord, FcIcons.Command, onKey, onPaste = {})
    }
}

@Composable
private fun RowScope.ChordCap(
    key: ChordKey,
    modifierIcon: ImageVector,
    onKey: (Int, Int) -> Unit,
    onPaste: () -> Unit,
) {
    val action = if (key.isPasteAction) onPaste else { { onKey(key.code, key.modifier) } }
    KeyCap(key.name, action) { ChordGlyph(modifierIcon, key.letter, key.icon) }
}

@Composable
private fun RowScope.TextChordCap(
    key: ChordKey,
    onKey: (Int, Int) -> Unit,
    onPaste: () -> Unit,
) {
    val action = if (key.isPasteAction) onPaste else { { onKey(key.code, key.modifier) } }
    KeyCap(key.name, action) {
        if (key.modifierLabel != null) {
            TextChordGlyph(key.modifierLabel, key.letter, key.icon)
        } else if (key.letter != null) {
            KeyLabel(key.letter, latched = false)
        } else if (key.icon != null) {
            KeyGlyph(key.icon)
        }
    }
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
private fun KeyLabel(text: String, latched: Boolean = false) =
    FcText(text, Fc.type.bodyMedium, color = if (latched) Fc.colors.onInk else Fc.colors.ink, maxLines = 1)

@Composable
private fun ChordGlyph(modifierIcon: ImageVector, letter: String? = null, icon: ImageVector? = null) {
    Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(2.dp)) {
        FcIcon(modifierIcon, tint = Fc.colors.muted, size = 14.dp)
        if (letter != null) FcText(letter, Fc.type.keyMono, maxLines = 1)
        if (icon != null) FcIcon(icon, tint = Fc.colors.ink, size = 16.dp)
    }
}

@Composable
private fun TextChordGlyph(modifierLabel: String, letter: String? = null, icon: ImageVector? = null) {
    Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(2.dp)) {
        FcText(modifierLabel, Fc.type.meta, color = Fc.colors.muted, maxLines = 1)
        if (letter != null) FcText(letter, Fc.type.bodyMedium, color = Fc.colors.ink, maxLines = 1)
        if (icon != null) FcIcon(icon, tint = Fc.colors.ink, size = 14.dp)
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
                        val released = try {
                            tryAwaitRelease()
                        } finally {
                            job?.cancel()
                            down = false
                        }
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
