package net.siraj.fastcontrol.ui

import android.annotation.SuppressLint
import android.content.Context
import android.view.HapticFeedbackConstants
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.clickable
import androidx.compose.foundation.gestures.detectTapGestures
import androidx.compose.foundation.interaction.MutableInteractionSource
import androidx.compose.foundation.interaction.collectIsPressedAsState
import androidx.compose.foundation.isSystemInDarkTheme
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.text.BasicText
import androidx.compose.foundation.text.selection.LocalTextSelectionColors
import androidx.compose.foundation.text.selection.TextSelectionColors
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.darkColorScheme
import androidx.compose.material3.lightColorScheme
import androidx.compose.runtime.Composable
import androidx.compose.runtime.CompositionLocalProvider
import androidx.compose.runtime.Immutable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.rememberUpdatedState
import androidx.compose.runtime.setValue
import androidx.compose.runtime.staticCompositionLocalOf
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.PathFillType
import androidx.compose.ui.graphics.SolidColor
import androidx.compose.ui.graphics.StrokeCap
import androidx.compose.ui.graphics.StrokeJoin
import androidx.compose.ui.graphics.vector.ImageVector
import androidx.compose.ui.graphics.vector.addPathNodes
import androidx.compose.ui.graphics.vector.rememberVectorPainter
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.platform.LocalView
import androidx.compose.ui.semantics.Role
import androidx.compose.ui.semantics.contentDescription
import androidx.compose.ui.semantics.onClick
import androidx.compose.ui.semantics.role
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.text.TextStyle
import androidx.compose.ui.text.font.Font
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.Dp
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import androidx.compose.foundation.Image
import androidx.compose.ui.graphics.ColorFilter
import kotlinx.coroutines.delay
import kotlinx.coroutines.launch

/** Neutral gray palette from DESIGN.md. Names match the CSS custom properties in web/style.css. */
@Immutable
data class FcColors(
    val bg: Color,
    val surface: Color,
    val raised: Color,
    val high: Color,
    val line: Color,
    val ink: Color,
    val onInk: Color,
    val muted: Color,
    val faint: Color,
    val live: Color,
    val warn: Color,
    val error: Color,
)

val FcLightColors = FcColors(
    bg = Color(0xFFFAFAFA),
    surface = Color(0xFFF1F1F1),
    raised = Color(0xFFE8E8E8),
    high = Color(0xFFDDDDDD),
    line = Color(0xFFE4E4E4),
    ink = Color(0xFF0F0F0F),
    onInk = Color(0xFFFAFAFA),
    muted = Color(0xFF5C5C5C),
    faint = Color(0xFF6E6E6E),
    live = Color(0xFF17774A),
    warn = Color(0xFF8F5A06),
    error = Color(0xFFB8323D),
)

val FcDarkColors = FcColors(
    bg = Color(0xFF0A0A0A),
    surface = Color(0xFF131313),
    raised = Color(0xFF1B1B1B),
    high = Color(0xFF262626),
    line = Color(0xFF1F1F1F),
    ink = Color(0xFFEDEDED),
    onInk = Color(0xFF0A0A0A),
    muted = Color(0xFFA1A1A1),
    faint = Color(0xFF8A8A8A),
    live = Color(0xFF5BCF95),
    warn = Color(0xFFE9B04F),
    error = Color(0xFFFF6B78),
)

/** Backdrop behind the Mac video, in both themes. */
val FcCanvas = Color(0xFF000000)

object FcSpace {
    val S1 = 4.dp
    val S2 = 8.dp
    val S3 = 12.dp
    val S4 = 16.dp
    val S6 = 24.dp
    val S8 = 32.dp
    val S12 = 48.dp
}

object FcRadius {
    val Sm = RoundedCornerShape(8.dp)
    val Md = RoundedCornerShape(12.dp)
    val Lg = RoundedCornerShape(16.dp)
    val Full = RoundedCornerShape(999.dp)
}

/** Smallest touch target on Android. */
val FcTouchTarget = 48.dp

@Immutable
data class FcTypography(
    val title: TextStyle,
    val reading: TextStyle,
    val body: TextStyle,
    val bodyMedium: TextStyle,
    val meta: TextStyle,
    val metaMono: TextStyle,
    val keyMono: TextStyle,
)

