package net.siraj.fastcontrol.ui

import android.graphics.Bitmap
import android.graphics.Color as AndroidColor
import androidx.compose.foundation.Image
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.WindowInsets
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.systemBars
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.layout.windowInsetsPadding
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.text.BasicText
import androidx.compose.foundation.text.BasicTextField
import androidx.compose.foundation.text.KeyboardOptions
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.Switch
import androidx.compose.material3.SwitchDefaults
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.FilterQuality
import androidx.compose.ui.graphics.SolidColor
import androidx.compose.ui.graphics.asImageBitmap
import androidx.compose.ui.semantics.Role
import androidx.compose.ui.semantics.contentDescription
import androidx.compose.ui.semantics.role
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.input.KeyboardType
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import com.google.zxing.BarcodeFormat
import com.google.zxing.EncodeHintType
import com.google.zxing.qrcode.QRCodeWriter
import kotlinx.coroutines.delay
import net.siraj.fastcontrol.host.AndroidHostUiState

/**
 * Native Material 3 + Apple HIG sheet for Android Duplex Host Mode.
 * Follows DESIGN.md tokens, 4dp/8dp spacing, >=48dp touch targets, single border level,
 * Title Case labels, and zero decorative chrome.
 */
@Composable
fun HostSettingsSheet(
    state: AndroidHostUiState,
    onToggleEnabled: (Boolean) -> Unit,
    onStopTurboDaemon: () -> Unit = {},
    onStartTurboWireless: () -> Unit = {},
    onBeginWirelessPair: () -> Unit = {},
    onSubmitWirelessPairCode: (String) -> Unit = {},
    onCancelWirelessPair: () -> Unit = {},
    onCopyPairingLink: (String) -> Unit,
    onGenerateCode: () -> Unit,
    onOpenAccessibilitySettings: () -> Unit,
    onRequestScreenCapture: () -> Unit,
    onClose: () -> Unit,
    modifier: Modifier = Modifier,
) {
    val c = Fc.colors
    val t = Fc.type
    var copiedFeedback by remember { mutableStateOf(false) }
    var pairCodeInput by remember { mutableStateOf("") }

    LaunchedEffect(copiedFeedback) {
        if (copiedFeedback) {
            delay(1_500L)
            copiedFeedback = false
        }
    }

    val qrBitmap = remember(state.pairingUri) {
        if (state.pairingUri.isNotEmpty()) generateQrBitmap(state.pairingUri, 512) else null
    }

    val modeLabel = when {
        !state.running -> "Off"
        state.turboAvailable -> "Turbo"
        state.hasMediaProjectionGrant -> "App Fallback"
        else -> "Permission Needed"
    }

    Column(
        modifier = modifier
            .fillMaxSize()
            .background(c.bg)
            .windowInsetsPadding(WindowInsets.systemBars)
            .verticalScroll(rememberScrollState())
            .padding(horizontal = FcSpace.S4, vertical = FcSpace.S3),
        verticalArrangement = Arrangement.spacedBy(FcSpace.S6),
    ) {
        // Header
        Row(
            modifier = Modifier.fillMaxWidth(),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.SpaceBetween,
        ) {
            BasicText(
                text = "Host Mode",
                style = t.title.copy(color = c.ink),
            )
            Box(
                modifier = Modifier
                    .size(FcTouchTarget)
                    .clip(FcRadius.Md)
                    .clickable(role = Role.Button, onClick = onClose)
                    .semantics {
                        contentDescription = "Close"
                        role = Role.Button
                    },
                contentAlignment = Alignment.Center,
            ) {
                BasicText(
                    text = "Close",
                    style = t.bodyMedium.copy(color = c.muted),
                )
            }
        }

        // Primary host toggle and status card (single border level, zero nested borders)
        Column(
            modifier = Modifier
                .fillMaxWidth()
                .clip(FcRadius.Md)
                .background(c.surface)
                .border(1.dp, c.line, FcRadius.Md)
                .padding(FcSpace.S4),
            verticalArrangement = Arrangement.spacedBy(FcSpace.S3),
        ) {
            Row(
                modifier = Modifier
                    .fillMaxWidth()
                    .height(FcTouchTarget)
                    .clickable(role = Role.Switch) { onToggleEnabled(!state.enabled) },
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.SpaceBetween,
            ) {
                BasicText(
                    text = "Allow Control From Mac",
                    style = t.bodyMedium.copy(color = c.ink),
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                    modifier = Modifier.weight(1f),
                )
                Spacer(modifier = Modifier.width(FcSpace.S3))
                Switch(
                    checked = state.enabled,
                    onCheckedChange = onToggleEnabled,
                    colors = SwitchDefaults.colors(
                        checkedThumbColor = c.onInk,
                        checkedTrackColor = c.ink,
                        uncheckedThumbColor = c.muted,
                        uncheckedTrackColor = c.high,
                        uncheckedBorderColor = Color.Transparent,
                    ),
                )
            }

            if (state.running) {
                HostKeyValueRow(label = "Mode", value = modeLabel, mono = false)
                if (state.primaryUrl.isNotEmpty()) {
                    HostKeyValueRow(label = "Address", value = state.primaryUrl, mono = true)
                }
                if (state.tailscaleUrl.isNotEmpty() && state.tailscaleUrl != state.primaryUrl) {
                    HostKeyValueRow(label = "Tailscale", value = state.tailscaleUrl, mono = true)
                }
                if (state.streaming) {
                    Row(
                        modifier = Modifier.fillMaxWidth(),
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.SpaceBetween,
                    ) {
                        BasicText(
                            text = "Session",
                            style = t.body.copy(color = c.muted),
                        )
                        Row(
                            verticalAlignment = Alignment.CenterVertically,
                            horizontalArrangement = Arrangement.spacedBy(FcSpace.S2),
                        ) {
                            Box(
                                modifier = Modifier
                                    .size(FcSpace.S2)
                                    .clip(CircleShape)
                                    .background(c.live),
                            )
                            BasicText(
                                text = state.peerName.ifBlank { "Connected" },
                                style = t.bodyMedium.copy(color = c.ink),
                                maxLines = 1,
                                overflow = TextOverflow.Ellipsis,
                            )
                        }
                    }
                }
            }

            if (state.turboAvailable) {
                Box(
                    modifier = Modifier
                        .fillMaxWidth()
                        .height(FcTouchTarget)
                        .clip(FcRadius.Md)
                        .background(c.raised)
                        .clickable(role = Role.Button, onClick = onStopTurboDaemon),
                    contentAlignment = Alignment.Center,
                ) {
                    BasicText(
                        text = "Stop Turbo Daemon",
                        style = t.bodyMedium.copy(color = c.error),
                        maxLines = 1,
                    )
                }
            } else if (state.running) {
                if (state.wirelessPairListening) {
                    val statusLabel = when {
                        state.wirelessPairStatus.isNotEmpty() -> state.wirelessPairStatus
                        state.wirelessPairPort > 0 -> "Pairing Port ${state.wirelessPairPort} Ready"
                        else -> "Open Wireless Debugging > Pair With Code"
                    }
                    BasicText(
                        text = statusLabel,
                        style = t.meta.copy(color = c.muted),
                    )
                    Box(
                        modifier = Modifier
                            .fillMaxWidth()
                            .height(FcTouchTarget)
                            .clip(FcRadius.Md)
                            .background(c.raised)
                            .padding(horizontal = FcSpace.S3),
                        contentAlignment = Alignment.CenterStart,
                    ) {
                        if (pairCodeInput.isEmpty()) {
                            BasicText(
                                text = if (state.wirelessPairPort > 0) "6-Digit Code" else "6-Digit Code Or Code:Port",
                                style = t.body.copy(color = c.muted),
                            )
                        }
                        BasicTextField(
                            value = pairCodeInput,
                            onValueChange = { pairCodeInput = it.take(16) },
                            singleLine = true,
                            textStyle = t.keyMono.copy(color = c.ink),
                            cursorBrush = SolidColor(c.ink),
                            keyboardOptions = KeyboardOptions(keyboardType = KeyboardType.Ascii),
                            modifier = Modifier.fillMaxWidth(),
                        )
                    }
                    Row(
                        modifier = Modifier.fillMaxWidth(),
                        horizontalArrangement = Arrangement.spacedBy(FcSpace.S3),
                    ) {
                        Box(
                            modifier = Modifier
                                .weight(1f)
                                .height(FcTouchTarget)
                                .clip(FcRadius.Md)
                                .background(c.raised)
                                .clickable(role = Role.Button) {
                                    if (!state.turboStarting && pairCodeInput.isNotBlank()) {
                                        onSubmitWirelessPairCode(pairCodeInput)
                                    }
                                },
                            contentAlignment = Alignment.Center,
                        ) {
                            BasicText(
                                text = if (state.turboStarting) "Pairing..." else "Pair And Start",
                                style = t.bodyMedium.copy(color = c.ink),
                                maxLines = 1,
                            )
                        }
                        Box(
                            modifier = Modifier
                                .weight(1f)
                                .height(FcTouchTarget)
                                .clip(FcRadius.Md)
                                .background(c.raised)
                                .clickable(role = Role.Button) {
                                    pairCodeInput = ""
                                    onCancelWirelessPair()
                                },
                            contentAlignment = Alignment.Center,
                        ) {
                            BasicText(
                                text = "Cancel",
                                style = t.bodyMedium.copy(color = c.muted),
                                maxLines = 1,
                            )
                        }
                    }
                } else if (state.adbPaired) {
                    Box(
                        modifier = Modifier
                            .fillMaxWidth()
                            .height(FcTouchTarget)
                            .clip(FcRadius.Md)
                            .background(c.raised)
                            .clickable(role = Role.Button) {
                                if (!state.turboStarting) onStartTurboWireless()
                            },
                        contentAlignment = Alignment.Center,
                    ) {
                        BasicText(
                            text = if (state.turboStarting) "Starting Turbo..." else "Start Turbo Mode",
                            style = t.bodyMedium.copy(color = c.ink),
                            maxLines = 1,
                        )
                    }
                    HostActionRow(
                        label = "Re-Pair Wireless Debugging",
                        onClick = onBeginWirelessPair,
                    )
                } else {
                    Box(
                        modifier = Modifier
                            .fillMaxWidth()
                            .height(FcTouchTarget)
                            .clip(FcRadius.Md)
                            .background(c.raised)
                            .clickable(role = Role.Button, onClick = onBeginWirelessPair),
                        contentAlignment = Alignment.Center,
                    ) {
                        BasicText(
                            text = "Enable Wireless Turbo",
                            style = t.bodyMedium.copy(color = c.ink),
                            maxLines = 1,
                        )
                    }
                }
            }

            if (state.lastError.isNotEmpty()) {
                BasicText(
                    text = state.lastError,
                    style = t.meta.copy(color = c.error),
                )
            }
        }

        // Pairing QR and actions (dominant element when running)
        if (state.running && state.pairingUri.isNotEmpty()) {
            Column(
                modifier = Modifier
                    .fillMaxWidth()
                    .clip(FcRadius.Md)
                    .background(c.surface)
                    .border(1.dp, c.line, FcRadius.Md)
                    .padding(FcSpace.S4),
                horizontalAlignment = Alignment.CenterHorizontally,
                verticalArrangement = Arrangement.spacedBy(FcSpace.S4),
            ) {
                Box(
                    modifier = Modifier
                        .size(208.dp)
                        .clip(FcRadius.Sm)
                        .background(Color.White)
                        .padding(FcSpace.S2),
                    contentAlignment = Alignment.Center,
                ) {
                    if (qrBitmap != null) {
                        Image(
                            bitmap = qrBitmap.asImageBitmap(),
                            contentDescription = "Pairing QR Code",
                            filterQuality = FilterQuality.None,
                            modifier = Modifier.fillMaxSize(),
                        )
                    }
                }

                if (state.pairingCodeFormatted.isNotEmpty()) {
                    BasicText(
                        text = state.pairingCodeFormatted,
                        style = t.keyMono.copy(
                            color = c.ink,
                            fontSize = 24.sp,
                            lineHeight = 32.sp,
                            fontWeight = FontWeight.Medium,
                        ),
                    )
                }

                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.spacedBy(FcSpace.S3),
                ) {
                    // Single filled primary button in this view.
                    Box(
                        modifier = Modifier
                            .weight(1f)
                            .height(FcTouchTarget)
                            .clip(FcRadius.Md)
                            .background(c.ink)
                            .clickable(role = Role.Button) {
                                onCopyPairingLink(state.pairingUri)
                                copiedFeedback = true
                            },
                        contentAlignment = Alignment.Center,
                    ) {
                        BasicText(
                            text = if (copiedFeedback) "Copied Link" else "Copy Pairing Link",
                            style = t.bodyMedium.copy(color = c.onInk),
                            maxLines = 1,
                        )
                    }

                    Box(
                        modifier = Modifier
                            .weight(1f)
                            .height(FcTouchTarget)
                            .clip(FcRadius.Md)
                            .background(c.raised)
                            .clickable(role = Role.Button, onClick = onGenerateCode),
                        contentAlignment = Alignment.Center,
                    ) {
                        BasicText(
                            text = "Generate Code",
                            style = t.bodyMedium.copy(color = c.ink),
                            maxLines = 1,
                        )
                    }
                }
            }
        }

        // Conditional Tier 2 Fallback Permissions (hidden completely when Turbo Mode is active)
        val showAccessibility = !state.turboAvailable && !state.accessibilityEnabled
        val showScreenCapture = !state.turboAvailable && !state.hasMediaProjectionGrant
        if (showAccessibility || showScreenCapture) {
            Column(
                modifier = Modifier.fillMaxWidth(),
                verticalArrangement = Arrangement.spacedBy(FcSpace.S2),
            ) {
                BasicText(
                    text = "Fallback Permissions",
                    style = t.meta.copy(color = c.muted),
                )
                Column(
                    modifier = Modifier
                        .fillMaxWidth()
                        .clip(FcRadius.Md)
                        .background(c.surface)
                        .border(1.dp, c.line, FcRadius.Md)
                        .padding(horizontal = FcSpace.S4, vertical = FcSpace.S1),
                ) {
                    if (showAccessibility) {
                        HostActionRow(
                            label = "Enable Accessibility",
                            onClick = onOpenAccessibilitySettings,
                        )
                    }
                    if (showScreenCapture) {
                        HostActionRow(
                            label = "Grant Screen Capture",
                            onClick = onRequestScreenCapture,
                        )
                    }
                }
            }
        }

        Spacer(modifier = Modifier.height(FcSpace.S4))
    }
}

