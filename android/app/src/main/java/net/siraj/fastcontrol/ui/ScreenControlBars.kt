package net.siraj.fastcontrol.ui

import androidx.compose.foundation.background
import androidx.compose.foundation.clickable
import androidx.compose.foundation.gestures.detectDragGestures
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.offset
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.layout.widthIn
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.selection.selectable
import androidx.compose.foundation.selection.selectableGroup
import androidx.compose.foundation.selection.toggleable
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.verticalScroll
import androidx.compose.runtime.Composable
import androidx.compose.runtime.Stable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.layout.onSizeChanged
import androidx.compose.ui.semantics.Role
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.unit.Dp
import androidx.compose.ui.unit.IntOffset
import androidx.compose.ui.unit.dp
import net.siraj.fastcontrol.session.MouseMode
import net.siraj.fastcontrol.session.ScreenOverlayCallbacks
import net.siraj.fastcontrol.session.ScreenOverlayState
import net.siraj.fastcontrol.session.ScreenPhase
import kotlin.math.roundToInt

private const val WINDOW_LIMIT = 6
private val QualityLabels = listOf("Crisp Text", "Balanced", "Low Data")
private val FrameRates = listOf(30, 60, 120)
private val Codecs = listOf("hevc" to "HEVC", "h264" to "H.264")

/** Where the user dragged a bar. Kept on screen: sideways to the edges, and up to 45% inward. */
@Stable
internal class BarPosition(private val fromTop: Boolean) {
    private var moved by mutableStateOf(Offset.Zero)
    var barWidth by mutableIntStateOf(0)
    var areaWidth by mutableIntStateOf(0)
    var areaHeight by mutableIntStateOf(0)

    private fun clamp(value: Offset): Offset {
        val x = ((areaWidth - barWidth) / 2f).coerceAtLeast(0f)
        val y = (areaHeight * 0.45f).coerceAtLeast(0f)
        return Offset(value.x.coerceIn(-x, x), if (fromTop) value.y.coerceIn(0f, y) else value.y.coerceIn(-y, 0f))
    }

    fun drag(delta: Offset) { moved = clamp(moved + delta) }
    fun current(): IntOffset = clamp(moved).let { IntOffset(it.x.roundToInt(), it.y.roundToInt()) }
}

internal fun Modifier.movable(position: BarPosition): Modifier = this
    .onSizeChanged { position.barWidth = it.width }
    .offset { position.current() }
    .pointerInput(position) {
        detectDragGestures { change, amount -> change.consume(); position.drag(amount) }
    }

/** 344dp: Back, frame rate over latency, Rotate, Voice Call, Controls, Hide. */
@Composable
internal fun TopControlBar(
    state: ScreenOverlayState,
    expanded: Boolean,
    controlsOpen: Boolean,
    onExpand: (Boolean) -> Unit,
    onToggleControls: () -> Unit,
    callbacks: ScreenOverlayCallbacks,
    modifier: Modifier = Modifier,
) {
    val back = state.origin.label.ifBlank { "Back" }
    if (!expanded) {
        Row(modifier.fcFloating()) {
            FcIconButton(FcIcons.Back, back, callbacks::onBack)
            FcIconButton(FcIcons.Down, "Show Controls", { onExpand(true) })
        }
        return
    }
    Row(
        modifier = modifier.widthIn(max = 344.dp).fillMaxWidth().height(48.dp).fcFloating(),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        FcIconButton(FcIcons.Back, back, callbacks::onBack)
        StreamStatus(state, Modifier.weight(1f))
        FcIconButton(FcIcons.Rotate, "Rotate", callbacks::onToggleRotate)
        FcIconButton(
            icon = if (state.voiceCallActive) FcIcons.PhoneEnd else FcIcons.Phone,
            label = if (state.voiceCallActive) "End Voice Call" else "Start Voice Call",
            onClick = callbacks::onToggleVoiceCall,
            active = state.voiceCallActive,
        )
        FcIconButton(FcIcons.Controls, "Controls", onToggleControls, active = controlsOpen)
        FcIconButton(FcIcons.Up, "Hide Controls", { onExpand(false) }, tint = Fc.colors.muted)
    }
}

