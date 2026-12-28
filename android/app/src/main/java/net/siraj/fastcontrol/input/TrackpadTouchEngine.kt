package net.siraj.fastcontrol.input

import android.os.Handler
import android.os.Looper
import android.view.MotionEvent
import net.siraj.fastcontrol.bridge.MdConstants
import net.siraj.fastcontrol.session.MouseMode
import kotlin.math.abs
import kotlin.math.hypot
import kotlin.math.pow
import kotlin.math.roundToInt

data class VideoRect(
    val left: Float,
    val top: Float,
    val right: Float,
    val bottom: Float,
) {
    val width: Float get() = (right - left).coerceAtLeast(1f)
    val height: Float get() = (bottom - top).coerceAtLeast(1f)
}

data class ViewportTransform(
    val scale: Float = 1f,
    val panX: Float = 0f,
    val panY: Float = 0f,
) {
    val isZoomed: Boolean get() = scale > 1.02f || abs(panX) > 2f || abs(panY) > 2f
}

data class LoupeIndicator(
    val xPx: Float,
    val yPx: Float,
    val visible: Boolean = false,
)

data class TouchPointer(
    val id: Int,
    val x: Float,
    val y: Float,
)

data class TouchEventData(
    val actionMasked: Int,
    val actionIndex: Int,
    val eventTimeMs: Long,
    val pointers: List<TouchPointer>,
) {
    val pointerCount: Int get() = pointers.size
}

interface TouchTimerScheduler {
    fun postDelayed(delayMs: Long, runnable: Runnable)
    fun removeCallbacks(runnable: Runnable)
}

private class MainLooperTouchTimerScheduler : TouchTimerScheduler {
    private val handler = Handler(Looper.getMainLooper())
    override fun postDelayed(delayMs: Long, runnable: Runnable) {
        handler.postDelayed(runnable, delayMs)
    }

    override fun removeCallbacks(runnable: Runnable) {
        handler.removeCallbacks(runnable)
    }
}

object VideoCoordinateMapper {
    fun computeLetterboxRect(
        viewWidth: Float,
        viewHeight: Float,
        videoWidth: Int,
        videoHeight: Int,
    ): VideoRect {
        val safeViewW = viewWidth.coerceAtLeast(1f)
        val safeViewH = viewHeight.coerceAtLeast(1f)
        val videoAspect = videoWidth.coerceAtLeast(1).toFloat() / videoHeight.coerceAtLeast(1).toFloat()
        val viewAspect = safeViewW / safeViewH
        return if (videoAspect > viewAspect) {
            val drawH = safeViewW / videoAspect
            val top = (safeViewH - drawH) * 0.5f
            VideoRect(0f, top, safeViewW, top + drawH)
        } else {
            val drawW = safeViewH * videoAspect
            val left = (safeViewW - drawW) * 0.5f
            VideoRect(left, 0f, left + drawW, safeViewH)
        }
    }

    fun mapViewPointToNormalized(
        viewX: Float,
        viewY: Float,
        viewWidth: Float,
        viewHeight: Float,
        videoRect: VideoRect,
        transform: ViewportTransform,
    ): Pair<Int, Int> {
        val cx = viewWidth * 0.5f
        val cy = viewHeight * 0.5f
        val unscaledX = (viewX - cx - transform.panX) / transform.scale + cx
        val unscaledY = (viewY - cy - transform.panY) / transform.scale + cy

        val normX = ((unscaledX - videoRect.left) / videoRect.width).coerceIn(0f, 1f)
        val normY = ((unscaledY - videoRect.top) / videoRect.height).coerceIn(0f, 1f)
        return (normX * 65535f).roundToInt() to (normY * 65535f).roundToInt()
    }
}

