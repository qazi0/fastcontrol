package net.siraj.fastcontrol.ui

import android.annotation.SuppressLint
import android.os.SystemClock
import android.view.MotionEvent
import android.view.SurfaceHolder
import android.view.SurfaceView
import android.view.View
import androidx.activity.BackEventCompat
import androidx.activity.compose.PredictiveBackHandler
import androidx.compose.animation.core.Animatable
import androidx.compose.animation.core.FastOutSlowInEasing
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
import androidx.compose.foundation.layout.WindowInsetsSides
import androidx.compose.foundation.layout.displayCutout
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.ime
import androidx.compose.foundation.layout.navigationBars
import androidx.compose.foundation.layout.only
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.statusBars
import androidx.compose.foundation.layout.union
import androidx.compose.foundation.layout.widthIn
import androidx.compose.foundation.layout.windowInsetsPadding
import androidx.compose.foundation.systemGestureExclusion
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableFloatStateOf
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
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.geometry.Rect
import androidx.compose.ui.graphics.Brush
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.TransformOrigin
import androidx.compose.ui.graphics.asImageBitmap
import androidx.compose.ui.graphics.drawscope.Stroke
import androidx.compose.ui.graphics.graphicsLayer
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.layout.ContentScale
import androidx.compose.ui.layout.layout
import androidx.compose.ui.layout.onSizeChanged
import androidx.compose.ui.platform.LocalDensity
import androidx.compose.ui.semantics.LiveRegionMode
import androidx.compose.ui.semantics.contentDescription
import androidx.compose.ui.semantics.liveRegion
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.unit.Constraints
import androidx.compose.ui.unit.dp
import androidx.compose.ui.viewinterop.AndroidView
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.Job
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.launch
import net.siraj.fastcontrol.input.MacKeyMap
import net.siraj.fastcontrol.input.RemoteInputDispatcher
import net.siraj.fastcontrol.input.RemoteKeyboardCallbacks
import net.siraj.fastcontrol.input.RemoteKeyboardSinkView
import net.siraj.fastcontrol.input.VideoCoordinateMapper
import net.siraj.fastcontrol.input.VideoRect
import net.siraj.fastcontrol.input.ViewportTransform
import net.siraj.fastcontrol.session.ScreenOverlayCallbacks
import net.siraj.fastcontrol.session.ScreenOverlayState
import net.siraj.fastcontrol.session.ScreenPhase
import net.siraj.fastcontrol.session.pasteModifierForPlatform
import kotlin.math.abs
import kotlin.math.roundToInt

private const val SURFACE_IDR_THROTTLE_MS = 300L
private val BackSwipeZone = 240.dp
private val BackDragLimit = 48.dp

private enum class OpenPanel { NONE, KEYS, CONTROLS }

internal data class LiveScreenChromeDecision(
    val showKeysTray: Boolean,
    val dockInColumn: Boolean,
    val canStackKeysWithIme: Boolean,
)

/**
 * Pure layout decision ensuring the remote video viewport always sits cleanly above the
 * open Command tray, bottom dock, and Android IME with at least 140dp of unobstructed video.
 */
internal fun decideLiveScreenChrome(
    totalHeightDp: Float,
    imeHeightDp: Float,
    keysRequested: Boolean,
    bottomBarExpanded: Boolean,
    keyboardOpen: Boolean,
): LiveScreenChromeDecision {
    val imeActive = imeHeightDp > 0f || keyboardOpen
    val minViewportDp = 140f
    val dockAllowanceDp = 64f
    val keysTrayAllowanceDp = 216f
    val estimatedImeDp = if (imeHeightDp > 0f) imeHeightDp else 260f
    val canStackKeysWithIme =
        (totalHeightDp - estimatedImeDp - dockAllowanceDp - keysTrayAllowanceDp) >= minViewportDp
    val showKeysTray = keysRequested && (!imeActive || canStackKeysWithIme)
    val dockInColumn = bottomBarExpanded || showKeysTray || imeActive
    return LiveScreenChromeDecision(
        showKeysTray = showKeysTray,
        dockInColumn = dockInColumn,
        canStackKeysWithIme = canStackKeysWithIme,
    )
}

