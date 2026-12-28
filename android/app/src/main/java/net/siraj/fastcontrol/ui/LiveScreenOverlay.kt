package net.siraj.fastcontrol.ui

import android.annotation.SuppressLint
import android.view.SurfaceHolder
import android.view.SurfaceView
import android.view.View
import androidx.activity.BackEventCompat
import androidx.activity.compose.PredictiveBackHandler
import androidx.compose.animation.AnimatedVisibility
import androidx.compose.animation.core.tween
import androidx.compose.animation.fadeIn
import androidx.compose.animation.fadeOut
import androidx.compose.foundation.Canvas
import androidx.compose.foundation.Image
import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.BoxWithConstraints
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.WindowInsets
import androidx.compose.foundation.layout.displayCutoutPadding
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.ime
import androidx.compose.foundation.layout.imePadding
import androidx.compose.foundation.layout.navigationBarsPadding
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.statusBarsPadding
import androidx.compose.foundation.layout.widthIn
import androidx.compose.foundation.systemGestureExclusion
import androidx.compose.foundation.text.BasicTextField
import androidx.compose.foundation.text.KeyboardOptions
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableLongStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.rememberUpdatedState
import androidx.compose.runtime.setValue
import androidx.compose.runtime.snapshotFlow
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.alpha
import androidx.compose.ui.draw.clipToBounds
import androidx.compose.ui.focus.FocusRequester
import androidx.compose.ui.focus.focusRequester
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.geometry.Rect
import androidx.compose.ui.graphics.Brush
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.asImageBitmap
import androidx.compose.ui.graphics.drawscope.Stroke
import androidx.compose.ui.graphics.graphicsLayer
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.layout.ContentScale
import androidx.compose.ui.layout.layout
import androidx.compose.ui.layout.onSizeChanged
import androidx.compose.ui.platform.LocalDensity
import androidx.compose.ui.platform.LocalSoftwareKeyboardController
import androidx.compose.ui.semantics.LiveRegionMode
import androidx.compose.ui.semantics.contentDescription
import androidx.compose.ui.semantics.liveRegion
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.text.TextRange
import androidx.compose.ui.text.input.KeyboardCapitalization
import androidx.compose.ui.text.input.TextFieldValue
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.unit.Constraints
import androidx.compose.ui.unit.dp
import androidx.compose.ui.viewinterop.AndroidView
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.delay
import kotlinx.coroutines.launch
import net.siraj.fastcontrol.input.MacKeyMap
import net.siraj.fastcontrol.input.VideoCoordinateMapper
import net.siraj.fastcontrol.input.VideoRect
import net.siraj.fastcontrol.session.ScreenOverlayCallbacks
import net.siraj.fastcontrol.session.ScreenOverlayState
import net.siraj.fastcontrol.session.ScreenPhase
import kotlin.math.roundToInt

private const val IME_SENTINEL = " "
private const val IME_BUFFER_LIMIT = 64
private val BackSwipeZone = 240.dp
private val BackDragLimit = 48.dp

private enum class OpenPanel { NONE, KEYS, CONTROLS }

/**
 * Native Live Screen above the web view.
 *
 * Bottom to top: video surface, opaque shade, last-frame poster, cursor highlight, controls.
 * [onWebViewTransition] receives the web view's alpha and its horizontal offset in pixels.
 * At rest it is called with (1, 0).
 */
