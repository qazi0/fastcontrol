package net.siraj.fastcontrol.voice

import android.annotation.SuppressLint
import android.content.Context
import android.media.AudioAttributes
import android.media.AudioFocusRequest
import android.media.AudioFormat
import android.media.AudioManager
import android.media.AudioRecord
import android.media.MediaRecorder
import java.io.BufferedOutputStream
import java.io.File
import java.io.FileOutputStream
import java.io.RandomAccessFile
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.util.concurrent.atomic.AtomicBoolean
import kotlin.math.sqrt

/**
 * Single shared 16 kHz mono 16-bit PCM AudioRecord capture utility used across BOTH
 * Chat dictation (VoiceRecorder) and Mac dictation (MacDictationController).
 *
 * Guarantees:
 * - Explicit AudioFocus request/abandon (never mutates global system stream volumes)
 * - Per-session cancellation token checking Thread.isInterrupted() and calling record.stop()
 *   so AudioRecord.read() unblocks promptly on cancel
 * - Deterministic startup sweep of stale temp recordings left after OS kill
 */
object PcmAudioCapture {
    const val SAMPLE_RATE_HZ = 16_000
    const val BYTES_PER_SECOND = SAMPLE_RATE_HZ * 2

    fun requestTransientFocus(context: Context): AudioFocusRequest? {
        val mgr = context.applicationContext.getSystemService(Context.AUDIO_SERVICE) as? AudioManager
            ?: return null
        val attrs = AudioAttributes.Builder()
            .setUsage(AudioAttributes.USAGE_ASSISTANCE_ACCESSIBILITY)
            .setContentType(AudioAttributes.CONTENT_TYPE_SPEECH)
            .build()
        val req = AudioFocusRequest.Builder(AudioManager.AUDIOFOCUS_GAIN_TRANSIENT_EXCLUSIVE)
            .setAudioAttributes(attrs)
            .setAcceptsDelayedFocusGain(false)
            .setOnAudioFocusChangeListener {}
            .build()
        runCatching { mgr.requestAudioFocus(req) }
        return req
    }

    fun abandonFocus(context: Context, req: AudioFocusRequest?) {
        if (req == null) return
        val mgr = context.applicationContext.getSystemService(Context.AUDIO_SERVICE) as? AudioManager
            ?: return
        runCatching { mgr.abandonAudioFocusRequest(req) }
    }

    fun cleanupStaleTempFiles(dir: File, prefix: String, maxAgeMs: Long = 12L * 60L * 60L * 1000L) {
        if (!dir.isDirectory) return
        val cutoff = System.currentTimeMillis() - maxAgeMs
        dir.listFiles()?.forEach { f ->
            if (f.isFile && f.name.startsWith(prefix) && f.lastModified() < cutoff) {
                runCatching { f.delete() }
            }
        }
    }

    fun wavHeader(pcmBytes: Long, sampleRateHz: Int = SAMPLE_RATE_HZ): ByteArray {
        val byteRate = sampleRateHz * 2
        return ByteBuffer.allocate(44).order(ByteOrder.LITTLE_ENDIAN)
            .put("RIFF".toByteArray())
            .putInt((pcmBytes + 36L).toInt())
            .put("WAVEfmt ".toByteArray())
            .putInt(16)
            .putShort(1)
            .putShort(1)
            .putInt(sampleRateHz)
            .putInt(byteRate)
            .putShort(2)
            .putShort(16)
            .put("data".toByteArray())
            .putInt(pcmBytes.toInt())
            .array()
    }

    /**
     * Captures 16 kHz mono 16-bit PCM directly into [outputFile] (with optional 44-byte WAV
     * header if [writeWavHeader] is true) until [shouldStop] becomes true, [maxBytes] is
     * reached, or the thread is interrupted.
     */
    @SuppressLint("MissingPermission")
    fun captureToFile(
        context: Context,
        outputFile: File,
        writeWavHeader: Boolean,
        shouldStop: () -> Boolean,
        maxBytes: Long,
        onActiveRecorder: (AudioRecord?) -> Unit = {},
        onStarted: () -> Unit = {},
        onProgress: (level: Double, pcmBytes: Long) -> Unit = { _, _ -> },
    ): Long {
        val minBuf = AudioRecord.getMinBufferSize(
            SAMPLE_RATE_HZ,
            AudioFormat.CHANNEL_IN_MONO,
            AudioFormat.ENCODING_PCM_16BIT,
        )
        check(minBuf > 0) { "Microphone Is Unavailable" }
        val audio = AudioRecord(
            MediaRecorder.AudioSource.VOICE_RECOGNITION,
            SAMPLE_RATE_HZ,
            AudioFormat.CHANNEL_IN_MONO,
            AudioFormat.ENCODING_PCM_16BIT,
            maxOf(minBuf * 2, 8192),
        )
        check(audio.state == AudioRecord.STATE_INITIALIZED) {
            runCatching { audio.release() }
            "Microphone Is Unavailable"
        }

        val focusReq = requestTransientFocus(context)
        val released = AtomicBoolean(false)
        fun releaseAudio() {
            if (released.compareAndSet(false, true)) {
                onActiveRecorder(null)
                runCatching { audio.stop() }
                runCatching { audio.release() }
                abandonFocus(context, focusReq)
            }
        }

        var totalBytes = 0L
        try {
            onActiveRecorder(audio)
            audio.startRecording()
            check(audio.recordingState == AudioRecord.RECORDSTATE_RECORDING) {
                "Could Not Start Recording"
            }
            onStarted()

            val samples = ShortArray(800)
            val leBuf = ByteBuffer.allocate(samples.size * 2).order(ByteOrder.LITTLE_ENDIAN)

            if (writeWavHeader) {
                RandomAccessFile(outputFile, "rw").use { out ->
                    out.write(ByteArray(44))
                    while (!shouldStop() && !Thread.currentThread().isInterrupted && totalBytes < maxBytes) {
                        val count = audio.read(samples, 0, samples.size)
                        if (count < 0) {
                            if (shouldStop() || Thread.currentThread().isInterrupted) break
                            error("Microphone Recording Failed")
                        }
                        if (count == 0) continue
                        leBuf.clear()
                        var energy = 0.0
                        for (i in 0 until count) {
                            leBuf.putShort(samples[i])
                            val v = samples[i] / 32768.0
                            energy += v * v
                        }
                        val chunkBytes = count * 2
                        out.write(leBuf.array(), 0, chunkBytes)
                        totalBytes += chunkBytes
                        onProgress(sqrt(energy / count), totalBytes)
                    }
                    releaseAudio()
                    out.seek(0)
                    out.write(wavHeader(totalBytes))
                }
            } else {
                BufferedOutputStream(FileOutputStream(outputFile), 16 * 1024).use { out ->
                    while (!shouldStop() && !Thread.currentThread().isInterrupted && totalBytes < maxBytes) {
                        val count = audio.read(samples, 0, samples.size)
                        if (count < 0) {
                            if (shouldStop() || Thread.currentThread().isInterrupted) break
                            error("Microphone Recording Failed")
                        }
                        if (count == 0) continue
                        leBuf.clear()
                        var energy = 0.0
                        for (i in 0 until count) {
                            leBuf.putShort(samples[i])
                            val v = samples[i] / 32768.0
                            energy += v * v
                        }
                        val chunkBytes = count * 2
                        out.write(leBuf.array(), 0, chunkBytes)
                        totalBytes += chunkBytes
                        onProgress(sqrt(energy / count), totalBytes)
                    }
                    out.flush()
                }
                releaseAudio()
            }
            return totalBytes
        } finally {
            releaseAudio()
        }
    }
}