/**
 * Native Live Screen above the web view.
 *
 * Bottom to top: video surface, opaque shade, last-frame poster, draw-phase cursor highlight, controls.
 * Cursor and pinch-zoom updates arrive via dedicated draw-phase flows so 120Hz mouse movement
 * triggers zero Compose recompositions of the video surface or HUD controls.
 */
@Composable
fun LiveScreenOverlay(
    state: ScreenOverlayState,
    cursorPacked: StateFlow<Long>,
    viewportTransform: StateFlow<ViewportTransform>,
    cursorClickSeq: StateFlow<Long>,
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
    LaunchedEffect(entered, state.firstFrameRendered) {
        when {
            !entered -> Unit
            state.firstFrameRendered -> motion.reveal()
            else -> motion.cover()
        }
    }
    DisposableEffect(Unit) { onDispose { if (mounted) motion.reset() } }
    if (!mounted) return

    FcDarkSurface {
        LiveScreenContent(
            state = state,
            cursorPacked = cursorPacked,
            viewportTransform = viewportTransform,
            cursorClickSeq = cursorClickSeq,
            callbacks = callbacks,
            motion = motion,
            modifier = modifier,
        )
    }
}

@Composable
private fun LiveScreenContent(
    state: ScreenOverlayState,
    cursorPacked: StateFlow<Long>,
    viewportTransform: StateFlow<ViewportTransform>,
    cursorClickSeq: StateFlow<Long>,
    callbacks: ScreenOverlayCallbacks,
    motion: ScreenTransitionState,
    modifier: Modifier,
) {
    val scope = rememberCoroutineScope()
    val density = LocalDensity.current
    val currentCallbacks by rememberUpdatedState(callbacks)
    val currentHostPlatform by rememberUpdatedState(state.hostPlatform)
    val topPosition = remember { BarPosition(fromTop = true) }
    var panel by remember { mutableStateOf(OpenPanel.NONE) }
    var topOpen by remember { mutableStateOf(true) }
    var bottomOpen by remember { mutableStateOf(true) }
    var typing by remember { mutableStateOf(false) }
    var keyboardRequestSeq by remember { mutableIntStateOf(0) }
    var latched by remember { mutableIntStateOf(0) }
    var croppedWindowId by remember { mutableLongStateOf(0L) }
    var keyboardSinkView by remember { mutableStateOf<RemoteKeyboardSinkView?>(null) }
    val live = state.phase == ScreenPhase.LIVE && state.firstFrameRendered

    val inputDispatcher = remember {
        RemoteInputDispatcher(
            hostPlatformProvider = { currentHostPlatform },
            onSendKey = { code, modifiers -> currentCallbacks.onSendKey(code, modifiers) },
            onSendText = { text -> currentCallbacks.onSendText(text) },
            onPasteShortcut = { currentCallbacks.onPasteClipboard() },
        )
    }

    fun syncLatched() {
        latched = inputDispatcher.latchedModifiers
    }

    fun sendKey(code: Int, modifiers: Int, resetIme: Boolean = false) {
        inputDispatcher.dispatchKey(code, modifiers)
        syncLatched()
        if (resetIme) {
            keyboardSinkView?.resetComposingState(keepKeyboardOpen = typing)
        }
    }

    fun sendText(text: String, resetIme: Boolean = false) {
        inputDispatcher.dispatchText(text)
        syncLatched()
        if (resetIme) {
            keyboardSinkView?.resetComposingState(keepKeyboardOpen = typing)
        }
    }

    fun toggleLatch(bit: Int) {
        latched = inputDispatcher.toggleLatch(bit)
    }

    val ime = WindowInsets.ime
    val imeBottomPx = ime.getBottom(density)
    val imeVisible = imeBottomPx > 0
    val imeHeightDp = with(density) { imeBottomPx.toDp().value }

    LaunchedEffect(typing, keyboardRequestSeq, keyboardSinkView) {
        val sink = keyboardSinkView ?: return@LaunchedEffect
        if (typing) {
            sink.showKeyboard()
        } else {
            sink.hideKeyboard()
        }
    }

    DisposableEffect(Unit) {
        onDispose {
            keyboardSinkView?.hideKeyboard()
            inputDispatcher.clearLatch()
        }
    }

    LaunchedEffect(ime, density) {
        var wasOpen = false
        snapshotFlow { ime.getBottom(density) > 0 }.collect { open ->
            if (wasOpen && !open) {
                typing = false
            }
            wasOpen = open
        }
    }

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
            .background(FcCanvas)
            .clipToBounds()
            .pointerInput(Unit) { awaitPointerEventScope { while (true) awaitPointerEvent() } },
    ) {
        val chrome = decideLiveScreenChrome(
            totalHeightDp = maxHeight.value,
            imeHeightDp = imeHeightDp,
            keysRequested = panel == OpenPanel.KEYS,
            bottomBarExpanded = bottomOpen,
            keyboardOpen = typing,
        )

        RemoteKeyboardSink(
            onSinkReady = { keyboardSinkView = it },
            onDelete = { sendKey(MacKeyMap.KVK_DELETE, 0) },
            onForwardDelete = { sendKey(MacKeyMap.KVK_FORWARD_DELETE, 0) },
            onReturn = { sendKey(MacKeyMap.KVK_RETURN, 0) },
            onKey = { code, mods -> sendKey(code, mods) },
            onText = { text -> sendText(text) },
        )

        Column(Modifier.fillMaxSize()) {
            // 1. Remote desktop viewport sits cleanly ABOVE MacKeysTray + BottomControlBar + IME.
            BoxWithConstraints(
                modifier = Modifier
                    .fillMaxWidth()
                    .weight(1f)
                    .clipToBounds()
                    .onSizeChanged {
                        topPosition.areaWidth = it.width
                        topPosition.areaHeight = it.height
                        currentCallbacks.onViewportSizeChanged(it.width, it.height)
                    },
            ) {
                val viewportWidth = constraints.maxWidth
                val viewportHeight = constraints.maxHeight
                val popoverHeight = (maxHeight - 96.dp - if (state.voiceCallActive) 56.dp else 0.dp)
                    .coerceAtLeast(160.dp)
                val video = remember(viewportWidth, viewportHeight, state.videoWidth, state.videoHeight) {
                    val known = state.videoWidth > 0 && state.videoHeight > 0
                    VideoCoordinateMapper.computeLetterboxRect(
                        viewportWidth.toFloat(),
                        viewportHeight.toFloat(),
                        if (known) state.videoWidth else 16,
                        if (known) state.videoHeight else 10,
                    )
                }

                if (motion.surfaceAllowed) {
                    Box(Modifier.fillMaxSize().background(FcCanvas))
                    VideoSurface(viewportTransform, video, viewportWidth, viewportHeight, callbacks)
                    TouchLayer(
                        callbacks = callbacks,
                        onRemoteTap = {
                            if (typing) {
                                keyboardSinkView?.resetComposingState(keepKeyboardOpen = true)
                            }
                        },
                    )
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
                if (live && state.cursorHighlight) {
                    CursorHighlightLayer(cursorPacked, viewportTransform, cursorClickSeq, video)
                }

                CenterStatus(state, callbacks, Modifier.align(Alignment.Center))

                androidx.compose.animation.AnimatedVisibility(
                    visible = motion.controlsAllowed,
                    enter = fadeIn(tween(if (FcMotion.enabled()) FcMotion.REVEAL_MS else 0, easing = FcMotion.Enter)),
                    exit = fadeOut(tween(if (FcMotion.enabled()) FcMotion.FADE_OUT_MS else 0, easing = FcMotion.Exit)),
                    modifier = Modifier.fillMaxSize(),
                ) {
                    Box(Modifier.fillMaxSize()) {
                        Column(
                            modifier = Modifier
                                .align(Alignment.TopCenter)
                                .fillMaxWidth()
                                .windowInsetsPadding(
                                    WindowInsets.statusBars
                                        .union(WindowInsets.displayCutout)
                                        .only(WindowInsetsSides.Top + WindowInsetsSides.Horizontal),
                                )
                                .padding(FcSpace.S2),
                            horizontalAlignment = Alignment.CenterHorizontally,
                            verticalArrangement = Arrangement.spacedBy(FcSpace.S2),
                        ) {
                            TopControlBar(
                                state = state,
                                expanded = topOpen,
                                controlsOpen = panel == OpenPanel.CONTROLS,
                                onExpand = {
                                    topOpen = it
                                    if (!it && panel == OpenPanel.CONTROLS) panel = OpenPanel.NONE
                                },
                                onToggleControls = {
                                    typing = false
                                    panel = if (panel == OpenPanel.CONTROLS) OpenPanel.NONE else OpenPanel.CONTROLS
                                },
                                callbacks = callbacks,
                                modifier = Modifier.movable(topPosition),
                            )
                            if (state.voiceCallActive && state.freefallAvailable) {
                                VoiceCallBar(
                                    text = state.voiceCallText,
                                    running = state.voiceCallRunning,
                                    listening = state.voiceCallListening,
                                    onStopAction = callbacks::onStopFreefall,
                                )
                            }
                            if (panel == OpenPanel.CONTROLS) {
                                ControlsPopover(
                                    state = state,
                                    croppedWindowId = croppedWindowId,
                                    onCrop = { id ->
                                        croppedWindowId = id
                                        callbacks.onFocusWindow(id, id != 0L)
                                    },
                                    onClose = { panel = OpenPanel.NONE },
                                    callbacks = callbacks,
                                    maxHeight = popoverHeight,
                                )
                            } else if (state.isZoomed) {
                                TextAction("Reset Zoom", Modifier.fcFloating(FcRadius.Md), onClick = callbacks::onResetZoom)
                            }
                        }

                        state.shareNotice?.takeIf { it.isNotBlank() }?.let { notice ->
                            FcText(
                                text = notice,
                                style = Fc.type.bodyMedium,
                                modifier = Modifier
                                    .align(Alignment.BottomCenter)
                                    .padding(horizontal = FcSpace.S2, vertical = FcSpace.S2)
                                    .fcFloating(FcRadius.Md)
                                    .padding(horizontal = FcSpace.S4, vertical = FcSpace.S3)
                                    .semantics { liveRegion = LiveRegionMode.Polite },
                            )
                        }

                        // When collapsed with no keyboard/tray open, float the single expand pill
                        // at the bottom so the remote screen keeps 100% edge-to-edge height.
                        if (!chrome.dockInColumn) {
                            Box(
                                modifier = Modifier
                                    .align(Alignment.BottomCenter)
                                    .windowInsetsPadding(
                                        WindowInsets.navigationBars
                                            .union(WindowInsets.displayCutout)
                                            .only(WindowInsetsSides.Bottom + WindowInsetsSides.Horizontal),
                                    )
                                    .padding(FcSpace.S2),
                            ) {
                                BottomControlBar(
                                    hostPlatform = state.hostPlatform,
                                    expanded = false,
                                    keysOpen = false,
                                    keyboardOpen = false,
                                    dictationPhase = state.dictationPhase,
                                    latched = latched != 0,
                                    onExpand = { bottomOpen = it },
                                    onToggleKeys = { panel = OpenPanel.KEYS; bottomOpen = true },
                                    onToggleKeyboard = {
                                        bottomOpen = true
                                        typing = true
                                        keyboardRequestSeq++
                                    },
                                    onDelete = { sendKey(MacKeyMap.KVK_DELETE, 0, resetIme = true) },
                                    onReturn = { sendKey(MacKeyMap.KVK_RETURN, 0, resetIme = true) },
                                    callbacks = callbacks,
                                )
                            }
                        }
                    }
                }
            }

            // 2. Stacked bottom chrome below viewport: [MacKeysTray when open] -> [Bottom Dock] -> [IME spacer].
            if (motion.controlsAllowed && chrome.dockInColumn) {
                Column(
                    modifier = Modifier
                        .fillMaxWidth()
                        .background(FcCanvas)
                        .windowInsetsPadding(
                            WindowInsets.navigationBars
                                .union(WindowInsets.ime)
                                .union(WindowInsets.displayCutout)
                                .only(WindowInsetsSides.Bottom + WindowInsetsSides.Horizontal),
                        )
                        .padding(horizontal = FcSpace.S2, vertical = FcSpace.S1),
                    horizontalAlignment = Alignment.CenterHorizontally,
                    verticalArrangement = Arrangement.spacedBy(FcSpace.S2),
                ) {
                    if (chrome.showKeysTray) {
                        MacKeysTray(
                            latched = latched,
                            hostPlatform = state.hostPlatform,
                            onLatch = ::toggleLatch,
                            onKey = { code, modifiers -> sendKey(code, modifiers, resetIme = true) },
                            onPaste = {
                                val pasteMod = pasteModifierForPlatform(state.hostPlatform)
                                if ((latched and pasteMod.inv()) != 0) {
                                    sendKey(MacKeyMap.KVK_ANSI_V, pasteMod, resetIme = true)
                                } else {
                                    inputDispatcher.clearLatch()
                                    syncLatched()
                                    currentCallbacks.onPasteClipboard()
                                    keyboardSinkView?.resetComposingState(keepKeyboardOpen = typing)
                                }
                            },
                            onSymbol = { sendText(it.toString(), resetIme = true) },
                            onText = { pasted ->
                                callbacks.onSendText(pasted)
                                keyboardSinkView?.resetComposingState(keepKeyboardOpen = typing)
                            },
                        )
                    }
                    BottomControlBar(
                        hostPlatform = state.hostPlatform,
                        expanded = bottomOpen,
                        keysOpen = chrome.showKeysTray,
                        keyboardOpen = typing || imeVisible,
                        dictationPhase = state.dictationPhase,
                        latched = latched != 0,
                        onExpand = {
                            bottomOpen = it
                            if (!it) {
                                typing = false
                                if (panel == OpenPanel.KEYS) panel = OpenPanel.NONE
                            }
                        },
                        onToggleKeys = {
                            val nextOpen = panel != OpenPanel.KEYS
                            if (nextOpen && !chrome.canStackKeysWithIme) {
                                typing = false
                            }
                            panel = if (nextOpen) OpenPanel.KEYS else OpenPanel.NONE
                        },
                        onToggleKeyboard = {
                            if (panel == OpenPanel.CONTROLS) panel = OpenPanel.NONE
                            if (typing && imeVisible) {
                                typing = false
                            } else {
                                if (!chrome.canStackKeysWithIme && panel == OpenPanel.KEYS) {
                                    panel = OpenPanel.NONE
                                }
                                typing = true
                                keyboardRequestSeq++
                            }
                        },
                        onDelete = { sendKey(MacKeyMap.KVK_DELETE, 0, resetIme = true) },
                        onReturn = { sendKey(MacKeyMap.KVK_RETURN, 0, resetIme = true) },
                        callbacks = callbacks,
                    )
                }
            }
        }
    }
}