private fun fcTypography(sans: FontFamily, mono: FontFamily) = FcTypography(
    title = TextStyle(fontFamily = sans, fontSize = 18.sp, lineHeight = 24.sp, fontWeight = FontWeight.Bold),
    reading = TextStyle(fontFamily = sans, fontSize = 16.sp, lineHeight = 24.sp, fontWeight = FontWeight.Normal),
    body = TextStyle(fontFamily = sans, fontSize = 14.sp, lineHeight = 20.sp, fontWeight = FontWeight.Normal),
    bodyMedium = TextStyle(fontFamily = sans, fontSize = 14.sp, lineHeight = 20.sp, fontWeight = FontWeight.Medium),
    meta = TextStyle(fontFamily = sans, fontSize = 12.sp, lineHeight = 16.sp, fontWeight = FontWeight.Normal),
    metaMono = TextStyle(fontFamily = mono, fontSize = 12.sp, lineHeight = 16.sp, fontWeight = FontWeight.Normal),
    keyMono = TextStyle(fontFamily = mono, fontSize = 16.sp, lineHeight = 24.sp, fontWeight = FontWeight.Normal),
)

private val LocalFcColors = staticCompositionLocalOf { FcDarkColors }
private val LocalFcType = staticCompositionLocalOf { fcTypography(FontFamily.SansSerif, FontFamily.Monospace) }

object Fc {
    val colors: FcColors
        @Composable get() = LocalFcColors.current
    val type: FcTypography
        @Composable get() = LocalFcType.current
}

/**
 * Looks the bundled fonts up by name, so the app still builds and falls back to the system
 * sans if a font file is missing from res/font.
 */
@SuppressLint("DiscouragedApi")
private fun fontId(context: Context, name: String): Int =
    context.resources.getIdentifier(name, "font", context.packageName)

private fun ubuntuFamily(context: Context): FontFamily {
    val fonts = listOf(
        "ubuntu_regular" to FontWeight.Normal,
        "ubuntu_medium" to FontWeight.Medium,
        "ubuntu_bold" to FontWeight.Bold,
    ).mapNotNull { (name, weight) -> fontId(context, name).takeIf { it != 0 }?.let { Font(it, weight) } }
    return if (fonts.isEmpty()) FontFamily.SansSerif else FontFamily(fonts)
}

private fun ubuntuMonoFamily(context: Context): FontFamily =
    fontId(context, "ubuntu_mono_regular").takeIf { it != 0 }?.let { FontFamily(Font(it, FontWeight.Normal)) }
        ?: FontFamily.Monospace

@Composable
fun FastControlTheme(
    darkTheme: Boolean = isSystemInDarkTheme(),
    content: @Composable () -> Unit,
) {
    val context = LocalContext.current.applicationContext
    val colors = if (darkTheme) FcDarkColors else FcLightColors
    val type = remember(context) { fcTypography(ubuntuFamily(context), ubuntuMonoFamily(context)) }
    val base = if (darkTheme) darkColorScheme() else lightColorScheme()
    val scheme = base.copy(
        primary = colors.ink,
        onPrimary = colors.onInk,
        background = colors.bg,
        onBackground = colors.ink,
        surface = colors.surface,
        onSurface = colors.ink,
        surfaceVariant = colors.raised,
        onSurfaceVariant = colors.muted,
        outline = colors.line,
        error = colors.error,
        onError = colors.onInk,
    )
    MaterialTheme(colorScheme = scheme) {
        CompositionLocalProvider(
            LocalFcColors provides colors,
            LocalFcType provides type,
            LocalTextSelectionColors provides TextSelectionColors(colors.ink, colors.high),
            content = content,
        )
    }
}

/** Live Screen always uses the dark palette, whatever the system theme is. */
@Composable
internal fun FcDarkSurface(content: @Composable () -> Unit) {
    CompositionLocalProvider(LocalFcColors provides FcDarkColors, content = content)
}

/** The web icon set: 24 unit box, 1.7 stroke, round caps and joins. */
internal object FcIcons {
    private fun icon(name: String, path: String): ImageVector = ImageVector.Builder(
        name = name,
        defaultWidth = 24.dp,
        defaultHeight = 24.dp,
        viewportWidth = 24f,
        viewportHeight = 24f,
    ).addPath(
        pathData = addPathNodes(path),
        pathFillType = PathFillType.NonZero,
        stroke = SolidColor(Color.Black),
        strokeLineWidth = 1.7f,
        strokeLineCap = StrokeCap.Round,
        strokeLineJoin = StrokeJoin.Round,
    ).build()

