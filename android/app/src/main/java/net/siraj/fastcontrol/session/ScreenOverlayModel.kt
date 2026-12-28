package net.siraj.fastcontrol.session

import android.graphics.Bitmap
import android.view.MotionEvent
import android.view.Surface

enum class ScreenPhase {
    IDLE,
    OPENING,
    LIVE,
    RECONNECTING,
    CLOSING,
    FAILED,
}

enum class MouseMode {
    TRACKPAD,
    DIRECT,
}

enum class DictationEngine {
    PARAKEET,
    WHISPER,
    ANDROID,
}

data class ScreenOrigin(
    val view: String = "home",
    val label: String = "Back",
)

data class RemoteWindowUi(
    val id: Long,
    val appName: String,
    val title: String,
    val focused: Boolean,
)

data class ScreenOverlayState(
    val visible: Boolean = false,
    val serverId: String = "",
    val hostName: String = "",
    val origin: ScreenOrigin = ScreenOrigin(),
    val phase: ScreenPhase = ScreenPhase.IDLE,
    val firstFrameRendered: Boolean = false,
    val posterBitmap: Bitmap? = null,
    val fps: Int = 0,
    val latencyMs: Int = 0,
    val pathKind: String = "",
    val rttMs: Int = 0,
    val encodeMs: Int = 0,
    val decodeMs: Int = 0,
    val bitrateKbps: Int = 0,
    val packetLossPct: Float = 0f,
    val errorCode: String = "",
    val errorMessage: String = "",
    val mouseMode: MouseMode = MouseMode.TRACKPAD,
    val cursorHighlight: Boolean = true,
    val isZoomed: Boolean = false,
    val videoWidth: Int = 0,
    val videoHeight: Int = 0,
    val qualityPreset: Int = 1,
    val targetFps: Int = 60,
    val codec: String = "hevc",
    val voiceCallActive: Boolean = false,
    val voiceCallListening: Boolean = false,
    val voiceCallRunning: Boolean = false,
    val voiceCallText: String = "",
    val dictating: Boolean = false,
    val dictationEngine: DictationEngine = DictationEngine.PARAKEET,
    val windows: List<RemoteWindowUi> = emptyList(),
    val activeWindowId: Long = 0L,
    val shareNotice: String? = null,
)

interface ScreenOverlayCallbacks {
    fun onAttachSurface(surface: Surface)
    fun onDetachSurface()
    fun onBack()
    fun onRetry()
    fun onToggleRotate()
    fun onToggleVoiceCall()
    fun onStopFreefall()
    fun onToggleDictation()
    fun onPasteImage()
    fun onSendKey(macKeyCode: Int, modifiers: Int)
    fun onSendText(text: String)
    fun onTouchMotion(event: MotionEvent, viewWidth: Int, viewHeight: Int): Boolean
    fun onSetMouseMode(mode: MouseMode)
    fun onSetCursorHighlight(enabled: Boolean)
    fun onSetQuality(preset: Int, targetFps: Int, codec: String)
    fun onFocusWindow(windowId: Long, crop: Boolean)
    fun onWakeDisplay()
    fun onRequestKeyframe()
    fun onSyncClipboard()
    fun onResetZoom()
}