/** The only video view. Zoom/pan reads directly inside graphicsLayer for zero recompositions. */
@Composable
private fun VideoSurface(
    viewportTransform: StateFlow<ViewportTransform>,
    video: VideoRect,
    width: Int,
    height: Int,
    callbacks: ScreenOverlayCallbacks,
) {
    val current by rememberUpdatedState(callbacks)
    var transform by remember { mutableStateOf(viewportTransform.value) }
    LaunchedEffect(viewportTransform) {
        viewportTransform.collect { transform = it }
    }
    Box(
        Modifier.fillMaxSize().graphicsLayer {
            transformOrigin = TransformOrigin.Center
            scaleX = transform.scale
            scaleY = transform.scale
            translationX = transform.panX
            translationY = transform.panY
        },
    ) {
        AndroidView(
            modifier = Modifier.layout { measurable, _ ->
                val placeable = measurable.measure(Constraints.fixed(video.width.roundToInt().coerceAtLeast(1), video.height.roundToInt().coerceAtLeast(1)))
                layout(width, height) { placeable.place(video.left.roundToInt(), video.top.roundToInt()) }
            },
            factory = { context ->
                var lastIdrMs = 0L
                SurfaceView(context).apply {
                    isFocusable = false
                    isFocusableInTouchMode = false
                    holder.addCallback(object : SurfaceHolder.Callback {
                        override fun surfaceCreated(holder: SurfaceHolder) {
                            holder.surface.takeIf { it.isValid }?.let { current.onAttachSurface(it) }
                        }

                        override fun surfaceChanged(holder: SurfaceHolder, format: Int, width: Int, height: Int) {
                            val now = SystemClock.elapsedRealtime()
                            if (now - lastIdrMs >= SURFACE_IDR_THROTTLE_MS) {
                                lastIdrMs = now
                                current.onRequestKeyframe()
                            }
                        }

                        override fun surfaceDestroyed(holder: SurfaceHolder) = current.onDetachSurface()
                    })
                }
            },
        )
    }
}

