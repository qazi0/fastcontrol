package net.siraj.fastcontrol.session

import android.graphics.Bitmap
import android.view.MotionEvent
import android.view.Surface
import org.json.JSONObject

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

enum class DictationPhase {
    IDLE,
    RECORDING,
    TRANSCRIBING,
}

data class HostCapabilities(
    val platform: String = "darwin",
    val freefallAvailable: Boolean = false,
    val speechAvailable: Boolean = false,
    val voiceAvailable: Boolean = false,
    val clipboardAvailable: Boolean = true,
) {
    val isWindows: Boolean
        get() = platform == "windows"

    fun toJson(): JSONObject = JSONObject()
        .put("platform", platform)
        .put("freefall", freefallAvailable)
        .put("speech", speechAvailable)
        .put("voice", voiceAvailable)
        .put("clipboard", clipboardAvailable)

    companion object {
        fun normalizePlatform(raw: String?, fallback: String = "darwin"): String {
            val clean = raw?.trim()?.lowercase().orEmpty()
            return when {
                clean == "windows" || clean == "win32" -> "windows"
                clean == "darwin" || clean == "macos" || clean == "mac" -> "darwin"
                clean == "linux" -> "linux"
                clean.isNotEmpty() -> clean
                else -> fallback.trim().lowercase().ifEmpty { "darwin" }
            }
        }

        fun fromCacheJson(obj: JSONObject?): HostCapabilities? {
            if (obj == null || !obj.has("freefall")) return null
            val platform = normalizePlatform(obj.optString("platform", ""), "darwin")
            val freefall = obj.optBoolean("freefall", false)
            val speech = obj.optBoolean("speech", false)
            val voice = obj.optBoolean("voice", speech || freefall)
            val clipboard = obj.optBoolean("clipboard", platform == "darwin" || platform == "windows")
            return HostCapabilities(
                platform = platform,
                freefallAvailable = freefall,
                speechAvailable = speech,
                voiceAvailable = voice,
                clipboardAvailable = clipboard,
            )
        }

        /**
         * Parses host platform and capabilities from POST /api/screen/bootstrap JSON.
         * Strictly obeys capabilities.freefall when present. Falls back to (platform == "darwin")
         * only for older macOS relays that omit capabilities in bootstrap.
         */
        fun fromBootstrapJson(
            json: JSONObject,
            fallbackPlatform: String = "darwin",
        ): HostCapabilities {
            val platform = normalizePlatform(json.optString("platform", ""), fallbackPlatform)
            val caps = json.optJSONObject("capabilities")
            val hasFreefallCap = caps != null && caps.has("freefall") && !caps.isNull("freefall")
            val freefall = if (hasFreefallCap) {
                caps!!.optBoolean("freefall", false)
            } else {
                platform == "darwin"
            }
            val speech = parseSpeechCapability(json, caps, fallback = platform == "darwin")
            val voice = if (caps != null && caps.has("voice") && !caps.isNull("voice")) {
                caps.optBoolean("voice", false)
            } else {
                speech || freefall
            }
            val clipboard = if (caps != null && caps.has("clipboard") && !caps.isNull("clipboard")) {
                caps.optBoolean("clipboard", true)
            } else {
                platform == "darwin" || platform == "windows"
            }
            return HostCapabilities(
                platform = platform,
                freefallAvailable = freefall,
                speechAvailable = speech,
                voiceAvailable = voice,
                clipboardAvailable = clipboard,
            )
        }

        /**
         * Parses host platform and capabilities from GET /api/control-panel JSON.
         * Checks both capabilities and structured freefall/speech blocks.
         */
        fun fromControlPanelJson(
            json: JSONObject,
            fallbackPlatform: String = "darwin",
        ): HostCapabilities {
            val platform = normalizePlatform(json.optString("platform", ""), fallbackPlatform)
            val caps = json.optJSONObject("capabilities")
            val ffObj = json.optJSONObject("freefall")
            val hasCapFf = caps != null && caps.has("freefall") && !caps.isNull("freefall")
            val hasObjFf = ffObj != null && ffObj.has("available") && !ffObj.isNull("available")
            val freefall = when {
                hasCapFf && hasObjFf ->
                    caps!!.optBoolean("freefall", false) && ffObj!!.optBoolean("available", false)
                hasObjFf -> ffObj!!.optBoolean("available", false)
                hasCapFf -> caps!!.optBoolean("freefall", false)
                else -> platform == "darwin"
            }
            val speech = parseSpeechCapability(json, caps, fallback = platform == "darwin")
            val voice = if (caps != null && caps.has("voice") && !caps.isNull("voice")) {
                caps.optBoolean("voice", false)
            } else {
                speech || freefall
            }
            val clipboard = if (caps != null && caps.has("clipboard") && !caps.isNull("clipboard")) {
                caps.optBoolean("clipboard", true)
            } else {
                platform == "darwin" || platform == "windows"
            }
            return HostCapabilities(
                platform = platform,
                freefallAvailable = freefall,
                speechAvailable = speech,
                voiceAvailable = voice,
                clipboardAvailable = clipboard,
            )
        }

        private fun parseSpeechCapability(
            root: JSONObject,
            caps: JSONObject?,
            fallback: Boolean,
        ): Boolean {
            val spObj = root.optJSONObject("speech")
            if (spObj != null && spObj.has("available") && !spObj.isNull("available")) {
                return spObj.optBoolean("available", false)
            }
            if (caps != null && caps.has("speech") && !caps.isNull("speech")) {
                val raw = caps.opt("speech")
                if (raw is Boolean) return raw
                val arr = caps.optJSONArray("speech")
                if (arr != null) return arr.length() > 0
            }
            return fallback
        }

        /**
         * Resolves the dictation engine for a target host.
         * On Windows (or any host) where hostSpeechAvailable is false, automatically selects
         * on-device Android speech dictation so transcribed UTF-8 text is typed natively via
         * MD_CTRL_INPUT_TEXT instead of posting audio to a 503 host endpoint.
         */
        fun resolveDictationEngine(
            preferred: DictationEngine,
            hostPlatform: String,
            hostSpeechAvailable: Boolean,
        ): DictationEngine {
            if (preferred == DictationEngine.ANDROID || !hostSpeechAvailable) {
                return DictationEngine.ANDROID
            }
            if (normalizePlatform(hostPlatform) == "windows" && preferred == DictationEngine.PARAKEET) {
                return DictationEngine.WHISPER
            }
            return preferred
        }
    }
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
    val hostPlatform: String = "darwin",
    val freefallAvailable: Boolean = false,
    val hostSpeechAvailable: Boolean = false,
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
    val streamAudio: Boolean = false,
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
    val dictationPhase: DictationPhase = DictationPhase.IDLE,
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
    fun onViewportSizeChanged(viewWidth: Int, viewHeight: Int) = Unit
    fun onSetMouseMode(mode: MouseMode)
    fun onSetCursorHighlight(enabled: Boolean)
    fun onSetStreamAudio(enabled: Boolean)
    fun onSetQuality(preset: Int, targetFps: Int, codec: String)
    fun onFocusWindow(windowId: Long, crop: Boolean)
    fun onWakeDisplay()
    fun onRequestKeyframe()
    fun onSyncClipboard()
    fun onPasteClipboard() = Unit
    fun onResetZoom()
}
