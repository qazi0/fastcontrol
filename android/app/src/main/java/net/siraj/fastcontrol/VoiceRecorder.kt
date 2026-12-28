package net.siraj.fastcontrol

import android.annotation.SuppressLint
import android.content.Context
import android.media.AudioRecord
import android.media.MediaRecorder
import net.siraj.fastcontrol.session.DictationEngine
import net.siraj.fastcontrol.session.ScreenIdentityStore
import net.siraj.fastcontrol.voice.PcmAudioCapture
import okhttp3.Call
import okhttp3.MediaType.Companion.toMediaType
import okhttp3.OkHttpClient
import okhttp3.Request
import okhttp3.RequestBody.Companion.asRequestBody
import org.json.JSONObject
import java.io.File

/** Captures audio on one worker using the shared PcmAudioCapture helper and uploads after stop. */
class VoiceRecorder(
    context: Context,
    private val recordingChanged: () -> Unit,
    private val emit: (JSONObject) -> Unit,
) {
    private val appContext = context.applicationContext

    private class Session(val id: String, val compressed: Boolean) {
        @Volatile var stopped = false
        @Volatile var cancelled = false
        @Volatile var server: Server? = null
        @Volatile var base = ""
        @Volatile var call: Call? = null
        @Volatile var activeRecorder: AudioRecord? = null
        @Volatile var workerThread: Thread? = null
    }

    private val lock = Any()
    private var current: Session? = null
    val isBusy: Boolean get() = synchronized(lock) { current != null }
    val isRecording: Boolean
        get() = synchronized(lock) { current?.let { !it.stopped && !it.cancelled } == true }
    private val client: OkHttpClient = HttpClients.voice

    init {
        PcmAudioCapture.cleanupStaleTempFiles(File(appContext.filesDir, "voice"), "recording-")
    }

    companion object {
        private const val MAX_PCM_BYTES = 120L * 1024L * 1024L

        fun savedFile(ctx: Context, path: String): File? = try {
            val dir = File(ctx.filesDir, "voice").canonicalFile
            File(path).canonicalFile.takeIf { it.parentFile == dir && it.name.startsWith("recording-") && it.isFile }
        } catch (_: Exception) {
            null
        }
    }

    private fun newRecording(suffix: String): File {
        val dir = File(appContext.filesDir, "voice").apply { mkdirs() }
        return File.createTempFile("recording-", suffix, dir)
    }

    private fun event(s: Session, type: String, extra: JSONObject = JSONObject()) {
        synchronized(lock) {
            if (current !== s || s.cancelled) return
            emit(extra.put("type", type).put("id", s.id))
        }
    }

    @SuppressLint("MissingPermission")
    fun start(id: String, compressed: Boolean = false) {
        val s = synchronized(lock) {
            if (current != null) return
            Session(id, compressed).also { current = it }
        }
        recordingChanged()
        val worker = Thread({
            var file: File? = null
            var complete = false
            try {
                if (s.compressed) {
                    file = newRecording(".m4a")
                    captureAac(s, file)
                } else {
                    file = newRecording(".wav")
                    PcmAudioCapture.captureToFile(
                        context = appContext,
                        outputFile = file,
                        writeWavHeader = true,
                        shouldStop = { s.stopped || s.cancelled },
                        maxBytes = MAX_PCM_BYTES,
                        onActiveRecorder = { rec -> s.activeRecorder = rec },
                        onStarted = { event(s, "recording") },
                        onProgress = { level, pcmBytes ->
                            event(
                                s,
                                "level",
                                JSONObject()
                                    .put("level", level)
                                    .put("seconds", pcmBytes.toDouble() / PcmAudioCapture.BYTES_PER_SECOND),
                            )
                        },
                    )
                }
                s.stopped = true
                recordingChanged()
                if (s.cancelled) return@Thread
                check(s.server != null) { "Recording Ended. Your Audio Is Saved" }
                check(if (s.compressed) file.length() >= 100 else file.length() >= 3244) { "Record A Little Longer" }
                transcribe(s, file)
                complete = true
            } catch (e: Exception) {
                if (!s.cancelled) {
                    failure(s, file, e.message ?: "Voice Recording Failed")
                }
            } finally {
                s.stopped = true
                s.activeRecorder = null
                recordingChanged()
                try {
                    if (complete || s.cancelled || file?.length() == 0L) file?.delete()
                } finally {
                    synchronized(lock) { if (current === s) current = null }
                    recordingChanged()
                }
            }
        }, "RelayVoice")
        s.workerThread = worker
        worker.start()
    }

    @Suppress("DEPRECATION")
    @SuppressLint("MissingPermission")
    private fun captureAac(s: Session, file: File) {
        val focusReq = PcmAudioCapture.requestTransientFocus(appContext)
        val audio = MediaRecorder()
        try {
            audio.setAudioSource(MediaRecorder.AudioSource.VOICE_RECOGNITION)
            audio.setOutputFormat(MediaRecorder.OutputFormat.MPEG_4)
            audio.setAudioEncoder(MediaRecorder.AudioEncoder.AAC)
            audio.setAudioSamplingRate(PcmAudioCapture.SAMPLE_RATE_HZ)
            audio.setAudioChannels(1)
            audio.setAudioEncodingBitRate(32000)
            audio.setOutputFile(file.absolutePath)
            audio.prepare()
            audio.start()
            event(s, "recording")
            val started = System.nanoTime()
            while (!s.stopped && !s.cancelled) {
                event(
                    s,
                    "level",
                    JSONObject()
                        .put("level", audio.maxAmplitude / 32768.0)
                        .put("seconds", (System.nanoTime() - started) / 1_000_000_000.0),
                )
                try {
                    Thread.sleep(50)
                } catch (_: InterruptedException) {
                    break
                }
            }
            runCatching { audio.stop() }
        } finally {
            runCatching { audio.release() }
            PcmAudioCapture.abandonFocus(appContext, focusReq)
        }
    }

    private fun failure(s: Session, file: File?, message: String) {
        val saved = file?.takeIf { it.isFile && it.length() > 0 }
        event(
            s,
            "error",
            JSONObject()
                .put("message", message)
                .put("retryable", saved != null)
                .put("audioPath", saved?.absolutePath ?: "")
                .put("compressed", s.compressed),
        )
    }

    private fun transcribe(s: Session, file: File) {
        val server = s.server ?: error("Reconnect To The Computer And Retry")
        event(s, "transcribing")
        val started = System.nanoTime()
        val prefs = runCatching { ScreenIdentityStore(appContext).loadClientPrefs() }.getOrNull()
        val engineQuery = when (prefs?.dictationEngine) {
            DictationEngine.WHISPER -> "?engine=whisper"
            else -> "?engine=parakeet"
        }
        val request = Request.Builder()
            .url(s.base.trimEnd('/') + "/transcribe" + engineQuery)
            .header("Authorization", "Bearer " + server.token)
            .post(file.asRequestBody((if (s.compressed) "audio/mp4" else "audio/wav").toMediaType()))
            .build()
        val call = RelayTLS.client(server, client).newCall(request)
        s.call = call
        if (s.cancelled) {
            call.cancel()
            return
        }
        call.execute().use { response ->
            val body = response.body?.string() ?: ""
            val data = try { JSONObject(body) } catch (_: Exception) { JSONObject() }
            check(response.isSuccessful) { data.optString("error").ifEmpty { "Could Not Transcribe On The Computer" } }
            val text = data.optString("text").trim()
            check(text.isNotEmpty()) { "No Speech Detected" }
            event(
                s,
                "transcript",
                JSONObject()
                    .put("text", text)
                    .put("durationMs", data.optLong("durationMs"))
                    .put("totalMs", (System.nanoTime() - started) / 1_000_000)
                    .put("audioBytes", data.optLong("audioBytes", file.length()))
                    .put("uploadBytes", file.length()),
            )
        }
    }

    fun retry(id: String, path: String, compressed: Boolean, server: Server, base: String): Boolean {
        val file = savedFile(appContext, path) ?: return false
        val s = synchronized(lock) {
            if (current != null) return false
            Session(id, compressed).also {
                it.stopped = true
                it.server = server
                it.base = base
                current = it
            }
        }
        val worker = Thread({
            var complete = false
            try {
                transcribe(s, file)
                complete = true
            } catch (e: Exception) {
                if (!s.cancelled) {
                    failure(s, file, e.message ?: "Could Not Transcribe. Your Recording Is Saved")
                }
            } finally {
                if (complete || s.cancelled) file.delete()
                synchronized(lock) { if (current === s) current = null }
                recordingChanged()
            }
        }, "RelayVoiceRetry")
        s.workerThread = worker
        worker.start()
        return true
    }

    fun finish(server: Server, base: String) {
        synchronized(lock) {
            current?.let {
                it.server = server
                it.base = base
                it.stopped = true
                runCatching { it.activeRecorder?.stop() }
            }
        }
        recordingChanged()
    }

    fun cancel() {
        synchronized(lock) {
            current?.let {
                it.cancelled = true
                it.stopped = true
                runCatching { it.activeRecorder?.stop() }
                it.call?.cancel()
                it.workerThread?.interrupt()
            }
        }
        recordingChanged()
    }
}