@Composable
fun LiveScreenOverlay(
    state: ScreenOverlayState,
    callbacks: ScreenOverlayCallbacks,
    onWebViewTransition: (alpha: Float, translationXPx: Float) -> Unit,
    modifier: Modifier = Modifier,
) {
    val moveWebView by rememberUpdatedState(onWebViewTransition)
    val motion = remember { ScreenTransitionState { alpha, x -> moveWebView(alpha, x) } }
    val axisPx = with(LocalDensity.current) { FcMotion.AXIS_DP.dp.toPx() }
    var mounted by remember { mutableStateOf(false) }
    var entered by remember { mutableStateOf(false) }

    LaunchedEffect(state.visible) {
        entered = false
        if (state.visible) {
            mounted = true
            motion.enter(axisPx)
            entered = true
        } else if (mounted) {
            motion.leave(axisPx)
            mounted = false
        }
    }
    // The poster stays up until a real frame is on screen, and comes back while reconnecting.
    LaunchedEffect(entered, state.firstFrameRendered) {
        when {
            !entered -> Unit
            state.firstFrameRendered -> motion.reveal()
            else -> motion.cover()
        }
    }
    DisposableEffect(Unit) { onDispose { if (mounted) motion.reset() } }
    if (!mounted) return

    FcDarkSurface { LiveScreenContent(state, callbacks, motion, modifier) }
}