@SuppressLint("ClickableViewAccessibility")
@Composable
private fun TouchLayer(
    callbacks: ScreenOverlayCallbacks,
    onRemoteTap: () -> Unit,
) {
    val current by rememberUpdatedState(callbacks)
    val currentRemoteTap by rememberUpdatedState(onRemoteTap)
    val zonePx = with(LocalDensity.current) { BackSwipeZone.toPx() }
    AndroidView(
        modifier = Modifier
            .fillMaxSize()
            .systemGestureExclusion { Rect(0f, 0f, it.size.width.toFloat(), (it.size.height - zonePx).coerceAtLeast(0f)) }
            .semantics { contentDescription = "Live Screen" },
        factory = { context ->
            View(context).apply {
                isFocusable = false
                isFocusableInTouchMode = false
                setOnTouchListener { view, event ->
                    if (event.actionMasked == MotionEvent.ACTION_UP && event.pointerCount == 1) {
                        currentRemoteTap()
                    }
                    current.onTouchMotion(event, view.width, view.height)
                }
            }
        },
    )
}

/**
 * Draw-phase only luminous cursor locator halo synced at 120Hz with macOS MD_MSG_CURSOR_POS.
 * Matches LightDesk's sky-blue halo, motion boost, and click pulse with zero HUD recompositions.
 */