/** Numbers appear only while frames are arriving. Otherwise this names the exception. */
@Composable
private fun StreamStatus(state: ScreenOverlayState, modifier: Modifier) {
    Column(modifier.padding(horizontal = FcSpace.S1)) {
        when {
            state.phase == ScreenPhase.LIVE && state.firstFrameRendered -> {
                FcText("${state.fps} FPS", Fc.type.metaMono, maxLines = 1)
                FcText("${state.latencyMs} ms", Fc.type.metaMono, color = Fc.colors.muted, maxLines = 1)
            }
            state.phase == ScreenPhase.RECONNECTING -> FcText("Reconnecting", Fc.type.meta, color = Fc.colors.warn, maxLines = 1)
            state.phase == ScreenPhase.FAILED -> FcText("Offline", Fc.type.meta, color = Fc.colors.error, maxLines = 1)
            else -> FcText(state.hostName, Fc.type.meta, color = Fc.colors.muted, maxLines = 2)
        }
    }
}

/** 316dp: Mac Keys, Keyboard, Dictate, Paste Image, Return, Hide. */
@Composable
internal fun BottomControlBar(
    expanded: Boolean,
    keysOpen: Boolean,
    keyboardOpen: Boolean,
    dictating: Boolean,
    latched: Boolean,
    onExpand: (Boolean) -> Unit,
    onToggleKeys: () -> Unit,
    onToggleKeyboard: () -> Unit,
    onReturn: () -> Unit,
    callbacks: ScreenOverlayCallbacks,
    modifier: Modifier = Modifier,
) {
    if (!expanded) {
        Box(modifier.fcFloating()) { FcIconButton(FcIcons.Command, "Show Keys", { onExpand(true) }, active = latched) }
        return
    }
    Row(
        modifier = modifier.fcFloating().padding(horizontal = FcSpace.S1),
        horizontalArrangement = Arrangement.spacedBy(FcSpace.S1),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        FcIconButton(FcIcons.Command, if (keysOpen) "Hide Mac Keys" else "Show Mac Keys", onToggleKeys, active = keysOpen || latched)
        FcIconButton(FcIcons.Keyboard, if (keyboardOpen) "Hide Keyboard" else "Show Keyboard", onToggleKeyboard, active = keyboardOpen)
        FcIconButton(if (dictating) FcIcons.Stop else FcIcons.Mic, if (dictating) "Finish Dictation" else "Dictate", callbacks::onToggleDictation, active = dictating)
        FcIconButton(FcIcons.Photo, "Paste Image", callbacks::onPasteImage)
        FcIconButton(FcIcons.Return, "Return", onReturn)
        FcIconButton(FcIcons.Down, "Hide Keys", { onExpand(false) }, tint = Fc.colors.muted)
    }
}

/** Inline popover under the top bar. It is never a dialog, so nothing can stack on it. */
@Composable
internal fun ControlsPopover(
    state: ScreenOverlayState,
    croppedWindowId: Long,
    onCrop: (Long) -> Unit,
    callbacks: ScreenOverlayCallbacks,
    maxHeight: Dp,
    modifier: Modifier = Modifier,
) {
    var showAll by remember { mutableStateOf(false) }
    val quality = state.qualityPreset.coerceIn(0, 2)
    Column(
        modifier = modifier
            .widthIn(max = 344.dp)
            .fillMaxWidth()
            .heightIn(max = maxHeight)
            .fcFloating(FcRadius.Lg)
            .verticalScroll(rememberScrollState())
            .padding(FcSpace.S4),
        verticalArrangement = Arrangement.spacedBy(FcSpace.S4),
    ) {
        Segments("Mouse Mode", listOf("Trackpad", "Direct Touch"), if (state.mouseMode == MouseMode.DIRECT) 1 else 0) {
            callbacks.onSetMouseMode(if (it == 1) MouseMode.DIRECT else MouseMode.TRACKPAD)
        }
        SwitchRow("Cursor Highlight", state.cursorHighlight, callbacks::onSetCursorHighlight)
        Segments("Quality", QualityLabels, quality) { callbacks.onSetQuality(it, state.targetFps, state.codec) }
        Segments("Frame Rate", FrameRates.map { "$it FPS" }, FrameRates.indexOf(state.targetFps)) {
            callbacks.onSetQuality(quality, FrameRates[it], state.codec)
        }
        Segments("Video Codec", Codecs.map { it.second }, Codecs.indexOfFirst { it.first == state.codec }) {
            callbacks.onSetQuality(quality, state.targetFps, Codecs[it].first)
        }
        if (state.windows.isNotEmpty()) {
            Column(verticalArrangement = Arrangement.spacedBy(FcSpace.S1)) {
                FcText("Show", Fc.type.bodyMedium)
                WindowRow("Full Desktop", "", croppedWindowId == 0L) { onCrop(0L) }
                val shown = if (showAll) state.windows else state.windows.take(WINDOW_LIMIT)
                shown.forEach { window ->
                    WindowRow(window.appName.ifBlank { "Window" }, window.title, croppedWindowId == window.id) { onCrop(window.id) }
                }
                if (state.windows.size > WINDOW_LIMIT) {
                    TextAction(if (showAll) "Show Fewer" else "Show All ${state.windows.size}") { showAll = !showAll }
                }
            }
        }
    }
}