@Composable
private fun LiveScreenContent(
    state: ScreenOverlayState,
    callbacks: ScreenOverlayCallbacks,
    motion: ScreenTransitionState,
    modifier: Modifier,
) {
    val scope = rememberCoroutineScope()
    val density = LocalDensity.current
    val keyboard = LocalSoftwareKeyboardController.current
    val focus = remember { FocusRequester() }
    val topPosition = remember { BarPosition(fromTop = true) }
    val bottomPosition = remember { BarPosition(fromTop = false) }
    var panel by remember { mutableStateOf(OpenPanel.NONE) }
    var topOpen by remember { mutableStateOf(true) }
    var bottomOpen by remember { mutableStateOf(true) }
    var typing by remember { mutableStateOf(false) }
    var latched by remember { mutableIntStateOf(0) }
    var croppedWindowId by remember { mutableLongStateOf(0L) }
    val live = state.phase == ScreenPhase.LIVE && state.firstFrameRendered

    // A latched modifier applies to the next key only.
    fun sendKey(code: Int, modifiers: Int) {
        callbacks.onSendKey(code, modifiers or latched)
        latched = 0
    }
    fun sendText(text: String) {
        val mapped = if (latched != 0 && text.length == 1) MacKeyMap.charToMacKey(text[0]) else null
        if (mapped != null) sendKey(mapped.first, mapped.second) else callbacks.onSendText(text)
    }

    LaunchedEffect(typing) {
        if (typing) {
            runCatching { focus.requestFocus() }
            keyboard?.show()
        } else {
            keyboard?.hide()
        }
    }
    val ime = WindowInsets.ime
    LaunchedEffect(ime, density) {
        var wasOpen = false
        snapshotFlow { ime.getBottom(density) > 0 }.collect { open ->
            if (wasOpen && !open) typing = false
            wasOpen = open
        }
    }

    // Back closes the keyboard or an open panel first, then leaves Live Screen.
    val dragPx = with(density) { BackDragLimit.toPx() }
    PredictiveBackHandler(enabled = state.visible) { events ->
        val closesPanel = typing || panel != OpenPanel.NONE
        try {
            events.collect { event ->
                if (!closesPanel) motion.dragTo(event.progress, event.swipeEdge == BackEventCompat.EDGE_LEFT, dragPx)
            }
        } catch (cancelled: CancellationException) {
            if (!closesPanel) scope.launch { motion.cancelDrag(live) }
            throw cancelled
        }
        when {
            typing -> typing = false
            panel != OpenPanel.NONE -> panel = OpenPanel.NONE
            else -> callbacks.onBack()
        }
    }

    BoxWithConstraints(
        modifier = modifier
            .fillMaxSize()
            .clipToBounds()
            // Nothing under Live Screen may receive a touch, even during the transition.
            .pointerInput(Unit) { awaitPointerEventScope { while (true) awaitPointerEvent() } }
            .onSizeChanged {
                topPosition.areaWidth = it.width
                topPosition.areaHeight = it.height
                bottomPosition.areaWidth = it.width
                bottomPosition.areaHeight = it.height
            },
    ) {
        val width = constraints.maxWidth
        val height = constraints.maxHeight
        val popoverHeight = maxHeight * 0.6f
        val short = maxHeight < 480.dp
        val video = remember(width, height, state.videoWidth, state.videoHeight) {
            val known = state.videoWidth > 0 && state.videoHeight > 0
            VideoCoordinateMapper.computeLetterboxRect(
                width.toFloat(),
                height.toFloat(),
                if (known) state.videoWidth else 16,
                if (known) state.videoHeight else 10,
            )
        }

        if (motion.surfaceAllowed) {
            Box(Modifier.fillMaxSize().background(FcCanvas))
            VideoSurface(state, video, width, height, callbacks)
            TouchLayer(callbacks)
        }
        Box(Modifier.fillMaxSize().graphicsLayer { alpha = motion.shadeAlpha }.background(FcCanvas))
        state.posterBitmap?.takeIf { !it.isRecycled }?.let { poster ->
            Image(
                bitmap = remember(poster) { poster.asImageBitmap() },
                contentDescription = null,
                contentScale = ContentScale.Fit,
                modifier = Modifier.fillMaxSize().graphicsLayer {
                    alpha = motion.coverAlpha
                    translationX = motion.coverX
                },
            )
        }
        if (live && state.cursorHighlight && state.cursorVisible) CursorHighlight(state, video)

        ImeReceiver(focus, onDelete = { sendKey(MacKeyMap.KVK_DELETE, 0) }, onReturn = { sendKey(MacKeyMap.KVK_RETURN, 0) }, onText = { sendText(it) })
        CenterStatus(state, callbacks, Modifier.align(Alignment.Center))

        AnimatedVisibility(
            visible = motion.controlsAllowed,
            enter = fadeIn(tween(if (FcMotion.enabled()) FcMotion.REVEAL_MS else 0, easing = FcMotion.Enter)),
            exit = fadeOut(tween(if (FcMotion.enabled()) FcMotion.FADE_OUT_MS else 0, easing = FcMotion.Exit)),
            modifier = Modifier.fillMaxSize(),
        ) {
            Box(Modifier.fillMaxSize()) {
                Column(
                    modifier = Modifier.align(Alignment.TopCenter).fillMaxWidth().statusBarsPadding().displayCutoutPadding().padding(FcSpace.S2),
                    horizontalAlignment = Alignment.CenterHorizontally,
                    verticalArrangement = Arrangement.spacedBy(FcSpace.S2),
                ) {
                    TopControlBar(
                        state = state,
                        expanded = topOpen,
                        controlsOpen = panel == OpenPanel.CONTROLS,
                        onExpand = { topOpen = it; if (!it && panel == OpenPanel.CONTROLS) panel = OpenPanel.NONE },
                        onToggleControls = { typing = false; panel = if (panel == OpenPanel.CONTROLS) OpenPanel.NONE else OpenPanel.CONTROLS },
                        callbacks = callbacks,
                        modifier = Modifier.movable(topPosition),
                    )
                    if (state.voiceCallActive) {
                        VoiceCallBar(state.voiceCallText, state.voiceCallRunning, state.voiceCallListening, callbacks::onToggleVoiceCall)
                    }
                    if (panel == OpenPanel.CONTROLS) {
                        ControlsPopover(state, croppedWindowId, onCrop = { id -> croppedWindowId = id; callbacks.onFocusWindow(id, id != 0L) }, callbacks, popoverHeight)
                    } else if (state.zoomScale > 1.02f) {
                        TextAction("Reset Zoom", Modifier.fcFloating(FcRadius.Md), onClick = callbacks::onResetZoom)
                    }
                }
                Column(
                    modifier = Modifier.align(Alignment.BottomCenter).fillMaxWidth().navigationBarsPadding().displayCutoutPadding().imePadding().padding(FcSpace.S2),
                    horizontalAlignment = Alignment.CenterHorizontally,
                    verticalArrangement = Arrangement.spacedBy(FcSpace.S2),
                ) {
                    state.shareNotice?.takeIf { it.isNotBlank() }?.let { notice ->
                        FcText(
                            text = notice,
                            style = Fc.type.bodyMedium,
                            modifier = Modifier.fcFloating(FcRadius.Md).padding(horizontal = FcSpace.S4, vertical = FcSpace.S3).semantics { liveRegion = LiveRegionMode.Polite },
                        )
                    }
                    if (panel == OpenPanel.KEYS && !(short && typing)) {
                        MacKeysTray(latched, onLatch = { latched = latched xor it }, onKey = { code, modifiers -> sendKey(code, modifiers) }, onSymbol = { sendText(it.toString()) }, onText = callbacks::onSendText)
                    }
                    BottomControlBar(
                        expanded = bottomOpen,
                        keysOpen = panel == OpenPanel.KEYS,
                        keyboardOpen = typing,
                        dictating = state.dictating,
                        latched = latched != 0,
                        onExpand = { bottomOpen = it; if (!it) { typing = false; if (panel == OpenPanel.KEYS) panel = OpenPanel.NONE } },
                        onToggleKeys = { if (short) typing = false; panel = if (panel == OpenPanel.KEYS) OpenPanel.NONE else OpenPanel.KEYS },
                        onToggleKeyboard = { typing = !typing; if (panel == OpenPanel.CONTROLS) panel = OpenPanel.NONE },
                        onReturn = { sendKey(MacKeyMap.KVK_RETURN, 0) },
                        callbacks = callbacks,
                        modifier = Modifier.movable(bottomPosition),
                    )
                }
            }
        }
    }
}

