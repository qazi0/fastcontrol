package net.siraj.fastcontrol.session

import android.media.AudioAttributes
import android.media.AudioFormat
import android.media.AudioManager
import android.media.AudioTrack
import android.os.Build
import android.os.Process
import java.util.concurrent.ArrayBlockingQueue
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicBoolean

/**
 * Low-latency PCM16 stereo AudioTrack player fed by encrypted UDP MD_MSG_AUDIO_FRAME packets.
 * Uses a bounded queue (~80 ms max) so audio never drifts behind video or stalls the UDP thread.
 */
class ScreenAudioPlayer {
    private val queue = ArrayBlockingQueue<ByteArray>(16)
    private val running = AtomicBoolean(false)

    @Volatile private var activeSampleRate: Int = 48000
    @Volatile private var worker: Thread? = null
    private val lock = Any()

    fun start(sampleRate: Int = 48000) {
        val sr = sampleRate.coerceIn(8000, 96000)
        synchronized(lock) {
            if (running.get() && activeSampleRate == sr && worker != null) return
        }
        stop()
        synchronized(lock) {
            activeSampleRate = sr
            queue.clear()
            running.set(true)
            val t = Thread({ runPlaybackLoop(sr) }, "FastControl-Audio")
            worker = t
            t.start()
        }
    }

    fun enqueue(pcmBytes: ByteArray, sampleRate: Int) {
        if (!running.get() || pcmBytes.isEmpty()) return
        val sr = sampleRate.coerceIn(8000, 96000)
        if (sr != activeSampleRate) {
            start(sr)
        }
        if (!queue.offer(pcmBytes)) {
            queue.poll()
            queue.offer(pcmBytes)
        }
    }

    fun stop() {
        val t: Thread?
        synchronized(lock) {
            running.set(false)
            t = worker
            worker = null
        }
        queue.clear()
        t?.interrupt()
        if (t != null && t !== Thread.currentThread()) {
            runCatching { t.join(500) }
        }
    }

    private fun runPlaybackLoop(sampleRate: Int) {
        runCatching { Process.setThreadPriority(Process.THREAD_PRIORITY_AUDIO) }
        var track: AudioTrack? = null
        try {
            val minBuf = AudioTrack.getMinBufferSize(
                sampleRate,
                AudioFormat.CHANNEL_OUT_STEREO,
                AudioFormat.ENCODING_PCM_16BIT,
            ).coerceAtLeast(3840)
            val attrs = AudioAttributes.Builder()
                .setUsage(AudioAttributes.USAGE_MEDIA)
                .setContentType(AudioAttributes.CONTENT_TYPE_MUSIC)
                .build()
            val fmt = AudioFormat.Builder()
                .setSampleRate(sampleRate)
                .setChannelMask(AudioFormat.CHANNEL_OUT_STEREO)
                .setEncoding(AudioFormat.ENCODING_PCM_16BIT)
                .build()
            val builder = AudioTrack.Builder()
                .setAudioAttributes(attrs)
                .setAudioFormat(fmt)
                .setTransferMode(AudioTrack.MODE_STREAM)
                .setBufferSizeInBytes(minBuf.coerceAtLeast(7680))
                .setSessionId(AudioManager.AUDIO_SESSION_ID_GENERATE)
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
                builder.setPerformanceMode(AudioTrack.PERFORMANCE_MODE_LOW_LATENCY)
            }
            track = builder.build()
            if (track.state != AudioTrack.STATE_INITIALIZED) {
                track.release()
                return
            }
            track.play()
            while (running.get()) {
                val chunk = try {
                    queue.poll(40, TimeUnit.MILLISECONDS)
                } catch (_: InterruptedException) {
                    break
                } ?: continue
                if (!running.get()) break
                var offset = 0
                while (offset < chunk.size && running.get()) {
                    val written = track.write(chunk, offset, chunk.size - offset)
                    if (written <= 0) break
                    offset += written
                }
            }
        } catch (_: Throwable) {
            // Audio device unavailable or torn down during playback.
        } finally {
            runCatching { track?.pause() }
            runCatching { track?.flush() }
            runCatching { track?.stop() }
            runCatching { track?.release() }
        }
    }
}