@Composable
private fun CursorHighlightLayer(
    cursorPacked: StateFlow<Long>,
    viewportTransform: StateFlow<ViewportTransform>,
    cursorClickSeq: StateFlow<Long>,
    video: VideoRect,
) {
    var cursorNormX by remember { mutableFloatStateOf(0.5f) }
    var cursorNormY by remember { mutableFloatStateOf(0.5f) }
    var hasCursorPos by remember { mutableStateOf(false) }
    var transform by remember { mutableStateOf(viewportTransform.value) }
    val cursorMotionBoost = remember { Animatable(0f) }
    val cursorClickPulse = remember { Animatable(0f) }

    LaunchedEffect(viewportTransform) {
        viewportTransform.collect { transform = it }
    }
    LaunchedEffect(cursorPacked) {
        var fadeJob: Job? = null
        cursorPacked.collect { packed ->
            if (packed < 0L) {
                hasCursorPos = false
                return@collect
            }
            val nx = (((packed ushr 16) and 0xFFFFL).toFloat() / 65535f).coerceIn(0f, 1f)
            val ny = ((packed and 0xFFFFL).toFloat() / 65535f).coerceIn(0f, 1f)
            val moved = !hasCursorPos || abs(nx - cursorNormX) > 0.0002f || abs(ny - cursorNormY) > 0.0002f
            cursorNormX = nx
            cursorNormY = ny
            hasCursorPos = true
            if (moved) {
                fadeJob?.cancel()
                cursorMotionBoost.snapTo(1f)
                fadeJob = launch {
                    delay(550L)
                    cursorMotionBoost.animateTo(0f, tween(durationMillis = 320, easing = FastOutSlowInEasing))
                }
            }
        }
    }
    LaunchedEffect(cursorClickSeq) {
        var first = true
        cursorClickSeq.collect {
            if (first) {
                first = false
                return@collect
            }
            cursorClickPulse.snapTo(0.01f)
            cursorClickPulse.animateTo(1f, tween(durationMillis = 200, easing = FastOutSlowInEasing))
            cursorClickPulse.snapTo(0f)
        }
    }

    Canvas(Modifier.fillMaxSize()) {
        if (!hasCursorPos) return@Canvas
        val cx = size.width * 0.5f
        val cy = size.height * 0.5f
        val ux = video.left + cursorNormX * video.width
        val uy = video.top + cursorNormY * video.height
        val sx = (ux - cx) * transform.scale + cx + transform.panX
        val sy = (uy - cy) * transform.scale + cy + transform.panY
        val center = Offset(sx, sy)
        val boost = cursorMotionBoost.value
        val clickT = cursorClickPulse.value

        val haloRadius = (10f + 3f * boost).dp.toPx()
        val ringRadius = (5.5f + 1.2f * boost).dp.toPx()

        drawCircle(
            brush = Brush.radialGradient(
                colorStops = arrayOf(
                    0.0f to Color.White.copy(alpha = 0.22f + 0.16f * boost),
                    0.42f to Color(0xFF7DD3FC).copy(alpha = 0.34f + 0.22f * boost),
                    0.72f to Color(0xFF38BDF8).copy(alpha = 0.14f + 0.12f * boost),
                    1.0f to Color.Transparent,
                ),
                center = center,
                radius = haloRadius,
            ),
            radius = haloRadius,
            center = center,
        )
        drawCircle(
            color = Color(0xFF0284C7).copy(alpha = 0.28f + 0.20f * boost),
            radius = ringRadius,
            center = center,
            style = Stroke(width = 1.dp.toPx()),
        )
        if (clickT > 0f && clickT < 1f) {
            val rippleRadius = (6f + 8f * clickT).dp.toPx()
            drawCircle(
                color = Color(0xFFBAE6FD).copy(alpha = (1f - clickT) * 0.65f),
                radius = rippleRadius,
                center = center,
                style = Stroke(width = 1.2.dp.toPx()),
            )
        }
    }
}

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
        val fallbackHost = if (state.hostPlatform == "windows") "Computer" else "Mac"
        CircularProgressIndicator(
            modifier = modifier.size(24.dp).semantics { contentDescription = "Connecting To ${state.hostName.ifBlank { fallbackHost }}" },
            color = Fc.colors.ink,
            trackColor = Fc.colors.high,
            strokeWidth = 2.dp,
        )
    }
}