/** The only video view. It is letterboxed and zoomed, and never faded or slid. */
@Composable
private fun VideoSurface(state: ScreenOverlayState, video: VideoRect, width: Int, height: Int, callbacks: ScreenOverlayCallbacks) {
    val current by rememberUpdatedState(callbacks)
    Box(
        Modifier.fillMaxSize().graphicsLayer {
            scaleX = state.zoomScale
            scaleY = state.zoomScale
            translationX = state.zoomPanX
            translationY = state.zoomPanY
        },
    ) {
        AndroidView(
            modifier = Modifier.layout { measurable, _ ->
                val placeable = measurable.measure(Constraints.fixed(video.width.roundToInt().coerceAtLeast(1), video.height.roundToInt().coerceAtLeast(1)))
                layout(width, height) { placeable.place(video.left.roundToInt(), video.top.roundToInt()) }
            },
            factory = { context ->
                SurfaceView(context).apply {
                    holder.addCallback(object : SurfaceHolder.Callback {
                        override fun surfaceCreated(holder: SurfaceHolder) {
                            holder.surface.takeIf { it.isValid }?.let { current.onAttachSurface(it) }
                        }

                        override fun surfaceChanged(holder: SurfaceHolder, format: Int, width: Int, height: Int) = Unit
                        override fun surfaceDestroyed(holder: SurfaceHolder) = current.onDetachSurface()
                    })
                }
            },
        )
    }
}

/**
 * Edge drags above the bottom 240dp belong to the Mac. Android lifts its 200dp exclusion
 * limit only while the navigation bar is hidden in sticky immersive mode.
 */
@SuppressLint("ClickableViewAccessibility")
@Composable
private fun TouchLayer(callbacks: ScreenOverlayCallbacks) {
    val current by rememberUpdatedState(callbacks)
    val zonePx = with(LocalDensity.current) { BackSwipeZone.toPx() }
    AndroidView(
        modifier = Modifier
            .fillMaxSize()
            .systemGestureExclusion { Rect(0f, 0f, it.size.width.toFloat(), (it.size.height - zonePx).coerceAtLeast(0f)) }
            .semantics { contentDescription = "Mac Screen" },
        factory = { context ->
            View(context).apply { setOnTouchListener { view, event -> current.onTouchMotion(event, view.width, view.height) } }
        },
    )
}

