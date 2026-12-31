package net.siraj.fastcontrol.host.shell

import android.annotation.SuppressLint
import android.content.ComponentName
import android.content.Context
import android.content.Intent
import android.media.AudioAttributes
import android.media.AudioFormat
import android.media.AudioManager
import android.media.AudioRecord
import android.media.MediaRecorder
import android.os.Build
import android.os.Looper
import android.os.Parcel
import android.os.SystemClock
import java.io.IOException
import java.lang.ref.WeakReference
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicInteger
import kotlin.math.abs

/**
 * Internal Android audio capture under UID 2000 producing 48 kHz stereo PCM16
 * chunks (240 frames = 960 bytes = 5 ms, fitting 1:1 into `MD_MAX_AUDIO_PAYLOAD`).
 *
 * - Android 13-16 (API 33+): hidden `AudioPolicy` playback capture (`ROUTE_FLAG_LOOP_BACK_RENDER`
 *   or `ROUTE_FLAG_LOOP_BACK`), with automatic fallback to `REMOTE_SUBMIX`.
 * - Android 11-12 (API 30-32): `AudioRecord` `REMOTE_SUBMIX` with Vivo `native_setup` reflection
 *   fallback and Android 11 foreground `HeapDumpActivity` workaround.
 */
@SuppressLint("PrivateApi", "BlockedPrivateApi", "SoonBlockedPrivateApi", "DiscouragedPrivateApi", "MissingPermission", "WrongConstant")
internal class ShellAudioCapturer(
    private val writer: ShellProtocol.FrameWriter,
    private val onError: (Int, String) -> Unit,
) {
    internal interface DirectAudioSink {
        fun sendAudio(
            pcmData: ByteArray,
            length: Int,
            seq: Int,
            ptsUs: Long,
            sampleRate: Int,
            channels: Int,
            format: Int,
            frameSamples: Int,
        )
    }

    private val running = AtomicBoolean(false)
    private val seqCounter = AtomicInteger(0)
    private val resourceLock = Any()

    @Volatile
    private var directAudioSink: DirectAudioSink? = null
    @Volatile
    private var workerThread: Thread? = null
    @Volatile
    private var activeRecorder: AudioRecord? = null
    @Volatile
    private var activeAudioPolicyClass: Class<*>? = null
    @Volatile
    private var activeAudioPolicy: Any? = null
    @Volatile
    private var lastPtsUs: Long = 0L

    fun setDirectAudioSink(sink: DirectAudioSink?) {
        directAudioSink = sink
    }

    fun isRunning(): Boolean = running.get()

    @Synchronized
    fun start(config: ShellProtocol.AudioStartMsg) {
        stop()
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.R) {
            onError(ShellProtocol.ERR_AUDIO_FAILED, "Internal audio capture requires Android 11+")
            return
        }
        val sampleRate = if (config.sampleRate in 8000..96000) config.sampleRate else DEFAULT_SAMPLE_RATE
        val channels = if (config.channels == 1) 1 else DEFAULT_CHANNELS
        val frameSamples = (if (config.frameSamples > 0) config.frameSamples else DEFAULT_FRAME_SAMPLES).coerceIn(120, 280)
        val mode = config.mode

        running.set(true)
        val t = Thread({ runCaptureLoop(sampleRate, channels, mode, frameSamples) }, "fc-shell-audio")
        t.priority = Thread.MAX_PRIORITY - 1
        workerThread = t
        t.start()
    }

    @Synchronized
    fun stop() {
        running.set(false)
        // Only stop() here to unblock READ_BLOCKING safely; never release() concurrently with read().
        synchronized(resourceLock) {
            runCatching { activeRecorder?.stop() }
        }
        val t = workerThread
        workerThread = null
        if (t != null && t !== Thread.currentThread()) {
            try {
                t.join(1500L)
            } catch (_: InterruptedException) {
                Thread.currentThread().interrupt()
            }
            // Only fall back to caller-thread release once the worker thread has fully exited.
            if (!t.isAlive) {
                releaseCaptureResources()
            }
        } else {
            releaseCaptureResources()
        }
    }

    private fun runCaptureLoop(sampleRate: Int, channels: Int, mode: Int, frameSamples: Int) {
        val channelConfig = if (channels == 1) AudioFormat.CHANNEL_IN_MONO else AudioFormat.CHANNEL_IN_STEREO
        val channelMask = if (channels == 1) AudioFormat.CHANNEL_IN_LEFT else (AudioFormat.CHANNEL_IN_LEFT or AudioFormat.CHANNEL_IN_RIGHT)
        val chunkBytes = frameSamples * channels * 2
        val pcmBuf = ByteArray(chunkBytes)

        try {
            val recorder = openRecorder(sampleRate, channels, channelConfig, channelMask, mode)
            synchronized(resourceLock) {
                activeRecorder = recorder
                if (!running.get()) {
                    return
                }
            }
            recorder.startRecording()
            ShellLog.i("Audio capture started: ${sampleRate}Hz ch=$channels frameSamples=$frameSamples mode=$mode")
            val silenceGate = SilenceGate()

            while (running.get()) {
                var offset = 0
                while (offset < chunkBytes && running.get()) {
                    val read = recorder.read(pcmBuf, offset, chunkBytes - offset, AudioRecord.READ_BLOCKING)
                    if (read < 0) {
                        throw IOException("AudioRecord.read returned $read")
                    }
                    if (read == 0) {
                        SystemClock.sleep(2L)
                    } else {
                        offset += read
                    }
                }
                if (!running.get() || offset < chunkBytes) break

                val nowMs = SystemClock.elapsedRealtime()
                if (!silenceGate.shouldTransmit(pcmBuf, chunkBytes, nowMs)) {
                    continue
                }

                val nowUs = SystemClock.elapsedRealtimeNanos() / 1000L
                val ptsUs = if (nowUs > lastPtsUs) nowUs else lastPtsUs + 1L
                lastPtsUs = ptsUs
                val seq = seqCounter.incrementAndGet()

                val directSink = directAudioSink
                if (directSink != null) {
                    directSink.sendAudio(
                        pcmData = pcmBuf,
                        length = chunkBytes,
                        seq = seq,
                        ptsUs = ptsUs,
                        sampleRate = sampleRate,
                        channels = channels,
                        format = ShellProtocol.AUDIO_FMT_PCM16,
                        frameSamples = frameSamples,
                    )
                } else {
                    writer.tryWriteAudioFrame(
                        seq = seq,
                        ptsUs = ptsUs,
                        sampleRate = sampleRate,
                        channels = channels,
                        format = ShellProtocol.AUDIO_FMT_PCM16,
                        frameSamples = frameSamples,
                        pcmData = pcmBuf,
                        offset = 0,
                        length = chunkBytes,
                    )
                }
            }
        } catch (ioe: IOException) {
            if (running.get()) {
                ShellLog.w("Audio capture ended: ${ioe.message}")
                onError(ShellProtocol.ERR_AUDIO_FAILED, "Audio capture stopped: ${ioe.message}")
            }
        } catch (t: Throwable) {
            if (running.get()) {
                ShellLog.e("Audio capture failed", t)
                onError(ShellProtocol.ERR_AUDIO_FAILED, "Audio capture failed: ${t.message}")
            }
        } finally {
            running.set(false)
            releaseCaptureResources()
        }
    }

    private fun openRecorder(
        sampleRate: Int,
        channels: Int,
        channelConfig: Int,
        channelMask: Int,
        mode: Int,
    ): AudioRecord {
        val wantPlaybackPolicy = Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU &&
            mode != ShellProtocol.AUDIO_MODE_REMOTE_SUBMIX
        if (wantPlaybackPolicy) {
            val keepPlayingOnDevice = mode != ShellProtocol.AUDIO_MODE_PLAYBACK_MUTE_PHONE
            try {
                return createAudioPolicyRecorder(sampleRate, channelConfig, keepPlayingOnDevice)
            } catch (t: Throwable) {
                if (mode != ShellProtocol.AUDIO_MODE_AUTO) {
                    throw t
                }
                ShellLog.w("AudioPolicy playback capture unavailable, falling back to REMOTE_SUBMIX: ${t.message}")
            }
        }
        return createRemoteSubmixRecorder(sampleRate, channels, channelConfig, channelMask)
    }

    private fun createAudioPolicyRecorder(
        sampleRate: Int,
        channelConfig: Int,
        keepPlayingOnDevice: Boolean,
    ): AudioRecord {
        val audioMixingRuleClass = Class.forName("android.media.audiopolicy.AudioMixingRule")
        val audioMixingRuleBuilderClass = Class.forName("android.media.audiopolicy.AudioMixingRule\$Builder")
        val ruleBuilder = audioMixingRuleBuilderClass.getConstructor().newInstance()

        val mixRolePlayers = audioMixingRuleClass.getField("MIX_ROLE_PLAYERS").getInt(null)
        audioMixingRuleBuilderClass.getMethod("setTargetMixRole", Int::class.javaPrimitiveType)
            .invoke(ruleBuilder, mixRolePlayers)

        val usages = mutableListOf(
            AudioAttributes.USAGE_ALARM,
            AudioAttributes.USAGE_ASSISTANCE_ACCESSIBILITY,
            AudioAttributes.USAGE_ASSISTANCE_NAVIGATION_GUIDANCE,
            AudioAttributes.USAGE_ASSISTANCE_SONIFICATION,
            AudioAttributes.USAGE_ASSISTANT,
            AudioAttributes.USAGE_GAME,
            AudioAttributes.USAGE_MEDIA,
            AudioAttributes.USAGE_NOTIFICATION,
            AudioAttributes.USAGE_NOTIFICATION_EVENT,
            AudioAttributes.USAGE_NOTIFICATION_RINGTONE,
            AudioAttributes.USAGE_UNKNOWN,
            AudioAttributes.USAGE_VOICE_COMMUNICATION_SIGNALLING,
        )
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.UPSIDE_DOWN_CAKE) {
            usages.add(AudioAttributes.USAGE_VOICE_COMMUNICATION)
            runCatching {
                audioMixingRuleBuilderClass.getMethod("voiceCommunicationCaptureAllowed", Boolean::class.javaPrimitiveType)
                    .invoke(ruleBuilder, true)
            }
        }

        val ruleMatchUsage = audioMixingRuleClass.getField("RULE_MATCH_ATTRIBUTE_USAGE").getInt(null)
        val addMixRule = audioMixingRuleBuilderClass.getMethod("addMixRule", Int::class.javaPrimitiveType, Any::class.java)
        for (usage in usages) {
            val attrs = AudioAttributes.Builder().setUsage(usage).build()
            addMixRule.invoke(ruleBuilder, ruleMatchUsage, attrs)
        }

        val mixingRule = audioMixingRuleBuilderClass.getMethod("build").invoke(ruleBuilder)
        val audioMixClass = Class.forName("android.media.audiopolicy.AudioMix")
        val audioMixBuilderClass = Class.forName("android.media.audiopolicy.AudioMix\$Builder")
        val mixBuilder = audioMixBuilderClass.getConstructor(audioMixingRuleClass).newInstance(mixingRule)

        val format = AudioFormat.Builder()
            .setEncoding(AudioFormat.ENCODING_PCM_16BIT)
            .setSampleRate(sampleRate)
            .setChannelMask(channelConfig)
            .build()
        audioMixBuilderClass.getMethod("setFormat", AudioFormat::class.java).invoke(mixBuilder, format)

        val routeFlagName = if (keepPlayingOnDevice) "ROUTE_FLAG_LOOP_BACK_RENDER" else "ROUTE_FLAG_LOOP_BACK"
        val routeFlags = audioMixClass.getField(routeFlagName).getInt(null)
        audioMixBuilderClass.getMethod("setRouteFlags", Int::class.javaPrimitiveType).invoke(mixBuilder, routeFlags)

        val mix = audioMixBuilderClass.getMethod("build").invoke(mixBuilder)

        val audioPolicyClass = Class.forName("android.media.audiopolicy.AudioPolicy")
        val audioPolicyBuilderClass = Class.forName("android.media.audiopolicy.AudioPolicy\$Builder")
        val policyBuilder = audioPolicyBuilderClass.getConstructor(Context::class.java).newInstance(ShellEnvironment.getFakeContext())
        audioPolicyBuilderClass.getMethod("addMix", audioMixClass).invoke(policyBuilder, mix)
        val policy = audioPolicyBuilderClass.getMethod("build").invoke(policyBuilder)
            ?: throw IllegalStateException("AudioPolicy.build() returned null")

        val registerMethod = AudioManager::class.java.getDeclaredMethod("registerAudioPolicyStatic", audioPolicyClass)
        registerMethod.isAccessible = true
        val res = registerMethod.invoke(null, policy) as Int
        if (res != 0) {
            throw IllegalStateException("registerAudioPolicyStatic returned $res")
        }

        synchronized(resourceLock) {
            activeAudioPolicyClass = audioPolicyClass
            activeAudioPolicy = policy
        }

        return try {
            audioPolicyClass.getMethod("createAudioRecordSink", audioMixClass).invoke(policy, mix) as AudioRecord
        } catch (t: Throwable) {
            synchronized(resourceLock) {
                if (activeAudioPolicy === policy) {
                    activeAudioPolicy = null
                    activeAudioPolicyClass = null
                }
            }
            unregisterAudioPolicy(audioPolicyClass, policy)
            throw t
        }
    }

    private fun createRemoteSubmixRecorder(
        sampleRate: Int,
        channels: Int,
        channelConfig: Int,
        channelMask: Int,
    ): AudioRecord {
        if (Build.VERSION.SDK_INT == Build.VERSION_CODES.R) {
            return createRemoteSubmixAndroid11(sampleRate, channels, channelConfig, channelMask)
        }
        return buildDirectAudioRecord(sampleRate, channels, channelConfig, channelMask)
    }

    private fun createRemoteSubmixAndroid11(
        sampleRate: Int,
        channels: Int,
        channelConfig: Int,
        channelMask: Int,
    ): AudioRecord {
        val intent = Intent(Intent.ACTION_MAIN).apply {
            addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
            addCategory(Intent.CATEGORY_LAUNCHER)
            component = ComponentName(ShellEnvironment.SHELL_PACKAGE, "com.android.shell.HeapDumpActivity")
        }
        ShellServices.startActivityAsShell(intent)
        try {
            var lastErr: Throwable? = null
            for (attempt in 0 until 5) {
                SystemClock.sleep(100L)
                try {
                    return buildDirectAudioRecord(sampleRate, channels, channelConfig, channelMask)
                } catch (t: Throwable) {
                    lastErr = t
                }
            }
            throw IllegalStateException("Android 11 REMOTE_SUBMIX failed", lastErr)
        } finally {
            ShellServices.forceStopPackage(ShellEnvironment.SHELL_PACKAGE)
        }
    }

    private fun buildDirectAudioRecord(
        sampleRate: Int,
        channels: Int,
        channelConfig: Int,
        channelMask: Int,
    ): AudioRecord {
        val format = AudioFormat.Builder()
            .setEncoding(AudioFormat.ENCODING_PCM_16BIT)
            .setSampleRate(sampleRate)
            .setChannelMask(channelConfig)
            .build()
        val minBuf = AudioRecord.getMinBufferSize(sampleRate, channelConfig, AudioFormat.ENCODING_PCM_16BIT)
        val bufBytes = if (minBuf > 0) minBuf * 8 else 16384

        return try {
            val builder = AudioRecord.Builder()
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
                builder.setContext(ShellEnvironment.getFakeContext())
            }
            builder
                .setAudioSource(MediaRecorder.AudioSource.REMOTE_SUBMIX)
                .setAudioFormat(format)
                .setBufferSizeInBytes(bufBytes)
                .build()
        } catch (_: NullPointerException) {
            createAudioRecordViaNativeSetup(
                MediaRecorder.AudioSource.REMOTE_SUBMIX,
                sampleRate,
                channelConfig,
                channels,
                channelMask,
                AudioFormat.ENCODING_PCM_16BIT,
            )
        }
    }

    private fun createAudioRecordViaNativeSetup(
        source: Int,
        sampleRate: Int,
        channelConfig: Int,
        channels: Int,
        channelMask: Int,
        encoding: Int,
    ): AudioRecord {
        val ctor = AudioRecord::class.java.getDeclaredConstructor(Long::class.javaPrimitiveType)
        ctor.isAccessible = true
        val record = ctor.newInstance(0L)

        AudioRecord::class.java.getDeclaredField("mRecordingState").apply {
            isAccessible = true
            set(record, AudioRecord.RECORDSTATE_STOPPED)
        }
        val looper = Looper.myLooper() ?: Looper.getMainLooper()
        AudioRecord::class.java.getDeclaredField("mInitializationLooper").apply {
            isAccessible = true
            set(record, looper)
        }

        val attrBuilder = AudioAttributes.Builder()
        AudioAttributes.Builder::class.java.getMethod("setInternalCapturePreset", Int::class.javaPrimitiveType)
            .invoke(attrBuilder, source)
        val attrs = attrBuilder.build()

        AudioRecord::class.java.getDeclaredField("mAudioAttributes").apply {
            isAccessible = true
            set(record, attrs)
        }
        AudioRecord::class.java.getDeclaredMethod(
            "audioParamCheck",
            Int::class.javaPrimitiveType,
            Int::class.javaPrimitiveType,
            Int::class.javaPrimitiveType,
        ).apply {
            isAccessible = true
            invoke(record, source, sampleRate, encoding)
        }
        AudioRecord::class.java.getDeclaredField("mChannelCount").apply {
            isAccessible = true
            set(record, channels)
        }
        AudioRecord::class.java.getDeclaredField("mChannelMask").apply {
            isAccessible = true
            set(record, channelMask)
        }

        val minBuf = AudioRecord.getMinBufferSize(sampleRate, channelConfig, encoding)
        val bufBytes = if (minBuf > 0) minBuf * 8 else 16384
        AudioRecord::class.java.getDeclaredMethod("audioBuffSizeCheck", Int::class.javaPrimitiveType).apply {
            isAccessible = true
            invoke(record, bufBytes)
        }

        val srArr = intArrayOf(sampleRate)
        val sessionArr = intArrayOf(AudioManager.AUDIO_SESSION_ID_GENERATE)
        val initResult: Int

        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.S) {
            val m = AudioRecord::class.java.getDeclaredMethod(
                "native_setup",
                Any::class.java,
                Any::class.java,
                IntArray::class.java,
                Int::class.javaPrimitiveType,
                Int::class.javaPrimitiveType,
                Int::class.javaPrimitiveType,
                Int::class.javaPrimitiveType,
                IntArray::class.java,
                String::class.java,
                Long::class.javaPrimitiveType,
            )
            m.isAccessible = true
            initResult = m.invoke(
                record,
                WeakReference(record),
                attrs,
                srArr,
                channelMask,
                0,
                record.audioFormat,
                bufBytes,
                sessionArr,
                ShellEnvironment.SHELL_PACKAGE,
                0L,
            ) as Int
        } else {
            val attribution = ShellEnvironment.getFakeContext().attributionSource
            val scopedMethod = attribution.javaClass.getDeclaredMethod("asScopedParcelState")
            scopedMethod.isAccessible = true
            (scopedMethod.invoke(attribution) as AutoCloseable).use { state ->
                val parcel = state.javaClass.getDeclaredMethod("getParcel").invoke(state) as Parcel
                if (Build.VERSION.SDK_INT < Build.VERSION_CODES.UPSIDE_DOWN_CAKE) {
                    val m = AudioRecord::class.java.getDeclaredMethod(
                        "native_setup",
                        Any::class.java,
                        Any::class.java,
                        IntArray::class.java,
                        Int::class.javaPrimitiveType,
                        Int::class.javaPrimitiveType,
                        Int::class.javaPrimitiveType,
                        Int::class.javaPrimitiveType,
                        IntArray::class.java,
                        Parcel::class.java,
                        Long::class.javaPrimitiveType,
                        Int::class.javaPrimitiveType,
                    )
                    m.isAccessible = true
                    initResult = m.invoke(
                        record,
                        WeakReference(record),
                        attrs,
                        srArr,
                        channelMask,
                        0,
                        record.audioFormat,
                        bufBytes,
                        sessionArr,
                        parcel,
                        0L,
                        0,
                    ) as Int
                } else {
                    val m = AudioRecord::class.java.getDeclaredMethod(
                        "native_setup",
                        Any::class.java,
                        Any::class.java,
                        IntArray::class.java,
                        Int::class.javaPrimitiveType,
                        Int::class.javaPrimitiveType,
                        Int::class.javaPrimitiveType,
                        Int::class.javaPrimitiveType,
                        IntArray::class.java,
                        Parcel::class.java,
                        Long::class.javaPrimitiveType,
                        Int::class.javaPrimitiveType,
                        Int::class.javaPrimitiveType,
                    )
                    m.isAccessible = true
                    initResult = m.invoke(
                        record,
                        WeakReference(record),
                        attrs,
                        srArr,
                        channelMask,
                        0,
                        record.audioFormat,
                        bufBytes,
                        sessionArr,
                        parcel,
                        0L,
                        0,
                        0,
                    ) as Int
                }
            }
        }

        if (initResult != AudioRecord.SUCCESS) {
            throw IllegalStateException("AudioRecord.native_setup returned $initResult")
        }
        AudioRecord::class.java.getDeclaredField("mSampleRate").apply {
            isAccessible = true
            set(record, srArr[0])
        }
        AudioRecord::class.java.getDeclaredField("mSessionId").apply {
            isAccessible = true
            set(record, sessionArr[0])
        }
        AudioRecord::class.java.getDeclaredField("mState").apply {
            isAccessible = true
            set(record, AudioRecord.STATE_INITIALIZED)
        }
        return record
    }

    private fun releaseCaptureResources() {
        val rec: AudioRecord?
        val policy: Any?
        val policyClass: Class<*>?
        synchronized(resourceLock) {
            rec = activeRecorder
            activeRecorder = null
            policy = activeAudioPolicy
            policyClass = activeAudioPolicyClass
            activeAudioPolicy = null
            activeAudioPolicyClass = null
        }
        if (rec != null) {
            runCatching { rec.stop() }
            runCatching { rec.release() }
        }
        if (policy != null && policyClass != null) {
            unregisterAudioPolicy(policyClass, policy)
        }
    }

    private fun unregisterAudioPolicy(policyClass: Class<*>, policy: Any) {
        runCatching {
            val m = AudioManager::class.java.getDeclaredMethod("unregisterAudioPolicyAsyncStatic", policyClass)
            m.isAccessible = true
            m.invoke(null, policy)
        }
    }

    internal class SilenceGate(
        private val hangoverMs: Long = SILENCE_HANGOVER_MS,
        private val threshold: Int = SILENCE_PCM16_THRESHOLD,
    ) {
        private var lastSoundMs: Long = Long.MIN_VALUE

        fun shouldTransmit(pcm: ByteArray, length: Int, nowMs: Long): Boolean {
            if (!isSilentPcm16(pcm, length, threshold)) {
                lastSoundMs = nowMs
                return true
            }
            if (lastSoundMs != Long.MIN_VALUE && (nowMs - lastSoundMs) in 0L until hangoverMs) {
                return true
            }
            return false
        }
    }

    companion object {
        const val DEFAULT_SAMPLE_RATE = 48_000
        const val DEFAULT_CHANNELS = 2
        const val DEFAULT_FRAME_SAMPLES = 240
        internal const val SILENCE_PCM16_THRESHOLD = 4
        internal const val SILENCE_HANGOVER_MS = 250L

        internal fun isSilentPcm16(
            pcm: ByteArray,
            length: Int,
            threshold: Int = SILENCE_PCM16_THRESHOLD,
        ): Boolean {
            val end = length.coerceAtMost(pcm.size) and 1.inv()
            var i = 0
            while (i < end) {
                val sample = (pcm[i].toInt() and 0xFF) or (pcm[i + 1].toInt() shl 8)
                if (abs(sample) > threshold) {
                    return false
                }
                i += 2
            }
            return true
        }

        fun supportsPlaybackPolicy(): Boolean {
            if (Build.VERSION.SDK_INT < Build.VERSION_CODES.TIRAMISU) return false
            return runCatching {
                Class.forName("android.media.audiopolicy.AudioPolicy")
                true
            }.getOrDefault(false)
        }

        fun supportsRemoteSubmix(): Boolean = Build.VERSION.SDK_INT >= Build.VERSION_CODES.R
    }
}