@Composable
private fun Segments(label: String, options: List<String>, selected: Int, onSelect: (Int) -> Unit) {
    Column(verticalArrangement = Arrangement.spacedBy(FcSpace.S2)) {
        FcText(label, Fc.type.bodyMedium)
        Row(
            modifier = Modifier.fillMaxWidth().clip(FcRadius.Md).background(Fc.colors.raised).padding(FcSpace.S1).selectableGroup(),
            horizontalArrangement = Arrangement.spacedBy(FcSpace.S1),
        ) {
            options.forEachIndexed { index, option ->
                val on = index == selected
                Box(
                    modifier = Modifier
                        .weight(1f)
                        .heightIn(min = 48.dp)
                        .clip(FcRadius.Sm)
                        .background(if (on) Fc.colors.ink else Fc.colors.raised)
                        .selectable(selected = on, role = Role.RadioButton, onClick = { onSelect(index) }),
                    contentAlignment = Alignment.Center,
                ) {
                    FcText(option, Fc.type.bodyMedium.copy(textAlign = TextAlign.Center), color = if (on) Fc.colors.onInk else Fc.colors.muted, maxLines = 2)
                }
            }
        }
    }
}

@Composable
private fun SwitchRow(label: String, on: Boolean, onChange: (Boolean) -> Unit) {
    Row(
        modifier = Modifier.fillMaxWidth().heightIn(min = 48.dp).toggleable(value = on, role = Role.Switch, onValueChange = onChange),
        verticalAlignment = Alignment.CenterVertically,
        horizontalArrangement = Arrangement.spacedBy(FcSpace.S4),
    ) {
        FcText(label, Fc.type.bodyMedium, modifier = Modifier.weight(1f))
        Box(
            modifier = Modifier.width(52.dp).height(32.dp).background(if (on) Fc.colors.ink else Fc.colors.high, FcRadius.Full).padding(if (on) FcSpace.S1 else FcSpace.S2),
            contentAlignment = if (on) Alignment.CenterEnd else Alignment.CenterStart,
        ) {
            Box(Modifier.size(if (on) 24.dp else 16.dp).background(if (on) Fc.colors.onInk else Fc.colors.faint, CircleShape))
        }
    }
}

@Composable
private fun WindowRow(name: String, title: String, on: Boolean, onClick: () -> Unit) {
    Row(
        modifier = Modifier
            .fillMaxWidth()
            .heightIn(min = 56.dp)
            .clip(FcRadius.Sm)
            .background(if (on) Fc.colors.raised else Fc.colors.surface)
            .selectable(selected = on, role = Role.RadioButton, onClick = onClick)
            .padding(horizontal = FcSpace.S2, vertical = FcSpace.S1),
        verticalAlignment = Alignment.CenterVertically,
        horizontalArrangement = Arrangement.spacedBy(FcSpace.S2),
    ) {
        Column(Modifier.weight(1f)) {
            FcText(name, Fc.type.bodyMedium, maxLines = 1)
            if (title.isNotBlank()) FcText(title, Fc.type.meta, color = Fc.colors.muted, maxLines = 1)
        }
        if (on) FcIcon(FcIcons.Check, tint = Fc.colors.ink, size = 18.dp)
    }
}

@Composable
internal fun TextAction(label: String, modifier: Modifier = Modifier, primary: Boolean = false, onClick: () -> Unit) {
    Box(
        modifier = modifier
            .heightIn(min = 48.dp)
            .clip(FcRadius.Md)
            .background(if (primary) Fc.colors.ink else Fc.colors.raised)
            .clickable(role = Role.Button, onClick = onClick)
            .padding(horizontal = FcSpace.S4, vertical = FcSpace.S1),
        contentAlignment = Alignment.Center,
    ) {
        FcText(label, Fc.type.bodyMedium, color = if (primary) Fc.colors.onInk else Fc.colors.ink, maxLines = 2)
    }
}
