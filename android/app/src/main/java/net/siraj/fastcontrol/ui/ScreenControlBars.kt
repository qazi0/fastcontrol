package net.siraj.fastcontrol.ui

import androidx.compose.foundation.background
import androidx.compose.foundation.clickable
import androidx.compose.foundation.gestures.detectDragGestures
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.offset
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.widthIn
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.selection.selectable
import androidx.compose.foundation.selection.selectableGroup
import androidx.compose.foundation.selection.toggleable
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.Switch
import androidx.compose.material3.SwitchDefaults
import androidx.compose.runtime.Composable
import androidx.compose.runtime.Stable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.PathFillType
import androidx.compose.ui.graphics.SolidColor
import androidx.compose.ui.graphics.StrokeCap
import androidx.compose.ui.graphics.StrokeJoin
import androidx.compose.ui.graphics.vector.ImageVector
import androidx.compose.ui.graphics.vector.addPathNodes
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.layout.onSizeChanged
import androidx.compose.ui.semantics.Role
import androidx.compose.ui.semantics.contentDescription
import androidx.compose.ui.semantics.disabled
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.unit.Dp
import androidx.compose.ui.unit.IntOffset
import androidx.compose.ui.unit.dp
import kotlinx.coroutines.launch
import net.siraj.fastcontrol.input.BACKSPACE_REPEAT_INITIAL_DELAY_MS
import net.siraj.fastcontrol.input.BACKSPACE_REPEAT_INTERVAL_MS
import net.siraj.fastcontrol.session.DictationPhase
import net.siraj.fastcontrol.session.MouseMode
import net.siraj.fastcontrol.session.ScreenOverlayCallbacks
import net.siraj.fastcontrol.session.ScreenOverlayState
import net.siraj.fastcontrol.session.ScreenPhase
import java.util.Locale
import kotlin.math.roundToInt

private const val WINDOW_LIMIT = 6
private val QualityLabels = listOf("Crisp Text", "Balanced", "Low Data")
private val FrameRates = listOf(30, 60, 120)
private val Codecs = listOf("hevc" to "HEVC", "h264" to "H.264")
private val WinKeysIcon by lazy {
    ImageVector.Builder(
        name = "WindowsKeys",
        defaultWidth = 24.dp,
        defaultHeight = 24.dp,
        viewportWidth = 24f,
        viewportHeight = 24f,
    ).addPath(
        pathData = addPathNodes("M4 4h6.5v6.5H4zM13.5 4H20v6.5h-6.5zM4 13.5h6.5V20H4zM13.5 13.5H20V20h-6.5z"),
        pathFillType = PathFillType.NonZero,
        stroke = SolidColor(Color.Black),
        strokeLineWidth = 1.7f,
        strokeLineCap = StrokeCap.Round,
        strokeLineJoin = StrokeJoin.Round,
    ).build()
}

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

/** 344dp: Back, frame rate over latency, Rotate, Voice Call (turns into red End Call when active), Controls, Hide. */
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
        if (state.freefallAvailable) {
            FcIconButton(
                icon = if (state.voiceCallActive) FcIcons.PhoneEnd else FcIcons.Phone,
                label = if (state.voiceCallActive) "End Voice Call" else "Start Voice Call",
                onClick = callbacks::onToggleVoiceCall,
                active = state.voiceCallActive,
                activeContainer = Color(0xFF33181B),
                activeTint = Fc.colors.error,
            )
        }
        FcIconButton(
            icon = FcIcons.Controls,
            label = "Controls",
            onClick = onToggleControls,
            active = controlsOpen,
            activeContainer = Fc.colors.high,
            activeTint = Fc.colors.ink,
        )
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

