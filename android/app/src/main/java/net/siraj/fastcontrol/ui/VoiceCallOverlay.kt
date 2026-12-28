package net.siraj.fastcontrol.ui

import androidx.compose.animation.core.LinearEasing
import androidx.compose.animation.core.RepeatMode
import androidx.compose.animation.core.animateFloat
import androidx.compose.animation.core.infiniteRepeatable
import androidx.compose.animation.core.rememberInfiniteTransition
import androidx.compose.animation.core.tween
import androidx.compose.foundation.background
import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.layout.widthIn
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.semantics.LiveRegionMode
import androidx.compose.ui.semantics.Role
import androidx.compose.ui.semantics.contentDescription
import androidx.compose.ui.semantics.liveRegion
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.unit.dp

/** What the compact voice pill says when there is no transcript yet. */
internal fun voiceCallLabel(text: String, running: Boolean, listening: Boolean): String = when {
    text.isNotBlank() -> text.trim()
    running -> "Working"
    listening -> "Listening"
    else -> "Paused"
}

/**
 * Compact, content-hugging floating pill beneath the top bar showing animated sound bars
 * and live spoken transcript or Freefall progress. Ending the call lives solely in the top bar
 * so there is never a duplicate End Call button or empty full-width box.
 */
@Composable
internal fun VoiceCallBar(
    text: String,
    running: Boolean,
    listening: Boolean,
    onStopAction: () -> Unit,
    modifier: Modifier = Modifier,
) {
    val label = voiceCallLabel(text, running, listening)
    val hasSpoken = text.isNotBlank()
    Row(
        modifier = modifier
            .widthIn(min = 128.dp, max = 328.dp)
            .heightIn(min = 40.dp)
            .fcFloating(FcRadius.Full)
            .padding(
                start = FcSpace.S3,
                end = if (running) FcSpace.S1 else FcSpace.S4,
                top = FcSpace.S2,
                bottom = FcSpace.S2,
            ),
        verticalAlignment = Alignment.CenterVertically,
        horizontalArrangement = Arrangement.spacedBy(FcSpace.S2),
    ) {
        SoundWaveGlyph(active = listening || running, working = running)
        FcText(
            text = label,
            style = Fc.type.body,
            color = if (hasSpoken) Fc.colors.ink else Fc.colors.muted,
            maxLines = 2,
            modifier = Modifier
                .weight(1f, fill = false)
                .semantics { liveRegion = LiveRegionMode.Polite },
        )
        if (running) {
            Box(
                modifier = Modifier
                    .size(32.dp)
                    .clip(CircleShape)
                    .background(Fc.colors.raised)
                    .clickable(role = Role.Button, onClick = onStopAction)
                    .semantics { contentDescription = "Stop Command" },
                contentAlignment = Alignment.Center,
            ) {
                FcIcon(FcIcons.Stop, tint = Fc.colors.warn, size = 16.dp)
            }
        }
    }
}

/** Three crisp equalizer bars that animate gently while listening or executing. */
@Composable
private fun SoundWaveGlyph(active: Boolean, working: Boolean) {
    val barColor = when {
        working -> Fc.colors.warn
        active -> Fc.colors.live
        else -> Fc.colors.muted
    }
    val f1: Float
    val f2: Float
    val f3: Float
    if (active && FcMotion.enabled()) {
        val transition = rememberInfiniteTransition(label = "voiceWave")
        f1 = transition.animateFloat(
            initialValue = 0.35f,
            targetValue = 0.95f,
            animationSpec = infiniteRepeatable(tween(420, easing = LinearEasing), RepeatMode.Reverse),
            label = "b1",
        ).value
        f2 = transition.animateFloat(
            initialValue = 0.95f,
            targetValue = 0.40f,
            animationSpec = infiniteRepeatable(tween(340, easing = LinearEasing), RepeatMode.Reverse),
            label = "b2",
        ).value
        f3 = transition.animateFloat(
            initialValue = 0.45f,
            targetValue = 0.85f,
            animationSpec = infiniteRepeatable(tween(480, easing = LinearEasing), RepeatMode.Reverse),
            label = "b3",
        ).value
    } else {
        f1 = 0.45f
        f2 = 0.75f
        f3 = 0.45f
    }
    Row(
        modifier = Modifier.height(16.dp),
        horizontalArrangement = Arrangement.spacedBy(2.dp),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        val shape = RoundedCornerShape(999.dp)
        Box(Modifier.width(3.dp).height((14f * f1).dp).background(barColor, shape))
        Box(Modifier.width(3.dp).height((14f * f2).dp).background(barColor, shape))
        Box(Modifier.width(3.dp).height((14f * f3).dp).background(barColor, shape))
    }
}