@Composable
private fun RemoteKeyboardSink(
    onSinkReady: (RemoteKeyboardSinkView) -> Unit,
    onDelete: () -> Unit,
    onForwardDelete: () -> Unit,
    onReturn: () -> Unit,
    onKey: (code: Int, modifiers: Int) -> Unit,
    onText: (String) -> Unit,
) {
    val currentReady by rememberUpdatedState(onSinkReady)
    val currentDelete by rememberUpdatedState(onDelete)
    val currentForwardDelete by rememberUpdatedState(onForwardDelete)
    val currentReturn by rememberUpdatedState(onReturn)
    val currentKey by rememberUpdatedState(onKey)
    val currentText by rememberUpdatedState(onText)

    val sinkCallbacks = remember {
        object : RemoteKeyboardCallbacks {
            override fun onDelete() = currentDelete()
            override fun onForwardDelete() = currentForwardDelete()
            override fun onReturn() = currentReturn()
            override fun onKey(macKeyCode: Int, modifiers: Int) = currentKey(macKeyCode, modifiers)
            override fun onText(text: String) = currentText(text)
        }
    }

    AndroidView(
        modifier = Modifier.size(1.dp).alpha(0f),
        factory = { context ->
            RemoteKeyboardSinkView(context).apply {
                callbacks = sinkCallbacks
                currentReady(this)
            }
        },
        update = { view ->
            view.callbacks = sinkCallbacks
            currentReady(view)
        },
    )
}