@Composable
private fun HostKeyValueRow(
    label: String,
    value: String,
    mono: Boolean,
) {
    val c = Fc.colors
    val t = Fc.type
    Row(
        modifier = Modifier.fillMaxWidth(),
        verticalAlignment = Alignment.CenterVertically,
        horizontalArrangement = Arrangement.SpaceBetween,
    ) {
        BasicText(
            text = label,
            style = t.body.copy(color = c.muted),
        )
        Spacer(modifier = Modifier.width(FcSpace.S3))
        BasicText(
            text = value,
            style = if (mono) t.metaMono.copy(color = c.ink) else t.bodyMedium.copy(color = c.ink),
            maxLines = 1,
            overflow = TextOverflow.Ellipsis,
        )
    }
}

@Composable
private fun HostActionRow(
    label: String,
    onClick: () -> Unit,
) {
    val c = Fc.colors
    val t = Fc.type
    Row(
        modifier = Modifier
            .fillMaxWidth()
            .height(FcTouchTarget)
            .clickable(role = Role.Button, onClick = onClick),
        verticalAlignment = Alignment.CenterVertically,
        horizontalArrangement = Arrangement.SpaceBetween,
    ) {
        BasicText(
            text = label,
            style = t.bodyMedium.copy(color = c.ink),
            maxLines = 1,
            overflow = TextOverflow.Ellipsis,
            modifier = Modifier.weight(1f),
        )
        BasicText(
            text = ">",
            style = t.bodyMedium.copy(color = c.muted),
        )
    }
}

internal fun generateQrBitmap(content: String, sizePx: Int): Bitmap? {
    if (content.isEmpty() || sizePx <= 0) return null
    return runCatching {
        val hints = mapOf(
            EncodeHintType.MARGIN to 1,
            EncodeHintType.CHARACTER_SET to "UTF-8",
        )
        val matrix = QRCodeWriter().encode(content, BarcodeFormat.QR_CODE, sizePx, sizePx, hints)
        val w = matrix.width
        val h = matrix.height
        val pixels = IntArray(w * h)
        for (y in 0 until h) {
            val rowOffset = y * w
            for (x in 0 until w) {
                pixels[rowOffset + x] = if (matrix.get(x, y)) AndroidColor.BLACK else AndroidColor.WHITE
            }
        }
        Bitmap.createBitmap(w, h, Bitmap.Config.ARGB_8888).apply {
            setPixels(pixels, 0, w, 0, 0, w, h)
        }
    }.getOrNull()
}