/** 316dp: Host Keys, Keyboard, Dictate (Idle/Recording/Transcribing), Delete, Return, Hide. */
@Composable
internal fun BottomControlBar(
    hostPlatform: String,
    expanded: Boolean,
    keysOpen: Boolean,
    keyboardOpen: Boolean,
    dictationPhase: DictationPhase,
    latched: Boolean,
    onExpand: (Boolean) -> Unit,
    onToggleKeys: () -> Unit,
    onToggleKeyboard: () -> Unit,
    onDelete: () -> Unit,
    onReturn: () -> Unit,
    callbacks: ScreenOverlayCallbacks,
    modifier: Modifier = Modifier,
) {
    val isWindows = hostPlatform == "windows"
    val keysIcon = if (isWindows) WinKeysIcon else FcIcons.Command
    val keysToggleLabel = when {
        isWindows -> if (keysOpen) "Hide Windows Keys" else "Show Windows Keys"
        hostPlatform == "darwin" -> if (keysOpen) "Hide Mac Keys" else "Show Mac Keys"
        else -> if (keysOpen) "Hide Keys" else "Show Keys"
    }
    if (!expanded) {
        Box(modifier.fcFloating()) {
            FcIconButton(
                icon = keysIcon,
                label = "Show Keys",
                onClick = { onExpand(true) },
                active = latched,
                activeContainer = Fc.colors.high,
                activeTint = Fc.colors.ink,
            )
        }
        return
    }
    Row(
        modifier = modifier.fcFloating().padding(horizontal = FcSpace.S1),
        horizontalArrangement = Arrangement.spacedBy(FcSpace.S1),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        FcIconButton(
            icon = keysIcon,
            label = keysToggleLabel,
            onClick = onToggleKeys,
            active = keysOpen || latched,
            activeContainer = Fc.colors.high,
            activeTint = Fc.colors.ink,
        )
        FcIconButton(
            icon = FcIcons.Keyboard,
            label = if (keyboardOpen) "Hide Keyboard" else "Show Keyboard",
            onClick = onToggleKeyboard,
            active = keyboardOpen,
            activeContainer = Fc.colors.high,
            activeTint = Fc.colors.ink,
        )
        DictationControlButton(
            phase = dictationPhase,
            onToggle = callbacks::onToggleDictation,
        )
        FcRepeatingIconButton(
            icon = FcIcons.Delete,
            label = "Delete",
            onTrigger = onDelete,
            initialDelayMs = BACKSPACE_REPEAT_INITIAL_DELAY_MS,
            repeatIntervalMs = BACKSPACE_REPEAT_INTERVAL_MS,
        )
        FcIconButton(FcIcons.Return, "Return", onReturn)
        FcIconButton(FcIcons.Down, "Hide Keys", { onExpand(false) }, tint = Fc.colors.muted)
    }
}

/**
 * Three-state dictation control inside one fixed 48dp slot (zero layout shift):
 * Idle (neutral mic), Recording (red stop), and Transcribing (disabled circular progress).
 */
@Composable
private fun DictationControlButton(
    phase: DictationPhase,
    onToggle: () -> Unit,
) {
    when (phase) {
        DictationPhase.IDLE -> FcIconButton(
            icon = FcIcons.Mic,
            label = "Dictate",
            onClick = onToggle,
        )
        DictationPhase.RECORDING -> FcIconButton(
            icon = FcIcons.Stop,
            label = "Stop Dictation",
            onClick = onToggle,
            active = true,
            activeContainer = Color(0xFF33181B),
            activeTint = Fc.colors.error,
        )
        DictationPhase.TRANSCRIBING -> Box(
            modifier = Modifier
                .size(FcTouchTarget)
                .clip(CircleShape)
                .semantics {
                    contentDescription = "Transcribing"
                    disabled()
                },
            contentAlignment = Alignment.Center,
        ) {
            Box(
                modifier = Modifier
                    .size(40.dp)
                    .background(Fc.colors.raised, CircleShape),
                contentAlignment = Alignment.Center,
            ) {
                CircularProgressIndicator(
                    modifier = Modifier.size(20.dp),
                    color = Fc.colors.ink,
                    trackColor = Fc.colors.high,
                    strokeWidth = 2.dp,
                )
            }
        }
    }
}

/**
 * Compact LightDesk-style inline stream controls popover: dark recessed segmented bars with
 * subtle elevated selection pills (zero blinding white blocks), native switches, compact telemetry,
 * and quick actions.
 */
