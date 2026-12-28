package net.siraj.fastcontrol.ui

import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.widthIn
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.runtime.Composable
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.semantics.LiveRegionMode
import androidx.compose.ui.semantics.liveRegion
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.unit.dp

/** What the bar says when there is no transcript yet. */
internal fun voiceCallLabel(text: String, running: Boolean, listening: Boolean): String = when {
    text.isNotBlank() -> text.trim()
    running -> "Working on Your Mac"
    listening -> "Listening"
    else -> "Voice Call Paused"
}

/** 48dp Voice Call bar. The web view shows the matching bar when Live Screen is closed. */
@Composable
internal fun VoiceCallBar(
    text: String,
    running: Boolean,
    listening: Boolean,
    onEnd: () -> Unit,
    modifier: Modifier = Modifier,
) {
    Row(
        modifier = modifier
            .widthIn(max = 344.dp)
            .fillMaxWidth()
            .height(48.dp)
            .fcFloating()
            .padding(start = FcSpace.S4),
        verticalAlignment = Alignment.CenterVertically,
        horizontalArrangement = Arrangement.spacedBy(FcSpace.S2),
    ) {
        Box(Modifier.size(8.dp).background(if (listening || running) Fc.colors.live else Fc.colors.warn, CircleShape))
        FcText(
            text = voiceCallLabel(text, running, listening),
            style = Fc.type.body,
            maxLines = 1,
            modifier = Modifier.weight(1f).semantics { liveRegion = LiveRegionMode.Polite },
        )
        FcIconButton(FcIcons.PhoneEnd, "End Voice Call", onEnd, tint = Fc.colors.error)
    }
}
