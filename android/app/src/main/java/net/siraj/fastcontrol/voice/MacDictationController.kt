package net.siraj.fastcontrol.voice

import android.content.Context
import android.content.Intent
import android.media.AudioFocusRequest
import android.media.AudioRecord
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.os.SystemClock
import android.speech.RecognitionListener
import android.speech.RecognizerIntent
import android.speech.SpeechRecognizer
import android.util.Log
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.update
import net.siraj.fastcontrol.bridge.MdConstants
import net.siraj.fastcontrol.session.DictationEngine
import net.siraj.fastcontrol.session.DictationPhase
import java.io.File
import java.io.FileInputStream
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicLong

data class MacDictationState(
    val isRecording: Boolean = false,
    val isTranscribing: Boolean = false,
    val engine: DictationEngine = DictationEngine.PARAKEET,
    val livePreview: String = "",
) {
    val phase: DictationPhase
        get() = resolveDictationPhase(isRecording = isRecording, isTranscribing = isTranscribing)
}

internal enum class DictationToggleAction {
    START,
    STOP_TO_TRANSCRIBING,
    IGNORE,
}

internal fun resolveDictationPhase(isRecording: Boolean, isTranscribing: Boolean): DictationPhase = when {
    isRecording -> DictationPhase.RECORDING
    isTranscribing -> DictationPhase.TRANSCRIBING
    else -> DictationPhase.IDLE
}

internal fun nextDictationActionOnToggle(phase: DictationPhase): DictationToggleAction = when (phase) {
    DictationPhase.IDLE -> DictationToggleAction.START
    DictationPhase.RECORDING -> DictationToggleAction.STOP_TO_TRANSCRIBING
    DictationPhase.TRANSCRIBING -> DictationToggleAction.IGNORE
}

/**
 * Pure RIFF/WAVE builder prefixed with the 4-byte MD_CTRL_VOICE_AUDIO header:
 *   byte[0] = 1 (single-shot WAV dictate and paste into active Mac field)
 *   byte[1] = engine (0 = Mac Parakeet ANE, 1 = Mac Whisper)
 *   byte[2..3] = reserved (0)
 *   byte[4..] = standard 16-bit mono PCM WAV
 */
internal fun buildDictationWavPayload(
    pcmBytes: ByteArray,
    sampleRateHz: Int = PcmAudioCapture.SAMPLE_RATE_HZ,
    engineMode: Int = 0,
): ByteArray? {
    if (pcmBytes.size < 1600) {
        return null
    }
    val maxPcm = MdConstants.MAX_CTRL_IMAGE_BYTES - 48
    val pcmLen = pcmBytes.size.coerceAtMost(maxPcm) and 0x7FFFFFFE
    val out = ByteArray(4 + 44 + pcmLen)
    out[0] = 1
    out[1] = (engineMode and 0xFF).toByte()
    out[2] = 0
    out[3] = 0
    val wavHdr = PcmAudioCapture.wavHeader(pcmLen.toLong(), sampleRateHz)
    System.arraycopy(wavHdr, 0, out, 4, 44)
    System.arraycopy(pcmBytes, 0, out, 48, pcmLen)
    return out
}

/**
 * Streaming multi-part 16 kHz mono 16-bit PCM chunk builder for long (multi-minute)
 * Mac Parakeet ANE / Whisper voice notes over UDP MD_CTRL_VOICE_AUDIO.
 */
internal fun buildDictationPcmChunkPayload(
    pcmChunk: ByteArray,
    pcmLength: Int,
    engineMode: Int = 0,
    isStart: Boolean,
    isFinal: Boolean,
    seq: Int,
): ByteArray {
    val maxBody = MdConstants.MAX_CTRL_IMAGE_BYTES - 4
    val safeLen = pcmLength.coerceIn(0, minOf(pcmChunk.size, maxBody)) and 0x7FFFFFFE
    val out = ByteArray(4 + safeLen)
    out[0] = 2
    out[1] = (engineMode and 0xFF).toByte()
    var flags = 0
    if (isStart) flags = flags or 0x01
    if (isFinal) flags = flags or 0x02
    out[2] = flags.toByte()
    out[3] = (seq and 0xFF).toByte()
    if (safeLen > 0) {
        System.arraycopy(pcmChunk, 0, out, 4, safeLen)
    }
    return out
}