@Composable
internal fun ControlsPopover(
    state: ScreenOverlayState,
    croppedWindowId: Long,
    onCrop: (Long) -> Unit,
    onClose: () -> Unit,
    callbacks: ScreenOverlayCallbacks,
    maxHeight: Dp,
    modifier: Modifier = Modifier,
) {
    var showAll by remember { mutableStateOf(false) }
    val quality = state.qualityPreset.coerceIn(0, 2)
    val scrollState = rememberScrollState()
    val scrollScope = rememberCoroutineScope()
    Column(
        modifier = modifier
            .widthIn(max = 344.dp)
            .fillMaxWidth()
            .heightIn(max = maxHeight)
            .fcFloating(FcRadius.Lg),
    ) {
        Column(
            modifier = Modifier
                .fillMaxWidth()
                .weight(1f, fill = false)
                .verticalScroll(scrollState)
                .padding(FcSpace.S3),
            verticalArrangement = Arrangement.spacedBy(FcSpace.S3),
        ) {
            if (state.phase == ScreenPhase.LIVE && state.firstFrameRendered) {
                TelemetryCard(state)
            }
            SleekSegments("Input Mode", listOf("Trackpad", "Direct Touch"), if (state.mouseMode == MouseMode.DIRECT) 1 else 0) {
                callbacks.onSetMouseMode(if (it == 1) MouseMode.DIRECT else MouseMode.TRACKPAD)
            }
            SleekSegments("Quality", QualityLabels, quality) { callbacks.onSetQuality(it, state.targetFps, state.codec) }
            SleekSegments("Frame Rate", FrameRates.map { "$it FPS" }, FrameRates.indexOf(state.targetFps)) {
                callbacks.onSetQuality(quality, FrameRates[it], state.codec)
            }
            SleekSegments("Video Codec", Codecs.map { it.second }, Codecs.indexOfFirst { it.first == state.codec }) {
                callbacks.onSetQuality(quality, state.targetFps, Codecs[it].first)
            }
            SwitchRow("Cursor Highlight", state.cursorHighlight, callbacks::onSetCursorHighlight)
            SwitchRow("Stream Audio", state.streamAudio, callbacks::onSetStreamAudio)
            Column(verticalArrangement = Arrangement.spacedBy(FcSpace.S2)) {
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.spacedBy(FcSpace.S2),
                ) {
                    CompactAction(
                        label = "Send Image",
                        icon = FcIcons.Photo,
                        onClick = {
                            onClose()
                            callbacks.onPasteImage()
                        },
                        modifier = Modifier.weight(1f),
                    )
                    CompactAction("Clipboard", FcIcons.Paste, callbacks::onSyncClipboard, Modifier.weight(1f))
                }
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.spacedBy(FcSpace.S2),
                ) {
                    CompactAction("Wake", FcIcons.Sun, callbacks::onWakeDisplay, Modifier.weight(1f))
                    CompactAction("Refresh", FcIcons.Refresh, callbacks::onRequestKeyframe, Modifier.weight(1f))
                }
            }
            if (state.windows.isNotEmpty()) {
                Column(verticalArrangement = Arrangement.spacedBy(FcSpace.S1)) {
                    FcText("Focus Window", Fc.type.meta, color = Fc.colors.muted)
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
        if (scrollState.canScrollForward) {
            Box(
                modifier = Modifier
                    .fillMaxWidth()
                    .height(28.dp)
                    .background(Fc.colors.raised)
                    .clickable(role = Role.Button) {
                        scrollScope.launch {
                            scrollState.animateScrollTo((scrollState.value + 320).coerceAtMost(scrollState.maxValue))
                        }
                    }
                    .semantics { contentDescription = "Scroll Down For More Controls" },
                contentAlignment = Alignment.Center,
            ) {
                FcIcon(FcIcons.Down, tint = Fc.colors.muted, size = 16.dp)
            }
        }
    }
}

@Composable
private fun TelemetryCard(state: ScreenOverlayState) {
    Column(
        modifier = Modifier
            .fillMaxWidth()
            .clip(FcRadius.Md)
            .background(Fc.colors.raised)
            .padding(horizontal = FcSpace.S3, vertical = FcSpace.S2),
        verticalArrangement = Arrangement.spacedBy(FcSpace.S1),
    ) {
        MetricPair(
            "Path" to state.pathKind.ifBlank { "LAN" },
            "RTT" to "${state.rttMs} ms",
            firstMono = false,
        )
        MetricPair(
            "Encode" to "${state.encodeMs} ms",
            "Decode" to "${state.decodeMs} ms",
        )
        MetricPair(
            "Bitrate" to String.format(Locale.US, "%.1f Mbps", state.bitrateKbps / 1000f),
            "Size" to "${state.videoWidth}x${state.videoHeight}",
        )
    }
}

@Composable
private fun MetricPair(
    first: Pair<String, String>,
    second: Pair<String, String>,
    firstMono: Boolean = true,
) {
    Row(
        modifier = Modifier.fillMaxWidth(),
        horizontalArrangement = Arrangement.spacedBy(FcSpace.S4),
    ) {
        MetricItem(first.first, first.second, Modifier.weight(1f), firstMono)
        MetricItem(second.first, second.second, Modifier.weight(1f), true)
    }
}

@Composable
private fun MetricItem(label: String, value: String, modifier: Modifier, mono: Boolean) {
    Row(
        modifier = modifier,
        horizontalArrangement = Arrangement.spacedBy(FcSpace.S2),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        FcText(label, Fc.type.meta, color = Fc.colors.muted, maxLines = 1)
        FcText(
            text = value,
            style = (if (mono) Fc.type.metaMono else Fc.type.meta).copy(textAlign = TextAlign.End),
            color = Fc.colors.ink,
            maxLines = 1,
            modifier = Modifier.weight(1f),
        )
    }
}

/** Exact LightDesk sleek dark recessed segmented control. */
@Composable
private fun SleekSegments(label: String, options: List<String>, selected: Int, onSelect: (Int) -> Unit) {
    Column(verticalArrangement = Arrangement.spacedBy(FcSpace.S1)) {
        FcText(label, Fc.type.meta, color = Fc.colors.muted)
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .height(FcTouchTarget)
                .clip(FcRadius.Md)
                .background(Fc.colors.bg)
                .selectableGroup(),
        ) {
            options.forEachIndexed { index, option ->
                val on = index == selected
                Box(
                    modifier = Modifier
                        .weight(1f)
                        .fillMaxSize()
                        .clip(FcRadius.Md)
                        .selectable(selected = on, role = Role.RadioButton, onClick = { onSelect(index) })
                        .padding(FcSpace.S1)
                        .clip(FcRadius.Sm)
                        .background(if (on) Fc.colors.high else Color.Transparent),
                    contentAlignment = Alignment.Center,
                ) {
                    FcText(
                        text = option,
                        style = Fc.type.meta.copy(textAlign = TextAlign.Center),
                        color = if (on) Fc.colors.ink else Fc.colors.muted,
                        maxLines = 1,
                    )
                }
            }
        }
    }
}