    val Back by lazy { icon("Back", "M15 5l-7 7 7 7") }
    val Down by lazy { icon("Down", "M6 9l6 6 6-6") }
    val Up by lazy { icon("Up", "M6 15l6-6 6 6") }
    val Close by lazy { icon("Close", "M6 6l12 12M18 6L6 18") }
    val Check by lazy { icon("Check", "M5 12l5 5 9-10") }
    val Rotate by lazy { icon("Rotate", "M9 3h6a2 2 0 0 1 2 2v14a2 2 0 0 1-2 2h-6a2 2 0 0 1-2-2v-14a2 2 0 0 1 2-2zM20 8a9 9 0 0 1 0 8M4 16a9 9 0 0 1 0-8") }
    val Phone by lazy { icon("Phone", "M5 4h4l2 5-2.5 1.5a11 11 0 0 0 5 5L15 13l5 2v4a2 2 0 0 1-2 2A16 16 0 0 1 3 6a2 2 0 0 1 2-2z") }
    val PhoneEnd by lazy { icon("PhoneEnd", "M3 14c5-5 13-5 18 0l-2.5 3-4-1.5V13a13 13 0 0 0-5 0v2.5l-4 1.5z") }
    val Controls by lazy { icon("Controls", "M4 7h9M17 7h3M15 5v4M4 17h3M11 17h9M9 15v4") }
    val Command by lazy { icon("Command", "M9 9h6v6h-6zM9 9V6.5A2.5 2.5 0 1 0 6.500 9H9M15 9h2.5A2.5 2.5 0 1 0 15 6.500V9M15 15v2.5A2.5 2.5 0 1 0 17.500 15H15M9 15H6.500A2.5 2.5 0 1 0 9 17.500V15") }
    val Control by lazy { icon("Control", "M6 14l6-6 6 6") }
    val Option by lazy { icon("Option", "M4 6h5l6 12h5M14 6h6") }
    val Shift by lazy { icon("Shift", "M12 4L4 12h4.500v7h7v-7H20z") }
    val Escape by lazy { icon("Escape", "M12 5a7.500 7.500 0 1 1-7 7M12.500 12.500l-8-8M4.500 9V4.500H9") }
    val Tab by lazy { icon("Tab", "M3 12h13M11 7l5 5-5 5M20 6v12") }
    val Left by lazy { icon("Left", "M20 12H4M10 6l-6 6 6 6") }
    val Right by lazy { icon("Right", "M4 12h16M14 6l6 6-6 6") }
    val ArrowUp by lazy { icon("ArrowUp", "M12 20V4M6 10l6-6 6 6") }
    val ArrowDown by lazy { icon("ArrowDown", "M12 4v16M6 14l6 6 6-6") }
    val Delete by lazy { icon("Delete", "M9 5h11a1 1 0 0 1 1 1v12a1 1 0 0 1-1 1H9l-6-7zM12 9.500l5 5M17 9.500l-5 5") }
    val Return by lazy { icon("Return", "M20 5v6a3 3 0 0 1-3 3H4M9 9l-5 5 5 5") }
    val Keyboard by lazy { icon("Keyboard", "M4 6h16a1 1 0 0 1 1 1v10a1 1 0 0 1-1 1H4a1 1 0 0 1-1-1V7a1 1 0 0 1 1-1zM7 10h.01M11 10h.01M15 10h.01M18 10h.01M8 14h8") }
    val Mic by lazy { icon("Mic", "M12 2a3 3 0 0 1 3 3v6a3 3 0 0 1-6 0V5a3 3 0 0 1 3-3zM5 10v2a7 7 0 0 0 14 0v-2M12 19v3M8 22h8") }
    val Stop by lazy { icon("Stop", "M7 7h10v10H7z") }
    val Photo by lazy { icon("Photo", "M6 3h12a3 3 0 0 1 3 3v12a3 3 0 0 1-3 3H6a3 3 0 0 1-3-3V6a3 3 0 0 1 3-3zM3 16l5-5 4 4 3-3 6 6M8 8h.01") }
    val Crop by lazy { icon("Crop", "M4 9V5a1 1 0 0 1 1-1h4M15 4h4a1 1 0 0 1 1 1v4M20 15v4a1 1 0 0 1-1 1h-4M9 20H5a1 1 0 0 1-1-1v-4") }
    val Paste by lazy { icon("Paste", "M9 4H6a1 1 0 0 0-1 1v15a1 1 0 0 0 1 1h12a1 1 0 0 0 1-1V5a1 1 0 0 0-1-1h-3M9 3h6v3H9z") }
    val Space by lazy { icon("Space", "M5 10v5h14v-5") }
    val Sun by lazy { icon("Sun", "M12 7a5 5 0 1 0 0 10a5 5 0 1 0 0-10zM12 2v2M12 20v2M4.93 4.93l1.41 1.41M17.66 17.66l1.41 1.41M2 12h2M20 12h2M4.93 19.07l1.41-1.41M17.66 6.34l1.41-1.41") }
    val Refresh by lazy { icon("Refresh", "M20 8a8 8 0 1 0 .2 7M20 3v5h-5") }
}