internal fun formatDictationElapsed(elapsedMs: Long): String {
    val totalSec = (elapsedMs / 1000L).coerceAtLeast(0L)
    val mins = totalSec / 60L
    val secs = totalSec % 60L
    return "%d:%02d".format(mins, secs)
}

/**
 * Unified Mac dictation controller using [PcmAudioCapture] for Parakeet ANE / Whisper
 * (routing over UDP when Live Screen is connected, or HTTP POST /api/voice/dictate when
 * Live Screen is closed) and bounded SpeechRecognizer for Android engine.
 *
 * Eliminates upload thread leaks, AudioRecord session races, global volume muting,
 * and orphaned cache files.
 */
class MacDictationController(
    context: Context,
    private val onSendText: (String) -> Unit,
    private val onSendUdpAudio: (ByteArray) -> Int,
    private val onUploadHttpDictate: (wavFile: File, engine: DictationEngine) -> Boolean,
    private val isUdpLive: () -> Boolean,
    private val onStatusError: (String) -> Unit,
) {
    private val appContext = context.applicationContext
    private val mainHandler = Handler(Looper.getMainLooper())

    private val _state = MutableStateFlow(MacDictationState())
    val state: StateFlow<MacDictationState> = _state.asStateFlow()

    private class PcmSession(val id: Long, val engine: DictationEngine) {
        val stopRequested = AtomicBoolean(false)
        val cancelled = AtomicBoolean(false)
        @Volatile var activeRecorder: AudioRecord? = null
        @Volatile var workerThread: Thread? = null
    }

    private val sessionSeq = AtomicLong(0L)
    @Volatile private var activePcm: PcmSession? = null

    private var recognizer: SpeechRecognizer? = null
    private var focusRequest: AudioFocusRequest? = null
    private var activeEngine: DictationEngine = DictationEngine.PARAKEET
    private var androidActive = false
    private var userRequestedStop = false
    private var androidConsecutiveErrors = 0
    private var recordingStartMs = 0L
    private val accumulatedSegments = StringBuilder()
    private var lastPartialText = ""

    init {
        PcmAudioCapture.cleanupStaleTempFiles(appContext.cacheDir, TEMP_FILE_PREFIX)
    }

    private val clearTranscribingRunnable = Runnable {
        mainHandler.removeCallbacks(transcribingWatchdogRunnable)
        _state.update {
            if (it.isRecording) it else it.copy(isTranscribing = false, livePreview = "")
        }
    }

    private val transcribingWatchdogRunnable = Runnable {
        val current = _state.value
        if (current.isTranscribing && !current.isRecording) {
            Log.w(TAG, "Transcription watchdog elapsed; returning dictation button to idle")
            val pcm = activePcm
            if (pcm != null && pcm.stopRequested.get()) {
                activePcm = null
                pcm.cancelled.set(true)
                pcm.workerThread?.interrupt()
            }
            if (androidActive && userRequestedStop) {
                finalizeAndSendAndroidTextOnMain(extraSegment = lastPartialText)
                return@Runnable
            }
            _state.value = MacDictationState(engine = activeEngine)
        }
    }

    private val androidRestartRunnable = Runnable {
        if (androidActive && !userRequestedStop) {
            launchAndroidRecognizerCycleOnMain()
        }
    }

    private val androidStopFallbackRunnable = Runnable {
        if (androidActive && userRequestedStop) {
            finalizeAndSendAndroidTextOnMain(extraSegment = lastPartialText)
        }
    }

    private val androidElapsedTickRunnable = object : Runnable {
        override fun run() {
            if (!androidActive) return
            publishAndroidPreviewOnMain()
            mainHandler.postDelayed(this, 1_000L)
        }
    }

    fun startDictation(engine: DictationEngine) {
        mainHandler.post {
            startDictationOnMain(engine)
        }
    }

    fun finishDictation() {
        if (Looper.myLooper() == Looper.getMainLooper()) {
            finishDictationOnMain()
        } else {
            mainHandler.post {
                finishDictationOnMain()
            }
        }
    }

    fun toggleDictation(engine: DictationEngine) {
        mainHandler.post {
            when (nextDictationActionOnToggle(_state.value.phase)) {
                DictationToggleAction.IGNORE -> Unit
                DictationToggleAction.STOP_TO_TRANSCRIBING -> finishDictationOnMain()
                DictationToggleAction.START -> startDictationOnMain(engine)
            }
        }
    }

    fun cancelDictation() {
        mainHandler.post {
            cancelInternalOnMain()
        }
    }

    fun onHostPaused() {
        mainHandler.post {
            cancelInternalOnMain()
        }
    }

    fun release() {
        cancelDictation()
    }

    private fun startDictationOnMain(engine: DictationEngine) {
        cancelInternalOnMain()
        activeEngine = engine
        if (engine == DictationEngine.ANDROID) {
            startAndroidSpeechOnMain()
        } else {
            startMacPcmRecordingOnMain(engine)
        }
    }

    private fun enterTranscribingOnMain(engine: DictationEngine, preview: String = "Transcribing") {
        _state.value = MacDictationState(
            isRecording = false,
            isTranscribing = true,
            engine = engine,
            livePreview = preview,
        )
        mainHandler.removeCallbacks(transcribingWatchdogRunnable)
        mainHandler.postDelayed(transcribingWatchdogRunnable, MAX_TRANSCRIBING_TIMEOUT_MS)
    }

    private fun finishDictationOnMain() {
        val pcm = activePcm
        if (pcm != null && !pcm.stopRequested.get()) {
            pcm.stopRequested.set(true)
            // Transition optimistically on the exact tap frame so the UI immediately shows
            // the loading spinner instead of staying red while AudioRecord drains.
            enterTranscribingOnMain(pcm.engine)
            runCatching { pcm.activeRecorder?.stop() }
            return
        }
        if (androidActive && !userRequestedStop) {
            userRequestedStop = true
            mainHandler.removeCallbacks(androidRestartRunnable)
            mainHandler.removeCallbacks(androidElapsedTickRunnable)
            val rec = recognizer
            if (rec != null) {
                enterTranscribingOnMain(DictationEngine.ANDROID)
                runCatching { rec.stopListening() }
                mainHandler.removeCallbacks(androidStopFallbackRunnable)
                mainHandler.postDelayed(androidStopFallbackRunnable, ANDROID_STOP_FLUSH_TIMEOUT_MS)
            } else {
                finalizeAndSendAndroidTextOnMain(extraSegment = lastPartialText)
            }
        }
    }

    private fun cancelInternalOnMain() {
        mainHandler.removeCallbacks(clearTranscribingRunnable)
        mainHandler.removeCallbacks(transcribingWatchdogRunnable)
        mainHandler.removeCallbacks(androidRestartRunnable)
        mainHandler.removeCallbacks(androidStopFallbackRunnable)
        mainHandler.removeCallbacks(androidElapsedTickRunnable)
        androidActive = false
        userRequestedStop = false
        androidConsecutiveErrors = 0
        accumulatedSegments.setLength(0)
        lastPartialText = ""
        destroyRecognizerOnMain()
        releaseFocusOnMain()

        val pcm = activePcm
        activePcm = null
        if (pcm != null) {
            pcm.cancelled.set(true)
            pcm.stopRequested.set(true)
            runCatching { pcm.activeRecorder?.stop() }
            // Always interrupt worker even if it already entered upload phase.
            pcm.workerThread?.interrupt()
        }
        _state.value = MacDictationState(engine = activeEngine)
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

    private fun startAndroidSpeechOnMain() {
        if (!SpeechRecognizer.isRecognitionAvailable(appContext)) {
            onStatusError("Speech Recognition Unavailable")
            return
        }
        androidActive = true
        userRequestedStop = false
        androidConsecutiveErrors = 0
        recordingStartMs = SystemClock.elapsedRealtime()
        accumulatedSegments.setLength(0)
        lastPartialText = ""
        acquireFocusOnMain()
        _state.value = MacDictationState(
            isRecording = true,
            isTranscribing = false,
            engine = DictationEngine.ANDROID,
            livePreview = "0:00",
        )
        mainHandler.postDelayed(androidElapsedTickRunnable, 1_000L)
        launchAndroidRecognizerCycleOnMain()
    }

    private fun launchAndroidRecognizerCycleOnMain() {
        if (!androidActive || userRequestedStop) return
        destroyRecognizerOnMain()
        try {
            recognizer = SpeechRecognizer.createSpeechRecognizer(appContext).apply {
                setRecognitionListener(androidListener)
            }
            val intent = Intent(RecognizerIntent.ACTION_RECOGNIZE_SPEECH).apply {
                putExtra(RecognizerIntent.EXTRA_LANGUAGE_MODEL, RecognizerIntent.LANGUAGE_MODEL_FREE_FORM)
                putExtra(RecognizerIntent.EXTRA_PARTIAL_RESULTS, true)
                putExtra(RecognizerIntent.EXTRA_MAX_RESULTS, 1)
                putExtra(RecognizerIntent.EXTRA_CALLING_PACKAGE, appContext.packageName)
                putExtra(RecognizerIntent.EXTRA_SPEECH_INPUT_POSSIBLY_COMPLETE_SILENCE_LENGTH_MILLIS, 4_000L)
                putExtra(RecognizerIntent.EXTRA_SPEECH_INPUT_COMPLETE_SILENCE_LENGTH_MILLIS, 6_000L)
            }
            recognizer?.startListening(intent)
        } catch (ex: Exception) {
            Log.w(TAG, "Failed to start Android speech dictation cycle", ex)
            handleAndroidErrorOnMain("Dictation Failed")
        }
    }

    private fun handleAndroidErrorOnMain(message: String) {
        androidConsecutiveErrors++
        if (androidConsecutiveErrors > MAX_ANDROID_ERRORS) {
            if (accumulatedSegments.isNotEmpty() || lastPartialText.isNotBlank()) {
                finalizeAndSendAndroidTextOnMain(lastPartialText)
            } else {
                cancelInternalOnMain()
                onStatusError(message)
            }
            return
        }
        val backoffMs = (ANDROID_ERROR_BASE_MS shl (androidConsecutiveErrors - 1).coerceAtMost(4))
            .coerceAtMost(ANDROID_ERROR_MAX_MS)
        mainHandler.removeCallbacks(androidRestartRunnable)
        mainHandler.postDelayed(androidRestartRunnable, backoffMs)
    }

    private fun appendSegment(segment: String) {
        val clean = segment.trim()
        if (clean.isEmpty()) return
        if (accumulatedSegments.isNotEmpty()) {
            accumulatedSegments.append(' ')
        }
        accumulatedSegments.append(clean)
    }

    private fun publishAndroidPreviewOnMain() {
        val elapsed = formatDictationElapsed(SystemClock.elapsedRealtime() - recordingStartMs)
        val combined = buildCombinedAndroidText(lastPartialText)
        val preview = if (combined.isNotEmpty()) {
            val tailWords = combined.split(Regex("\\s+")).takeLast(4).joinToString(" ")
            "$elapsed $tailWords"
        } else {
            "Recording $elapsed"
        }
        _state.update { it.copy(livePreview = preview) }
    }

    private fun buildCombinedAndroidText(extraSegment: String): String {
        val cleanExtra = extraSegment.trim()
        val base = accumulatedSegments.toString().trim()
        return when {
            base.isEmpty() -> cleanExtra
            cleanExtra.isEmpty() -> base
            else -> "$base $cleanExtra"
        }
    }

    private fun finalizeAndSendAndroidTextOnMain(extraSegment: String) {
        val fullText = buildCombinedAndroidText(extraSegment)
        cancelInternalOnMain()
        if (fullText.isNotEmpty()) {
            onSendText(fullText)
        }
    }

    private fun startMacPcmRecordingOnMain(engine: DictationEngine) {
        val session = PcmSession(sessionSeq.incrementAndGet(), engine)
        activePcm = session
        recordingStartMs = SystemClock.elapsedRealtime()
        _state.value = MacDictationState(
            isRecording = true,
            isTranscribing = false,
            engine = engine,
            livePreview = "Recording 0:00",
        )

        val engineMode = if (engine == DictationEngine.WHISPER) 1 else 0
        val worker = Thread(
            {
                val useUdpAtStart = isUdpLive()
                val suffix = if (useUdpAtStart) ".pcm" else ".wav"
                val tmpFile = File(appContext.cacheDir, "${TEMP_FILE_PREFIX}${session.id}$suffix")
                var totalPcmBytes = 0L
                var lastShownSec = 0L
                val maxPcmBytes = MAX_MAC_RECORDING_SECONDS.toLong() * PcmAudioCapture.BYTES_PER_SECOND

                try {
                    totalPcmBytes = PcmAudioCapture.captureToFile(
                        context = appContext,
                        outputFile = tmpFile,
                        writeWavHeader = !useUdpAtStart,
                        shouldStop = { session.stopRequested.get() || session.cancelled.get() },
                        maxBytes = maxPcmBytes,
                        onActiveRecorder = { rec -> session.activeRecorder = rec },
                        onProgress = { _, bytes ->
                            val elapsedSec = bytes / PcmAudioCapture.BYTES_PER_SECOND
                            if (elapsedSec != lastShownSec) {
                                lastShownSec = elapsedSec
                                val label = "Recording ${formatDictationElapsed(elapsedSec * 1000L)}"
                                mainHandler.post {
                                    if (activePcm === session && !session.stopRequested.get()) {
                                        _state.update { it.copy(livePreview = label) }
                                    }
                                }
                            }
                        },
                    )
                } catch (ex: Throwable) {
                    if (!session.cancelled.get()) {
                        Log.w(TAG, "Mac dictation capture failed", ex)
                        mainHandler.post {
                            if (activePcm === session) {
                                activePcm = null
                                mainHandler.removeCallbacks(transcribingWatchdogRunnable)
                                _state.value = MacDictationState(engine = engine)
                                onStatusError(ex.message ?: "Microphone Unavailable")
                            }
                        }
                    }
                    runCatching { tmpFile.delete() }
                    return@Thread
                }

                var completedCleanly = false
                try {
                    if (session.cancelled.get() || Thread.currentThread().isInterrupted || totalPcmBytes < 1600L) {
                        completedCleanly = true
                        mainHandler.post {
                            if (activePcm === session) {
                                activePcm = null
                                mainHandler.removeCallbacks(transcribingWatchdogRunnable)
                                _state.value = MacDictationState(engine = engine)
                            }
                        }
                        return@Thread
                    }

                    mainHandler.post {
                        if (activePcm === session) {
                            enterTranscribingOnMain(engine)
                        }
                    }

                    val usedUdp = useUdpAtStart && isUdpLive()
                    val sentOk = if (usedUdp) {
                        val singleShotLimit = SINGLE_SHOT_WAV_MAX_SECONDS.toLong() * PcmAudioCapture.BYTES_PER_SECOND
                        if (totalPcmBytes <= singleShotLimit) {
                            val pcmBytes = tmpFile.readBytes()
                            val payload = buildDictationWavPayload(
                                pcmBytes = pcmBytes,
                                sampleRateHz = PcmAudioCapture.SAMPLE_RATE_HZ,
                                engineMode = engineMode,
                            )
                            payload != null && sendUdpWithBackoff(session, payload)
                        } else {
                            uploadMultipartPcmFile(session, tmpFile, totalPcmBytes, engineMode)
                        }
                    } else {
                        val wavFile = if (useUdpAtStart) {
                            val converted = File(appContext.cacheDir, "${TEMP_FILE_PREFIX}${session.id}_http.wav")
                            wrapPcmFileAsWav(tmpFile, totalPcmBytes, converted)
                            converted
                        } else {
                            tmpFile
                        }
                        try {
                            onUploadHttpDictate(wavFile, engine)
                        } finally {
                            if (wavFile !== tmpFile) {
                                runCatching { wavFile.delete() }
                            }
                        }
                    }

                    val totalSec = (totalPcmBytes / PcmAudioCapture.BYTES_PER_SECOND).coerceAtLeast(1L)
                    completedCleanly = true
                    mainHandler.post {
                        if (activePcm !== session) return@post
                        activePcm = null
                        if (session.cancelled.get()) {
                            mainHandler.removeCallbacks(transcribingWatchdogRunnable)
                            _state.value = MacDictationState(engine = engine)
                        } else if (!sentOk) {
                            mainHandler.removeCallbacks(transcribingWatchdogRunnable)
                            _state.value = MacDictationState(engine = engine)
                            onStatusError("Audio Send Failed")
                        } else if (usedUdp) {
                            enterTranscribingOnMain(engine)
                            val holdMs = (totalSec * 120L + 1_500L).coerceIn(1_500L, 12_000L)
                            mainHandler.removeCallbacks(clearTranscribingRunnable)
                            mainHandler.postDelayed(clearTranscribingRunnable, holdMs)
                        } else {
                            mainHandler.removeCallbacks(transcribingWatchdogRunnable)
                            _state.value = MacDictationState(engine = engine)
                        }
                    }
                } catch (ex: Throwable) {
                    if (!session.cancelled.get()) {
                        Log.w(TAG, "Mac dictation upload failed", ex)
                    }
                } finally {
                    runCatching { tmpFile.delete() }
                    if (!completedCleanly) {
                        mainHandler.post {
                            if (activePcm === session) {
                                activePcm = null
                                mainHandler.removeCallbacks(transcribingWatchdogRunnable)
                                _state.value = MacDictationState(engine = engine)
                                if (!session.cancelled.get()) {
                                    onStatusError("Audio Send Failed")
                                }
                            }
                        }
                    }
                }
            },
            "FastControl-MacDictate",
        )
        worker.isDaemon = true
        session.workerThread = worker
        worker.start()
    }

    private fun wrapPcmFileAsWav(pcmFile: File, pcmBytes: Long, wavOut: File) {
        wavOut.outputStream().use { out ->
            out.write(PcmAudioCapture.wavHeader(pcmBytes))
            pcmFile.inputStream().use { input -> input.copyTo(out) }
        }
    }

    private fun uploadMultipartPcmFile(
        session: PcmSession,
        pcmFile: File,
        totalBytes: Long,
        engineMode: Int,
    ): Boolean {
        val chunkBytes = STREAM_CHUNK_SECONDS * PcmAudioCapture.BYTES_PER_SECOND
        val totalChunks = ((totalBytes + chunkBytes - 1L) / chunkBytes).toInt().coerceAtLeast(1)
        val readBuf = ByteArray(chunkBytes)
        var seq = 0

        FileInputStream(pcmFile).use { input ->
            var remaining = totalBytes
            while (remaining > 0L) {
                if (session.cancelled.get() || Thread.currentThread().isInterrupted) return false
                val target = minOf(remaining, chunkBytes.toLong()).toInt()
                var filled = 0
                while (filled < target) {
                    val n = input.read(readBuf, filled, target - filled)
                    if (n <= 0) break
                    filled += n
                }
                if (filled <= 0) break
                remaining -= filled.toLong()
                val isStart = (seq == 0)
                val isFinal = (remaining <= 0L)
                val chunkNum = seq + 1
                mainHandler.post {
                    if (activePcm === session) {
                        _state.update {
                            it.copy(
                                isRecording = false,
                                isTranscribing = true,
                                livePreview = "Uploading $chunkNum/$totalChunks",
                            )
                        }
                    }
                }
                val pkt = buildDictationPcmChunkPayload(
                    pcmChunk = readBuf,
                    pcmLength = filled,
                    engineMode = engineMode,
                    isStart = isStart,
                    isFinal = isFinal,
                    seq = seq,
                )
                if (!sendUdpWithBackoff(session, pkt)) {
                    return false
                }
                seq++
                if (!isFinal) {
                    try {
                        Thread.sleep(20L)
                    } catch (_: InterruptedException) {
                        return false
                    }
                }
            }
        }
        return seq > 0
    }

    private fun sendUdpWithBackoff(session: PcmSession, payload: ByteArray): Boolean {
        for (attempt in 0 until MAX_SEND_RETRIES) {
            if (session.cancelled.get() || Thread.currentThread().isInterrupted) return false
            val rc = onSendUdpAudio(payload)
            if (rc == 0) return true
            if (rc != MdConstants.ERR_BUSY) return false
            try {
                Thread.sleep(SEND_RETRY_DELAY_MS)
            } catch (_: InterruptedException) {
                return false
            }
        }
        return false
    }

    private fun destroyRecognizerOnMain() {
        val old = recognizer
        recognizer = null
        if (old != null) {
            runCatching { old.cancel() }
            runCatching { old.destroy() }
        }
    }

    private val androidListener = object : RecognitionListener {
        override fun onReadyForSpeech(params: Bundle?) {
            androidConsecutiveErrors = 0
        }

        override fun onBeginningOfSpeech() {
            androidConsecutiveErrors = 0
        }

        override fun onRmsChanged(rmsdB: Float) = Unit
        override fun onBufferReceived(buffer: ByteArray?) = Unit
        override fun onEndOfSpeech() = Unit

        override fun onPartialResults(partialResults: Bundle?) {
            if (!androidActive) return
            val text = partialResults
                ?.getStringArrayList(SpeechRecognizer.RESULTS_RECOGNITION)
                ?.firstOrNull()
                ?.trim()
                .orEmpty()
            if (text.isNotEmpty()) {
                androidConsecutiveErrors = 0
                lastPartialText = text
                publishAndroidPreviewOnMain()
            }
        }

        override fun onResults(results: Bundle?) {
            if (!androidActive) return
            androidConsecutiveErrors = 0
            val text = results
                ?.getStringArrayList(SpeechRecognizer.RESULTS_RECOGNITION)
                ?.firstOrNull()
                ?.trim()
                .orEmpty()
                .ifEmpty { lastPartialText.trim() }
            if (userRequestedStop) {
                finalizeAndSendAndroidTextOnMain(extraSegment = text)
            } else {
                appendSegment(text)
                lastPartialText = ""
                publishAndroidPreviewOnMain()
                mainHandler.removeCallbacks(androidRestartRunnable)
                mainHandler.postDelayed(androidRestartRunnable, ANDROID_RESTART_DELAY_MS)
            }
        }

        override fun onError(error: Int) {
            if (!androidActive) return
            if (error == SpeechRecognizer.ERROR_INSUFFICIENT_PERMISSIONS) {
                cancelInternalOnMain()
                onStatusError("Microphone Permission Required")
                return
            }
            if (userRequestedStop) {
                finalizeAndSendAndroidTextOnMain(extraSegment = lastPartialText)
                return
            }
            if (lastPartialText.isNotBlank()) {
                appendSegment(lastPartialText)
                lastPartialText = ""
                publishAndroidPreviewOnMain()
            }
            if (error == SpeechRecognizer.ERROR_NO_MATCH || error == SpeechRecognizer.ERROR_SPEECH_TIMEOUT) {
                androidConsecutiveErrors = 0
                mainHandler.removeCallbacks(androidRestartRunnable)
                mainHandler.postDelayed(androidRestartRunnable, ANDROID_RESTART_DELAY_MS)
                return
            }
            handleAndroidErrorOnMain("Speech Recognition Unavailable")
        }

        override fun onEvent(eventType: Int, params: Bundle?) = Unit
    }

    companion object {
        private const val TAG = "FastControlDictate"
        private const val TEMP_FILE_PREFIX = "fc_dictate_"
        private const val SINGLE_SHOT_WAV_MAX_SECONDS = 50
        private const val STREAM_CHUNK_SECONDS = 40
        private const val MAX_MAC_RECORDING_SECONDS = 1_800
        private const val MAX_SEND_RETRIES = 80
        private const val SEND_RETRY_DELAY_MS = 40L
        private const val ANDROID_RESTART_DELAY_MS = 60L
        private const val ANDROID_STOP_FLUSH_TIMEOUT_MS = 650L
        private const val MAX_ANDROID_ERRORS = 6
        private const val ANDROID_ERROR_BASE_MS = 250L
        private const val ANDROID_ERROR_MAX_MS = 4_000L
        private const val MAX_TRANSCRIBING_TIMEOUT_MS = 45_000L
    }
}