/** Soft halo with a hollow center, so the real Mac pointer stays sharp. */
@Composable
private fun CursorHighlight(state: ScreenOverlayState, video: VideoRect) {
    Canvas(Modifier.fillMaxSize()) {
        val middle = Offset(size.width / 2f, size.height / 2f)
        val point = Offset(video.left + state.cursorNormX * video.width, video.top + state.cursorNormY * video.height)
        val center = (point - middle) * state.zoomScale + middle + Offset(state.zoomPanX, state.zoomPanY)
        val radius = 14.dp.toPx()
        drawCircle(
            brush = Brush.radialGradient(0f to Color.Transparent, 0.35f to Color.White.copy(alpha = 0.34f), 1f to Color.Transparent, center = center, radius = radius),
            radius = radius,
            center = center,
        )
        drawCircle(color = Color.Black.copy(alpha = 0.35f), radius = 7.dp.toPx(), center = center, style = Stroke(1.dp.toPx()))
    }
}

/** Nothing shows for the first 400ms, so a fast connection never flashes a spinner. */
@Composable
private fun CenterStatus(state: ScreenOverlayState, callbacks: ScreenOverlayCallbacks, modifier: Modifier) {
    val waiting = state.visible && !state.firstFrameRendered && state.phase != ScreenPhase.FAILED && state.phase != ScreenPhase.CLOSING
    var late by remember { mutableStateOf(false) }
    LaunchedEffect(waiting) {
        late = false
        if (waiting) {
            delay(FcMotion.SPINNER_DELAY_MS)
            late = true
        }
    }
    if (state.phase == ScreenPhase.FAILED && state.visible) {
        Column(
            modifier = modifier.padding(FcSpace.S6).widthIn(max = 344.dp).fcFloating(FcRadius.Lg).padding(FcSpace.S4),
            horizontalAlignment = Alignment.CenterHorizontally,
            verticalArrangement = Arrangement.spacedBy(FcSpace.S4),
        ) {
            FcText(state.errorMessage.ifBlank { "Live Screen Could Not Connect" }, Fc.type.body.copy(textAlign = TextAlign.Center))
            TextAction("Retry", Modifier.fillMaxWidth(), primary = true, onClick = callbacks::onRetry)
        }
    } else if (late) {
        CircularProgressIndicator(
            modifier = modifier.size(24.dp).semantics { contentDescription = "Connecting To ${state.hostName.ifBlank { "Mac" }}" },
            color = Fc.colors.ink,
            trackColor = Fc.colors.high,
            strokeWidth = 2.dp,
        )
    }
}

/**
 * Invisible field that turns soft keyboard edits into Mac key presses. It sends the difference
 * between edits, so composing and swipe keyboards work. The sentinel lets Delete fire when empty.
 */
@Composable
private fun ImeReceiver(focus: FocusRequester, onDelete: () -> Unit, onReturn: () -> Unit, onText: (String) -> Unit) {
    val empty = remember { TextFieldValue(IME_SENTINEL, TextRange(IME_SENTINEL.length)) }
    var buffer by remember { mutableStateOf(empty) }
    BasicTextField(
        value = buffer,
        onValueChange = { next ->
            val before = buffer.text
            val after = next.text
            if (after != before) {
                val shared = before.commonPrefixWith(after).length
                repeat(before.length - shared) { onDelete() }
                after.substring(shared).split('\n').forEachIndexed { index, line ->
                    if (index > 0) onReturn()
                    if (line.isNotEmpty()) onText(line)
                }
            }
            val restart = after.isEmpty() || '\n' in after || (after.length > IME_BUFFER_LIMIT && after.endsWith(' '))
            buffer = if (restart) empty else next
        },
        keyboardOptions = KeyboardOptions(capitalization = KeyboardCapitalization.None, autoCorrectEnabled = false),
        modifier = Modifier.size(1.dp).alpha(0f).focusRequester(focus),
    )
}
