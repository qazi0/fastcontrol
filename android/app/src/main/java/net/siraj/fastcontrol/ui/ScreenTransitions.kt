package net.siraj.fastcontrol.ui

import android.animation.ValueAnimator
import android.os.Build
import androidx.compose.animation.core.Animatable
import androidx.compose.animation.core.CubicBezierEasing
import androidx.compose.animation.core.LinearEasing
import androidx.compose.animation.core.spring
import androidx.compose.animation.core.tween
import androidx.compose.runtime.Stable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableFloatStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.setValue

/** Motion tokens from DESIGN.md. */
internal object FcMotion {
    const val ENTER_MS = 300
    const val RETURN_MS = 240
    const val FADE_OUT_MS = 90
    const val REVEAL_MS = 120
    const val SPINNER_DELAY_MS = 400L
    const val AXIS_DP = 30f
    val Standard = CubicBezierEasing(0.2f, 0f, 0f, 1f)
    val Enter = CubicBezierEasing(0.05f, 0.7f, 0.1f, 1f)
    val Exit = CubicBezierEasing(0.3f, 0f, 0.8f, 0.15f)

    fun <T> settle() = spring<T>(dampingRatio = 1f, stiffness = 700f)

    /** False when the user turned animations off, which also sets the animator scale to 0. */
    fun enabled(): Boolean = Build.VERSION.SDK_INT < Build.VERSION_CODES.O || ValueAnimator.areAnimatorsEnabled()
}

/** One frame of the shared X axis move. Values are 0..1 alphas and pixel offsets. */
internal data class AxisFrame(
    val webAlpha: Float,
    val webX: Float,
    val coverAlpha: Float,
    val coverX: Float,
)

private fun phase(elapsedMs: Float, startMs: Int, endMs: Int): Float =
    ((elapsedMs - startMs) / (endMs - startMs)).coerceIn(0f, 1f)

/** The web view leaves over 0 to 90ms, then the cover arrives over 90 to 300ms. */
internal fun enterFrame(elapsedMs: Float, axisPx: Float): AxisFrame {
    val out = FcMotion.Exit.transform(phase(elapsedMs, 0, FcMotion.FADE_OUT_MS))
    val into = FcMotion.Enter.transform(phase(elapsedMs, FcMotion.FADE_OUT_MS, FcMotion.ENTER_MS))
    return AxisFrame(webAlpha = 1f - out, webX = -axisPx * out, coverAlpha = into, coverX = axisPx * (1f - into))
}

/** The cover leaves over 0 to 90ms, then the web view arrives over 90 to 240ms. */
internal fun returnFrame(elapsedMs: Float, axisPx: Float, startX: Float = 0f): AxisFrame {
    val out = FcMotion.Exit.transform(phase(elapsedMs, 0, FcMotion.FADE_OUT_MS))
    val into = FcMotion.Enter.transform(phase(elapsedMs, FcMotion.FADE_OUT_MS, FcMotion.RETURN_MS))
    return AxisFrame(webAlpha = into, webX = -axisPx * (1f - into), coverAlpha = 1f - out, coverX = startX + axisPx * out)
}

/**
 * Drives the shade, the poster and the web view together. The video SurfaceView is never
 * faded or moved: it stays under an opaque [shadeAlpha] until its first frame is on screen,
 * and is hidden again before the return starts.
 */
@Stable
internal class ScreenTransitionState(private val onWebView: (alpha: Float, translationXPx: Float) -> Unit) {
    var shadeAlpha by mutableFloatStateOf(0f)
        private set
    var coverAlpha by mutableFloatStateOf(0f)
        private set
    var coverX by mutableFloatStateOf(0f)
        private set

    /** The surface may exist only while the web view is fully gone. */
    var surfaceAllowed by mutableStateOf(false)
        private set
    var controlsAllowed by mutableStateOf(false)
        private set

    private val drag = Animatable(0f)

    private fun place(frame: AxisFrame) {
        onWebView(frame.webAlpha, frame.webX)
        coverAlpha = frame.coverAlpha
        coverX = frame.coverX
    }

    suspend fun enter(axisPx: Float) {
        shadeAlpha = 0f
        surfaceAllowed = false
        controlsAllowed = false
        if (FcMotion.enabled()) {
            Animatable(0f).animateTo(FcMotion.ENTER_MS.toFloat(), tween(FcMotion.ENTER_MS, easing = LinearEasing)) {
                place(enterFrame(value, axisPx))
                if (value >= FcMotion.FADE_OUT_MS && !surfaceAllowed) {
                    // The web view is invisible now, so the hole the surface punches stays black.
                    shadeAlpha = 1f
                    surfaceAllowed = true
                    controlsAllowed = true
                }
            }
        }
        place(enterFrame(FcMotion.ENTER_MS.toFloat(), axisPx))
        shadeAlpha = 1f
        surfaceAllowed = true
        controlsAllowed = true
    }

    /** Uncovers live video once a real frame has rendered. */
    suspend fun reveal() {
        if (shadeAlpha == 0f && coverAlpha == 0f) return
        if (FcMotion.enabled()) {
            val fromShade = shadeAlpha
            val fromCover = coverAlpha
            Animatable(1f).animateTo(0f, tween(FcMotion.REVEAL_MS, easing = FcMotion.Standard)) {
                shadeAlpha = fromShade * value
                coverAlpha = fromCover * value
            }
        }
        shadeAlpha = 0f
        coverAlpha = 0f
    }

    /** Puts the last frame back over the video, for reconnects and before leaving. */
    fun cover() {
        shadeAlpha = 1f
        coverAlpha = 1f
    }

    suspend fun leave(axisPx: Float) {
        val startX = coverX
        controlsAllowed = false
        cover()
        surfaceAllowed = false
        if (FcMotion.enabled()) {
            Animatable(0f).animateTo(FcMotion.RETURN_MS.toFloat(), tween(FcMotion.RETURN_MS, easing = LinearEasing)) {
                place(returnFrame(value, axisPx, startX))
                shadeAlpha = coverAlpha
            }
        }
        reset()
    }

    /** Instant return to the page underneath, also used when the overlay is disposed mid-move. */
    fun reset() {
        shadeAlpha = 0f
        coverAlpha = 0f
        coverX = 0f
        surfaceAllowed = false
        controlsAllowed = false
        onWebView(1f, 0f)
    }

    /** Predictive back: the poster follows the finger over the shade. The surface never moves. */
    suspend fun dragTo(progress: Float, fromLeft: Boolean, maxPx: Float) {
        cover()
        drag.snapTo((if (fromLeft) 1f else -1f) * maxPx * FcMotion.Standard.transform(progress.coerceIn(0f, 1f)))
        coverX = drag.value
    }

    suspend fun cancelDrag(live: Boolean) {
        if (FcMotion.enabled()) drag.animateTo(0f, FcMotion.settle()) { coverX = value } else drag.snapTo(0f)
        coverX = 0f
        if (live) reveal()
    }
}