@Composable
internal fun FcIcon(icon: ImageVector, tint: Color, size: Dp = 22.dp, modifier: Modifier = Modifier) {
    Image(
        painter = rememberVectorPainter(icon),
        contentDescription = null,
        colorFilter = ColorFilter.tint(tint),
        modifier = modifier.size(size),
    )
}

@Composable
internal fun FcText(
    text: String,
    style: TextStyle,
    modifier: Modifier = Modifier,
    color: Color = Fc.colors.ink,
    maxLines: Int = Int.MAX_VALUE,
) {
    BasicText(text = text, modifier = modifier, style = style.copy(color = color), maxLines = maxLines, overflow = TextOverflow.Ellipsis)
}

/** One 48dp icon target. [active] fills subtly or with ink when [activeContainer] is specified. */
@Composable
internal fun FcIconButton(
    icon: ImageVector,
    label: String,
    onClick: () -> Unit,
    modifier: Modifier = Modifier,
    active: Boolean = false,
    enabled: Boolean = true,
    tint: Color = Fc.colors.ink,
    activeContainer: Color = Fc.colors.ink,
    activeTint: Color = Fc.colors.onInk,
) {
    val source = remember { MutableInteractionSource() }
    val pressed by source.collectIsPressedAsState()
    val fill = when {
        active -> activeContainer
        pressed -> Fc.colors.high
        else -> Color.Transparent
    }
    Box(
        modifier = modifier
            .size(FcTouchTarget)
            .clip(CircleShape)
            .clickable(source, indication = null, enabled = enabled, role = Role.Button, onClick = onClick)
            .semantics { contentDescription = label },
        contentAlignment = Alignment.Center,
    ) {
        Box(Modifier.size(40.dp).background(fill, CircleShape), contentAlignment = Alignment.Center) {
            FcIcon(icon, tint = if (active) activeTint else if (enabled) tint else Fc.colors.faint)
        }
    }
}

/**
 * One 48dp icon target supporting single tap and smooth press-and-hold key repeat
 * (for example, Backspace / Delete on the Live Screen bottom dock).
 */
@Composable
internal fun FcRepeatingIconButton(
    icon: ImageVector,
    label: String,
    onTrigger: () -> Unit,
    initialDelayMs: Long,
    repeatIntervalMs: Long,
    modifier: Modifier = Modifier,
    tint: Color = Fc.colors.ink,
) {
    val view = LocalView.current
    val scope = rememberCoroutineScope()
    val currentTrigger by rememberUpdatedState(onTrigger)
    var pressed by remember { mutableStateOf(false) }
    val fill = if (pressed) Fc.colors.high else Color.Transparent

    Box(
        modifier = modifier
            .size(FcTouchTarget)
            .clip(CircleShape)
            .semantics {
                role = Role.Button
                contentDescription = label
                onClick {
                    currentTrigger()
                    true
                }
            }
            .pointerInput(initialDelayMs, repeatIntervalMs) {
                detectTapGestures(
                    onPress = {
                        pressed = true
                        var repeated = false
                        val repeatJob = scope.launch {
                            delay(initialDelayMs)
                            repeated = true
                            view.performHapticFeedback(HapticFeedbackConstants.KEYBOARD_TAP)
                            while (true) {
                                currentTrigger()
                                delay(repeatIntervalMs)
                            }
                        }
                        val released = try {
                            tryAwaitRelease()
                        } finally {
                            repeatJob.cancel()
                            pressed = false
                        }
                        if (released && !repeated) {
                            view.performHapticFeedback(HapticFeedbackConstants.KEYBOARD_TAP)
                            currentTrigger()
                        }
                    },
                )
            },
        contentAlignment = Alignment.Center,
    ) {
        Box(Modifier.size(40.dp).background(fill, CircleShape), contentAlignment = Alignment.Center) {
            FcIcon(icon, tint = tint)
        }
    }
}

/** Flat floating surface with one hairline. Taps in its gaps never reach the Mac. */
@Composable
internal fun Modifier.fcFloating(shape: RoundedCornerShape = FcRadius.Full): Modifier = this
    .clip(shape)
    .background(Fc.colors.surface)
    .border(1.dp, Fc.colors.high, shape)
    .pointerInput(Unit) {
        awaitPointerEventScope { while (true) awaitPointerEvent() }
    }