@Composable
private fun SwitchRow(label: String, on: Boolean, onChange: (Boolean) -> Unit) {
    Row(
        modifier = Modifier
            .fillMaxWidth()
            .heightIn(min = FcTouchTarget)
            .toggleable(value = on, role = Role.Switch, onValueChange = onChange),
        verticalAlignment = Alignment.CenterVertically,
        horizontalArrangement = Arrangement.SpaceBetween,
    ) {
        FcText(label, Fc.type.bodyMedium)
        Switch(
            checked = on,
            onCheckedChange = null,
            colors = SwitchDefaults.colors(
                checkedThumbColor = Fc.colors.ink,
                checkedTrackColor = Color(0xFF0284C7),
                uncheckedThumbColor = Fc.colors.muted,
                uncheckedTrackColor = Fc.colors.raised,
                uncheckedBorderColor = Fc.colors.high,
            ),
        )
    }
}

@Composable
private fun CompactAction(label: String, icon: ImageVector, onClick: () -> Unit, modifier: Modifier = Modifier) {
    Row(
        modifier = modifier
            .height(FcTouchTarget)
            .clip(FcRadius.Md)
            .background(Fc.colors.raised)
            .clickable(role = Role.Button, onClick = onClick)
            .padding(horizontal = FcSpace.S2),
        verticalAlignment = Alignment.CenterVertically,
        horizontalArrangement = Arrangement.spacedBy(FcSpace.S1, Alignment.CenterHorizontally),
    ) {
        FcIcon(icon, tint = Fc.colors.muted, size = 16.dp)
        FcText(label, Fc.type.meta, color = Fc.colors.ink, maxLines = 1)
    }
}

@Composable
private fun WindowRow(name: String, title: String, on: Boolean, onClick: () -> Unit) {
    Row(
        modifier = Modifier
            .fillMaxWidth()
            .heightIn(min = 48.dp)
            .clip(FcRadius.Sm)
            .background(if (on) Fc.colors.raised else Color.Transparent)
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
