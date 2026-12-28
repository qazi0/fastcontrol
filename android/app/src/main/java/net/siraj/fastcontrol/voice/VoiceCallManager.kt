package net.siraj.fastcontrol.voice

import android.content.Context
import android.content.Intent
import android.media.AudioFocusRequest
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.speech.RecognitionListener
import android.speech.RecognizerIntent
import android.speech.SpeechRecognizer
import android.util.Log
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.update

data class VoiceCallState(
    val isActive: Boolean = false,
    val isListening: Boolean = false,
    val isSpeaking: Boolean = false,
    val liveTranscript: String = "",
    val lastSentClause: String = "",
    val errorMessage: String? = null,
)

/**
 * Headless continuous Voice Call controller backed by Android SpeechRecognizer.
 * Uses transient AudioFocus (never mutates global AudioManager stream volumes)
 * and bounded exponential backoff on recognizer errors.
 */
class VoiceCallManager(
    context: Context,
    private val onSendClause: (String) -> Unit,
    private val onStopAction: () -> Unit,
) {
    private val appContext = context.applicationContext
    private val mainHandler = Handler(Looper.getMainLooper())
    private val parser = StreamingVoiceParser()

    private val _state = MutableStateFlow(VoiceCallState())
    val state: StateFlow<VoiceCallState> = _state.asStateFlow()

    private var recognizer: SpeechRecognizer? = null
    private var focusRequest: AudioFocusRequest? = null
    private var active = false
    private var pausedByLifecycle = false
    private var consecutiveErrors = 0

    private val restartRunnable = Runnable {
        if (active && !pausedByLifecycle) {
            beginListenCycleOnMain()
        }
    }

    private val stableFlushRunnable = Runnable {
        if (!active || pausedByLifecycle) return@Runnable
        val parsed = parser.flushStablePartial()
        dispatchParsed(parsed)
    }

    fun startCall() {
        mainHandler.post {
            if (active) return@post
            if (!SpeechRecognizer.isRecognitionAvailable(appContext)) {
                _state.update {
                    it.copy(
                        isActive = false,
                        isListening = false,
                        errorMessage = "Speech Recognition Unavailable",
                    )
                }
                return@post
            }
            active = true
            pausedByLifecycle = false
            consecutiveErrors = 0
            parser.resetUtterance()
            acquireFocusOnMain()
            _state.value = VoiceCallState(
                isActive = true,
                isListening = true,
                liveTranscript = "",
                lastSentClause = "",
                errorMessage = null,
            )
            beginListenCycleOnMain()
        }
    }

    fun stopCall() {
        mainHandler.post {
            active = false
            pausedByLifecycle = false
            consecutiveErrors = 0
            mainHandler.removeCallbacks(restartRunnable)
            mainHandler.removeCallbacks(stableFlushRunnable)
            destroyRecognizerOnMain()
            releaseFocusOnMain()
            parser.resetUtterance()
            _state.value = VoiceCallState()
        }
    }

    fun onHostPaused() {
        mainHandler.post {
            if (!active) return@post
            pausedByLifecycle = true
            mainHandler.removeCallbacks(restartRunnable)
            mainHandler.removeCallbacks(stableFlushRunnable)
            destroyRecognizerOnMain()
            releaseFocusOnMain()
            _state.update { it.copy(isListening = false, isSpeaking = false) }
        }
    }

    fun onHostResumed() {
        mainHandler.post {
            if (!active || !pausedByLifecycle) return@post
            pausedByLifecycle = false
            consecutiveErrors = 0
            parser.resetUtterance()
            acquireFocusOnMain()
            beginListenCycleOnMain()
        }
    }

    fun release() {
        stopCall()
    }

    private fun acquireFocusOnMain() {
        if (focusRequest == null) {
            focusRequest = PcmAudioCapture.requestTransientFocus(appContext)
        }
    }

    private fun releaseFocusOnMain() {
        PcmAudioCapture.abandonFocus(appContext, focusRequest)
        focusRequest = null
    }

    private fun beginListenCycleOnMain() {
        if (!active || pausedByLifecycle) return
        mainHandler.removeCallbacks(restartRunnable)
        mainHandler.removeCallbacks(stableFlushRunnable)
        parser.resetUtterance()

        try {
            if (recognizer == null) {
                recognizer = SpeechRecognizer.createSpeechRecognizer(appContext).apply {
                    setRecognitionListener(listener)
                }
            }
            val intent = Intent(RecognizerIntent.ACTION_RECOGNIZE_SPEECH).apply {
                putExtra(
                    RecognizerIntent.EXTRA_LANGUAGE_MODEL,
                    RecognizerIntent.LANGUAGE_MODEL_FREE_FORM,
                )
                putExtra(RecognizerIntent.EXTRA_PARTIAL_RESULTS, true)
                putExtra(RecognizerIntent.EXTRA_MAX_RESULTS, 1)
                putExtra(RecognizerIntent.EXTRA_CALLING_PACKAGE, appContext.packageName)
                putExtra(RecognizerIntent.EXTRA_SPEECH_INPUT_MINIMUM_LENGTH_MILLIS, 15_000L)
                putExtra(RecognizerIntent.EXTRA_SPEECH_INPUT_POSSIBLY_COMPLETE_SILENCE_LENGTH_MILLIS, 3_500L)
                putExtra(RecognizerIntent.EXTRA_SPEECH_INPUT_COMPLETE_SILENCE_LENGTH_MILLIS, 5_000L)
            }
            _state.update { it.copy(isListening = true, errorMessage = null) }
            recognizer?.startListening(intent)
        } catch (ex: Exception) {
            Log.w(TAG, "Failed to start continuous SpeechRecognizer", ex)
            destroyRecognizerOnMain()
            handleFatalOrBackoffErrorOnMain("Voice Recognition Failed")
        }
    }

    private fun scheduleRestartOnMain(delayMs: Long) {
        if (!active || pausedByLifecycle) return
        mainHandler.removeCallbacks(restartRunnable)
        mainHandler.postDelayed(restartRunnable, delayMs)
    }

    private fun handleFatalOrBackoffErrorOnMain(message: String) {
        consecutiveErrors++
        if (consecutiveErrors > MAX_CONSECUTIVE_ERRORS) {
            active = false
            pausedByLifecycle = false
            mainHandler.removeCallbacks(restartRunnable)
            mainHandler.removeCallbacks(stableFlushRunnable)
            destroyRecognizerOnMain()
            releaseFocusOnMain()
            _state.value = VoiceCallState(
                isActive = false,
                errorMessage = message,
            )
            return
        }
        val backoffMs = (BASE_ERROR_BACKOFF_MS shl (consecutiveErrors - 1).coerceAtMost(4))
            .coerceAtMost(MAX_ERROR_BACKOFF_MS)
        scheduleRestartOnMain(backoffMs)
    }

    private fun destroyRecognizerOnMain() {
        val old = recognizer
        recognizer = null
        if (old != null) {
            runCatching { old.cancel() }
            runCatching { old.destroy() }
        }
    }

    private fun dispatchParsed(parsed: ParsedVoiceActions) {
        if (parsed.stopRequested) {
            _state.update { it.copy(lastSentClause = "Stopped", liveTranscript = "") }
            onStopAction()
            return
        }
        if (parsed.clauses.isNotEmpty()) {
            for (clause in parsed.clauses) {
                onSendClause(clause)
            }
            _state.update { it.copy(lastSentClause = parsed.clauses.last()) }
        }
    }

    private val listener = object : RecognitionListener {
        override fun onReadyForSpeech(params: Bundle?) {
            if (!active) return
            consecutiveErrors = 0
            _state.update { it.copy(isListening = true, errorMessage = null) }
        }

        override fun onBeginningOfSpeech() {
            if (!active) return
            consecutiveErrors = 0
            _state.update { it.copy(isSpeaking = true) }
        }

        override fun onRmsChanged(rmsdB: Float) = Unit
        override fun onBufferReceived(buffer: ByteArray?) = Unit

        override fun onEndOfSpeech() {
            if (!active) return
            _state.update { it.copy(isSpeaking = false) }
        }

        override fun onError(error: Int) {
            if (!active || pausedByLifecycle) return
            mainHandler.removeCallbacks(stableFlushRunnable)
            _state.update { it.copy(isSpeaking = false) }
            when (error) {
                SpeechRecognizer.ERROR_INSUFFICIENT_PERMISSIONS -> {
                    active = false
                    destroyRecognizerOnMain()
                    releaseFocusOnMain()
                    _state.value = VoiceCallState(
                        isActive = false,
                        errorMessage = "Microphone Permission Required",
                    )
                }
                SpeechRecognizer.ERROR_NO_MATCH,
                SpeechRecognizer.ERROR_SPEECH_TIMEOUT,
                -> {
                    consecutiveErrors = 0
                    _state.update { it.copy(liveTranscript = "") }
                    scheduleRestartOnMain(450L)
                }
                else -> {
                    destroyRecognizerOnMain()
                    handleFatalOrBackoffErrorOnMain("Voice Recognition Unavailable")
                }
            }
        }

        override fun onPartialResults(partialResults: Bundle?) {
            if (!active || pausedByLifecycle) return
            val text = partialResults
                ?.getStringArrayList(SpeechRecognizer.RESULTS_RECOGNITION)
                ?.firstOrNull()
                ?.trim()
                .orEmpty()
            if (text.isEmpty()) return

            consecutiveErrors = 0
            _state.update { it.copy(isSpeaking = true, liveTranscript = text) }
            val parsed = parser.onPartial(text)
            dispatchParsed(parsed)

            val flushDelayMs = parser.recommendedFlushDelayMs(text)
            mainHandler.removeCallbacks(stableFlushRunnable)
            mainHandler.postDelayed(stableFlushRunnable, flushDelayMs)
        }

        override fun onResults(results: Bundle?) {
            if (!active || pausedByLifecycle) return
            mainHandler.removeCallbacks(stableFlushRunnable)
            val text = results
                ?.getStringArrayList(SpeechRecognizer.RESULTS_RECOGNITION)
                ?.firstOrNull()
                ?.trim()
                .orEmpty()
            val parsed = parser.onFinal(text)
            dispatchParsed(parsed)
            _state.update { it.copy(isSpeaking = false, liveTranscript = "") }
            scheduleRestartOnMain(250L)
        }

        override fun onEvent(eventType: Int, params: Bundle?) = Unit
    }

    companion object {
        private const val TAG = "FastControlVoiceCall"
        private const val MAX_CONSECUTIVE_ERRORS = 6
        private const val BASE_ERROR_BACKOFF_MS = 500L
        private const val MAX_ERROR_BACKOFF_MS = 8_000L
    }
}