interface TouchInputCallbacks {
    fun onMouseEvent(action: Int, button: Int, clickCount: Int, modifiers: Int, x: Int, y: Int)
    fun onScrollEvent(dxPx: Int, dyPx: Int, modifiers: Int, phase: Int)
    fun onMacro(macroKind: Int)
    fun onViewportTransformChanged(transform: ViewportTransform)
    fun onDirectLoupeChanged(loupe: LoupeIndicator)
    fun onHapticFeedback()
}

/**
 * Low-latency mobile touch engine supporting Trackpad Mode, Direct Touch Mode,
 * pinch-to-zoom + zoomed cursor auto-pan, 2-finger smooth scroll, and 3-finger Space swipes.
 */
class TrackpadTouchEngine(
    private val density: Float,
    private val callbacks: TouchInputCallbacks,
    private val timerScheduler: TouchTimerScheduler? = null,
) {
    var mouseMode: MouseMode = MouseMode.TRACKPAD
    var activeModifiersProvider: () -> Int = { 0 }

    private val scheduler: TouchTimerScheduler by lazy {
        timerScheduler ?: MainLooperTouchTimerScheduler()
    }

    private var viewWidth: Float = 1f
    private var viewHeight: Float = 1f
    private var videoWidth: Int = 1920
    private var videoHeight: Int = 1080
    private var videoRect = VideoRect(0f, 0f, 1f, 1f)

    private var transform = ViewportTransform()

    private var gestureStartMs: Long = 0L
    private var maxPointersInGesture: Int = 0
    private var totalMovePx: Float = 0f
    private var primaryPointerId: Int = INVALID_POINTER_ID
    private var lastX: Float = 0f
    private var lastY: Float = 0f
    private var lastEventTimeMs: Long = 0L

    private var moveRemX: Float = 0f
    private var moveRemY: Float = 0f
    private var scrollRemX: Float = 0f
    private var scrollRemY: Float = 0f
    private var smoothedSpeedDpPerMs: Float = 0f

    private var lastDirectNormX: Int = 0
    private var lastDirectNormY: Int = 0

    private var lastSingleTapUpMs: Long = 0L
    private var lastSingleTapX: Float = 0f
    private var lastSingleTapY: Float = 0f
    private var pendingDoubleTap: Boolean = false
    private var isDraggingButton: Boolean = false

    private enum class TwoFingerMode { UNDECIDED, SCROLL, PINCH }
    private var twoFingerMode = TwoFingerMode.UNDECIDED
    private var initialPinchSpan: Float = 0f
    private var lastPinchSpan: Float = 0f
    private var lastMidX: Float = 0f
    private var lastMidY: Float = 0f
    private var scrollActive: Boolean = false

    private var threeFingerPointerIds: Set<Int> = emptySet()
    private var threeFingerStartX: Float = 0f
    private var threeFingerStartY: Float = 0f
    private var threeFingerFired: Boolean = false
    private var threeFingerDisqualified: Boolean = false

    private var longPressFired: Boolean = false
    private var longPressDownX: Float = 0f
    private var longPressDownY: Float = 0f
    private val longPressRunnable = Runnable {
        if (mouseMode == MouseMode.DIRECT && maxPointersInGesture == 1 && totalMovePx < tapSlopPx()) {
            longPressFired = true
            callbacks.onHapticFeedback()
            callbacks.onDirectLoupeChanged(LoupeIndicator(longPressDownX, longPressDownY, visible = true))
            val (nx, ny) = mapViewPointToNormalized(longPressDownX, longPressDownY)
            lastDirectNormX = nx
            lastDirectNormY = ny
            val mods = activeModifiersProvider()
            callbacks.onMouseEvent(MdConstants.MOUSE_MOVE_ABS, MdConstants.BTN_NONE, 0, mods, nx, ny)
            callbacks.onMouseEvent(MdConstants.MOUSE_DOWN, MdConstants.BTN_RIGHT, 1, mods, nx, ny)
            callbacks.onMouseEvent(MdConstants.MOUSE_UP, MdConstants.BTN_RIGHT, 1, mods, nx, ny)
        }
    }

    /** Cancels any pending long-press timer and releases in-flight drag state on screen exit. */
    fun cancelTimers() {
        scheduler.removeCallbacks(longPressRunnable)
        callbacks.onDirectLoupeChanged(LoupeIndicator(0f, 0f, visible = false))
        if (scrollActive) {
            callbacks.onScrollEvent(0, 0, activeModifiersProvider(), MdConstants.SCROLL_PHASE_ENDED)
            scrollActive = false
        }
        if (isDraggingButton) {
            releaseHeldDragLocked()
        }
        resetGestureState()
    }

    fun updateViewSize(width: Int, height: Int) {
        val nextW = width.coerceAtLeast(1).toFloat()
        val nextH = height.coerceAtLeast(1).toFloat()
        if (nextW == viewWidth && nextH == viewHeight) return
        viewWidth = nextW
        viewHeight = nextH
        recomputeVideoRect()
        clampTransformAndNotify()
    }

    fun updateVideoSize(width: Int, height: Int) {
        if (width > 0 && height > 0 && (width != videoWidth || height != videoHeight)) {
            videoWidth = width
            videoHeight = height
            recomputeVideoRect()
            clampTransformAndNotify()
        }
    }

    fun resetZoom() {
        transform = ViewportTransform()
        callbacks.onViewportTransformChanged(transform)
    }

    fun followCursorIfZoomed(normX: Float, normY: Float) {
        val scale = transform.scale
        if (scale <= 1.02f) return
        if (twoFingerMode == TwoFingerMode.PINCH) return
        if (mouseMode == MouseMode.DIRECT && maxPointersInGesture > 0) return

        val cx = viewWidth * 0.5f
        val cy = viewHeight * 0.5f
        val ux = videoRect.left + normX.coerceIn(0f, 1f) * videoRect.width
        val uy = videoRect.top + normY.coerceIn(0f, 1f) * videoRect.height
        val sx = (ux - cx) * scale + cx + transform.panX
        val sy = (uy - cy) * scale + cy + transform.panY

        val marginX = (viewWidth * 0.14f).coerceIn(32f * density, 96f * density)
        val marginY = (viewHeight * 0.14f).coerceIn(32f * density, 96f * density)

        val videoMaxPanX = ((videoRect.width * scale - viewWidth) * 0.5f).coerceAtLeast(0f)
        val videoMaxPanY = ((videoRect.height * scale - viewHeight) * 0.5f).coerceAtLeast(0f)

        var nextPanX = transform.panX
        if (videoMaxPanX > 0.5f) {
            if (sx < marginX) {
                nextPanX += (marginX - sx)
            } else if (sx > viewWidth - marginX) {
                nextPanX -= (sx - (viewWidth - marginX))
            }
            nextPanX = nextPanX.coerceIn(-videoMaxPanX, videoMaxPanX)
        }

        var nextPanY = transform.panY
        if (videoMaxPanY > 0.5f) {
            if (sy < marginY) {
                nextPanY += (marginY - sy)
            } else if (sy > viewHeight - marginY) {
                nextPanY -= (sy - (viewHeight - marginY))
            }
            nextPanY = nextPanY.coerceIn(-videoMaxPanY, videoMaxPanY)
        }

        if (abs(nextPanX - transform.panX) > 0.5f || abs(nextPanY - transform.panY) > 0.5f) {
            transform = ViewportTransform(scale = scale, panX = nextPanX, panY = nextPanY)
            clampTransformAndNotify()
        }
    }

    fun currentTransform(): ViewportTransform = transform
    fun currentVideoRect(): VideoRect = videoRect

    private fun recomputeVideoRect() {
        videoRect = VideoCoordinateMapper.computeLetterboxRect(
            viewWidth = viewWidth,
            viewHeight = viewHeight,
            videoWidth = videoWidth,
            videoHeight = videoHeight,
        )
    }

    fun mapViewPointToNormalized(viewX: Float, viewY: Float): Pair<Int, Int> =
        VideoCoordinateMapper.mapViewPointToNormalized(
            viewX = viewX,
            viewY = viewY,
            viewWidth = viewWidth,
            viewHeight = viewHeight,
            videoRect = videoRect,
            transform = transform,
        )

    fun onTouchEvent(event: MotionEvent): Boolean {
        val pointers = ArrayList<TouchPointer>(event.pointerCount)
        for (i in 0 until event.pointerCount) {
            pointers.add(TouchPointer(event.getPointerId(i), event.getX(i), event.getY(i)))
        }
        return onTouchEventData(
            TouchEventData(
                actionMasked = event.actionMasked,
                actionIndex = event.actionIndex,
                eventTimeMs = event.eventTime,
                pointers = pointers,
            ),
        )
    }

    fun onTouchEventData(event: TouchEventData): Boolean {
        val actionMasked = event.actionMasked
        val pointerCount = event.pointerCount
        if (pointerCount == 0) {
            return true
        }

        when (actionMasked) {
            MotionEvent.ACTION_DOWN -> {
                val p0 = event.pointers[0]
                gestureStartMs = event.eventTimeMs
                maxPointersInGesture = 1
                totalMovePx = 0f
                primaryPointerId = p0.id
                lastX = p0.x
                lastY = p0.y
                lastEventTimeMs = event.eventTimeMs
                moveRemX = 0f
                moveRemY = 0f
                scrollRemX = 0f
                scrollRemY = 0f
                smoothedSpeedDpPerMs = 0f
                twoFingerMode = TwoFingerMode.UNDECIDED
                scrollActive = false
                threeFingerPointerIds = emptySet()
                threeFingerFired = false
                threeFingerDisqualified = false
                longPressFired = false
                isDraggingButton = false

                val now = event.eventTimeMs
                val isDoubleTapWindow = (now - lastSingleTapUpMs) <= DOUBLE_TAP_WINDOW_MS &&
                    hypot(p0.x - lastSingleTapX, p0.y - lastSingleTapY) <= doubleTapSlopPx()

                pendingDoubleTap = (mouseMode == MouseMode.TRACKPAD && isDoubleTapWindow)

                if (mouseMode == MouseMode.DIRECT) {
                    val (nx, ny) = mapViewPointToNormalized(p0.x, p0.y)
                    lastDirectNormX = nx
                    lastDirectNormY = ny
                    longPressDownX = p0.x
                    longPressDownY = p0.y
                    scheduler.removeCallbacks(longPressRunnable)
                    scheduler.postDelayed(LONG_PRESS_MS, longPressRunnable)
                }
            }

            MotionEvent.ACTION_POINTER_DOWN -> {
                scheduler.removeCallbacks(longPressRunnable)
                callbacks.onDirectLoupeChanged(LoupeIndicator(0f, 0f, visible = false))
                pendingDoubleTap = false
                moveRemX = 0f
                moveRemY = 0f
                scrollRemX = 0f
                scrollRemY = 0f
                smoothedSpeedDpPerMs = 0f

                if (isDraggingButton) {
                    releaseHeldDragLocked()
                }
                if (pointerCount > maxPointersInGesture) {
                    maxPointersInGesture = pointerCount
                }
                if (pointerCount == 2) {
                    initialPinchSpan = pointerSpan(event.pointers[0], event.pointers[1])
                    lastPinchSpan = initialPinchSpan
                    val (mx, my) = pointerMidpoint(event.pointers[0], event.pointers[1])
                    lastMidX = mx
                    lastMidY = my
                    twoFingerMode = TwoFingerMode.UNDECIDED
                } else if (pointerCount == 3) {
                    if (maxPointersInGesture > 3) {
                        threeFingerDisqualified = true
                        threeFingerPointerIds = emptySet()
                    } else {
                        val (cx, cy) = pointerCentroid(event.pointers)
                        threeFingerStartX = cx
                        threeFingerStartY = cy
                        threeFingerPointerIds = event.pointers.mapTo(HashSet(3)) { it.id }
                        threeFingerFired = false
                    }
                } else if (pointerCount >= 4) {
                    threeFingerDisqualified = true
                    threeFingerPointerIds = emptySet()
                }
            }

            MotionEvent.ACTION_MOVE -> {
                if (pointerCount == 1 && maxPointersInGesture == 1) {
                    val primary = event.pointers.firstOrNull { it.id == primaryPointerId } ?: event.pointers[0]
                    val dx = primary.x - lastX
                    val dy = primary.y - lastY
                    val dtMs = (event.eventTimeMs - lastEventTimeMs).coerceIn(1L, 64L)
                    lastX = primary.x
                    lastY = primary.y
                    lastEventTimeMs = event.eventTimeMs
                    totalMovePx += hypot(dx, dy)

                    if (totalMovePx > tapSlopPx()) {
                        scheduler.removeCallbacks(longPressRunnable)
                    }

                    if (mouseMode == MouseMode.TRACKPAD) {
                        if (pendingDoubleTap && totalMovePx > tapSlopPx()) {
                            pendingDoubleTap = false
                            isDraggingButton = true
                            callbacks.onMouseEvent(
                                MdConstants.MOUSE_DOWN_AT_CURSOR,
                                MdConstants.BTN_LEFT,
                                1,
                                activeModifiersProvider(),
                                0,
                                0,
                            )
                        }
                        sendRelativeTrackpadMove(dx, dy, dtMs)
                    } else if (!longPressFired) {
                        val (nx, ny) = mapViewPointToNormalized(primary.x, primary.y)
                        lastDirectNormX = nx
                        lastDirectNormY = ny
                        if (totalMovePx > tapSlopPx()) {
                            val mods = activeModifiersProvider()
                            if (!isDraggingButton) {
                                isDraggingButton = true
                                callbacks.onMouseEvent(MdConstants.MOUSE_MOVE_ABS, MdConstants.BTN_NONE, 0, mods, nx, ny)
                                callbacks.onMouseEvent(MdConstants.MOUSE_DOWN, MdConstants.BTN_LEFT, 1, mods, nx, ny)
                            } else {
                                callbacks.onMouseEvent(MdConstants.MOUSE_MOVE_ABS, MdConstants.BTN_LEFT, 0, mods, nx, ny)
                            }
                        }
                    }
                } else if (pointerCount == 2 && maxPointersInGesture <= 2) {
                    val p0 = event.pointers[0]
                    val p1 = event.pointers[1]
                    val span = pointerSpan(p0, p1)
                    val (mx, my) = pointerMidpoint(p0, p1)
                    val dMidX = mx - lastMidX
                    val dMidY = my - lastMidY
                    val spanDeltaFromStart = abs(span - initialPinchSpan)
                    totalMovePx += hypot(dMidX, dMidY)

                    if (twoFingerMode == TwoFingerMode.UNDECIDED) {
                        if (spanDeltaFromStart > pinchThresholdPx()) {
                            twoFingerMode = TwoFingerMode.PINCH
                        } else if (totalMovePx > scrollThresholdPx()) {
                            twoFingerMode = if (mouseMode == MouseMode.DIRECT && transform.isZoomed) {
                                TwoFingerMode.PINCH
                            } else {
                                TwoFingerMode.SCROLL
                            }
                        }
                    }

                    when (twoFingerMode) {
                        TwoFingerMode.PINCH -> {
                            val scaleFactor = if (lastPinchSpan > 1f) span / lastPinchSpan else 1f
                            val nextScale = (transform.scale * scaleFactor).coerceIn(1f, MAX_ZOOM_SCALE)
                            val appliedFactor = nextScale / transform.scale
                            val cx = viewWidth * 0.5f
                            val cy = viewHeight * 0.5f
                            val nextPanX = (transform.panX + dMidX) * appliedFactor + (mx - cx) * (1f - appliedFactor)
                            val nextPanY = (transform.panY + dMidY) * appliedFactor + (my - cy) * (1f - appliedFactor)
                            transform = ViewportTransform(nextScale, nextPanX, nextPanY)
                            clampTransformAndNotify()
                        }
                        TwoFingerMode.SCROLL -> {
                            val phase = if (!scrollActive) {
                                scrollActive = true
                                MdConstants.SCROLL_PHASE_BEGAN
                            } else {
                                MdConstants.SCROLL_PHASE_CHANGED
                            }
                            val scrollScale = 3.5f / density.coerceAtLeast(1f)
                            scrollRemX += dMidX * scrollScale
                            scrollRemY += dMidY * scrollScale
                            val sx = scrollRemX.toInt()
                            val sy = scrollRemY.toInt()
                            scrollRemX -= sx.toFloat()
                            scrollRemY -= sy.toFloat()
                            if (sx != 0 || sy != 0) {
                                callbacks.onScrollEvent(sx, sy, activeModifiersProvider(), phase)
                            }
                        }
                        TwoFingerMode.UNDECIDED -> Unit
                    }

                    lastPinchSpan = span
                    lastMidX = mx
                    lastMidY = my
                } else if (pointerCount == 3 && !threeFingerFired && !threeFingerDisqualified) {
                    val currentIds = event.pointers.mapTo(HashSet(3)) { it.id }
                    if (currentIds != threeFingerPointerIds) {
                        val (cx, cy) = pointerCentroid(event.pointers)
                        threeFingerStartX = cx
                        threeFingerStartY = cy
                        threeFingerPointerIds = currentIds
                    } else {
                        val (cx, cy) = pointerCentroid(event.pointers)
                        val dx = cx - threeFingerStartX
                        val dy = cy - threeFingerStartY
                        val thresh = threeFingerSwipePx()
                        if (abs(dx) > thresh && abs(dx) > abs(dy) * 1.3f) {
                            threeFingerFired = true
                            callbacks.onHapticFeedback()
                            if (dx > 0f) {
                                callbacks.onMacro(MdConstants.MACRO_SPACE_LEFT)
                            } else {
                                callbacks.onMacro(MdConstants.MACRO_SPACE_RIGHT)
                            }
                        } else if (dy < -thresh && abs(dy) > abs(dx) * 1.3f) {
                            threeFingerFired = true
                            callbacks.onHapticFeedback()
                            callbacks.onMacro(MdConstants.MACRO_MISSION_CONTROL)
                        }
                    }
                }
            }

            MotionEvent.ACTION_POINTER_UP -> {
                if (scrollActive && pointerCount <= 2) {
                    callbacks.onScrollEvent(0, 0, activeModifiersProvider(), MdConstants.SCROLL_PHASE_ENDED)
                    scrollActive = false
                }
                threeFingerPointerIds = emptySet()
                if (pointerCount > 3) {
                    threeFingerDisqualified = true
                }
            }

            MotionEvent.ACTION_CANCEL -> {
                cancelTimers()
            }

            MotionEvent.ACTION_UP -> {
                scheduler.removeCallbacks(longPressRunnable)
                callbacks.onDirectLoupeChanged(LoupeIndicator(0f, 0f, visible = false))
                val durationMs = event.eventTimeMs - gestureStartMs
                val mods = activeModifiersProvider()

                if (scrollActive) {
                    callbacks.onScrollEvent(0, 0, mods, MdConstants.SCROLL_PHASE_ENDED)
                    scrollActive = false
                }

                if (isDraggingButton) {
                    val primary = event.pointers.firstOrNull { it.id == primaryPointerId }
                    if (mouseMode == MouseMode.DIRECT && primary != null) {
                        val (nx, ny) = mapViewPointToNormalized(primary.x, primary.y)
                        lastDirectNormX = nx
                        lastDirectNormY = ny
                    }
                    releaseHeldDragLocked()
                } else if (!longPressFired) {
                    val isTap = durationMs <= TAP_MAX_MS && totalMovePx < tapSlopPx()
                    if (isTap && maxPointersInGesture == 1) {
                        val p0 = event.pointers.firstOrNull { it.id == primaryPointerId } ?: event.pointers[0]
                        if (mouseMode == MouseMode.TRACKPAD) {
                            val clickCount = if (pendingDoubleTap) 2 else 1
                            callbacks.onMouseEvent(
                                MdConstants.MOUSE_DOWN_AT_CURSOR,
                                MdConstants.BTN_LEFT,
                                clickCount,
                                mods,
                                0,
                                0,
                            )
                            callbacks.onMouseEvent(
                                MdConstants.MOUSE_UP_AT_CURSOR,
                                MdConstants.BTN_LEFT,
                                clickCount,
                                mods,
                                0,
                                0,
                            )
                            if (clickCount == 1) {
                                lastSingleTapUpMs = event.eventTimeMs
                                lastSingleTapX = p0.x
                                lastSingleTapY = p0.y
                            } else {
                                lastSingleTapUpMs = 0L
                            }
                        } else {
                            val (nx, ny) = mapViewPointToNormalized(p0.x, p0.y)
                            lastDirectNormX = nx
                            lastDirectNormY = ny
                            val isDouble = (event.eventTimeMs - lastSingleTapUpMs) <= DOUBLE_TAP_WINDOW_MS &&
                                hypot(p0.x - lastSingleTapX, p0.y - lastSingleTapY) <= doubleTapSlopPx()
                            val clicks = if (isDouble) 2 else 1
                            callbacks.onMouseEvent(MdConstants.MOUSE_MOVE_ABS, MdConstants.BTN_NONE, 0, mods, nx, ny)
                            callbacks.onMouseEvent(MdConstants.MOUSE_DOWN, MdConstants.BTN_LEFT, clicks, mods, nx, ny)
                            callbacks.onMouseEvent(MdConstants.MOUSE_UP, MdConstants.BTN_LEFT, clicks, mods, nx, ny)
                            if (clicks == 1) {
                                lastSingleTapUpMs = event.eventTimeMs
                                lastSingleTapX = p0.x
                                lastSingleTapY = p0.y
                            } else {
                                lastSingleTapUpMs = 0L
                            }
                        }
                    } else if (isTap && maxPointersInGesture == 2 && twoFingerMode == TwoFingerMode.UNDECIDED) {
                        callbacks.onHapticFeedback()
                        callbacks.onMouseEvent(
                            MdConstants.MOUSE_DOWN_AT_CURSOR,
                            MdConstants.BTN_RIGHT,
                            1,
                            mods,
                            0,
                            0,
                        )
                        callbacks.onMouseEvent(
                            MdConstants.MOUSE_UP_AT_CURSOR,
                            MdConstants.BTN_RIGHT,
                            1,
                            mods,
                            0,
                            0,
                        )
                    }
                }

                resetGestureState()
            }
        }
        return true
    }

    private fun releaseHeldDragLocked() {
        val mods = activeModifiersProvider()
        if (mouseMode == MouseMode.DIRECT) {
            callbacks.onMouseEvent(
                MdConstants.MOUSE_UP,
                MdConstants.BTN_LEFT,
                1,
                mods,
                lastDirectNormX,
                lastDirectNormY,
            )
        } else {
            callbacks.onMouseEvent(
                MdConstants.MOUSE_UP_AT_CURSOR,
                MdConstants.BTN_LEFT,
                1,
                mods,
                0,
                0,
            )
        }
        isDraggingButton = false
    }

    private fun resetGestureState() {
        primaryPointerId = INVALID_POINTER_ID
        maxPointersInGesture = 0
        pendingDoubleTap = false
        isDraggingButton = false
        twoFingerMode = TwoFingerMode.UNDECIDED
        threeFingerPointerIds = emptySet()
        threeFingerFired = false
        threeFingerDisqualified = false
        longPressFired = false
        moveRemX = 0f
        moveRemY = 0f
        scrollRemX = 0f
        scrollRemY = 0f
        smoothedSpeedDpPerMs = 0f
    }

    private fun sendRelativeTrackpadMove(dxPx: Float, dyPx: Float, dtMs: Long) {
        val safeDensity = density.coerceAtLeast(1f)
        val dpx = dxPx / safeDensity
        val dpy = dyPx / safeDensity
        val instantSpeed = hypot(dpx, dpy) / dtMs.toFloat()
        smoothedSpeedDpPerMs = if (smoothedSpeedDpPerMs == 0f) {
            instantSpeed
        } else {
            smoothedSpeedDpPerMs * 0.65f + instantSpeed * 0.35f
        }
        val normSpeed = (smoothedSpeedDpPerMs / 1.8f).coerceIn(0f, 1f)
        val gain = 1.05f + 2.15f * normSpeed.pow(1.25f)
        moveRemX += dpx * gain * 16f
        moveRemY += dpy * gain * 16f
        val scaledX = moveRemX.toInt()
        val scaledY = moveRemY.toInt()
        moveRemX -= scaledX.toFloat()
        moveRemY -= scaledY.toFloat()
        if (scaledX != 0 || scaledY != 0) {
            val btn = if (isDraggingButton) MdConstants.BTN_LEFT else MdConstants.BTN_NONE
            callbacks.onMouseEvent(
                MdConstants.MOUSE_MOVE_REL,
                btn,
                0,
                activeModifiersProvider(),
                scaledX,
                scaledY,
            )
        }
    }

    private fun clampTransformAndNotify() {
        val scale = transform.scale.coerceIn(1f, MAX_ZOOM_SCALE)
        val maxPanX = (viewWidth * (scale - 1f)) * 0.5f
        val maxPanY = (viewHeight * (scale - 1f)) * 0.5f
        val clamped = ViewportTransform(
            scale = scale,
            panX = if (scale <= 1.005f) 0f else transform.panX.coerceIn(-maxPanX, maxPanX),
            panY = if (scale <= 1.005f) 0f else transform.panY.coerceIn(-maxPanY, maxPanY),
        )
        transform = clamped
        callbacks.onViewportTransformChanged(clamped)
    }

    private fun pointerSpan(p0: TouchPointer, p1: TouchPointer): Float =
        hypot(p0.x - p1.x, p0.y - p1.y)

    private fun pointerMidpoint(p0: TouchPointer, p1: TouchPointer): Pair<Float, Float> =
        ((p0.x + p1.x) * 0.5f) to ((p0.y + p1.y) * 0.5f)

    private fun pointerCentroid(pointers: List<TouchPointer>): Pair<Float, Float> {
        var sx = 0f
        var sy = 0f
        val n = pointers.size.coerceAtLeast(1)
        for (p in pointers) {
            sx += p.x
            sy += p.y
        }
        return (sx / n) to (sy / n)
    }

    private fun tapSlopPx(): Float = 14f * density
    private fun doubleTapSlopPx(): Float = 36f * density
    private fun pinchThresholdPx(): Float = 26f * density
    private fun scrollThresholdPx(): Float = 10f * density
    private fun threeFingerSwipePx(): Float = 52f * density

    companion object {
        private const val INVALID_POINTER_ID = -1
        private const val TAP_MAX_MS = 240L
        private const val DOUBLE_TAP_WINDOW_MS = 280L
        private const val LONG_PRESS_MS = 400L
        private const val MAX_ZOOM_SCALE = 4.0f
    }
}
