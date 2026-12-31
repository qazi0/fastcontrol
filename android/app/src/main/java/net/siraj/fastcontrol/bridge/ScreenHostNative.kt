package net.siraj.fastcontrol.bridge

import android.os.Build
import java.io.File
import java.nio.ByteBuffer

interface NativeHostListener {
    fun onSessionState(state: Int, telemetry: NativeTelemetry)
    fun onStreamConfig(
        targetWidth: Int,
        targetHeight: Int,
        targetFps: Int,
        maxBitrateKbps: Int,
        codec: Int,
        preset: Int,
        flags: Int,
    )
    fun onIdrRequested()
    fun onBitrateTarget(targetKbps: Int, targetFps: Int)
    fun onMouseInput(action: Int, button: Int, clickCount: Int, modifiers: Int, x: Int, y: Int)
    fun onScrollInput(dxPx: Int, dyPx: Int, modifiers: Int, phase: Int)
    fun onKeyInput(macKeycode: Int, isDown: Boolean, modifiers: Int)
    fun onTextInput(utf8Bytes: ByteArray)
    fun onMacroInput(macroKind: Int)
    fun onClipboardText(utf8Bytes: ByteArray)
    fun onClipboardImage(imageBytes: ByteArray, paste: Boolean)
    fun onWakeDisplay()
    fun onAndroidAction(actionId: Int, arg: Int)
    fun onPeerDisconnect()
}

/**
 * JNI bindings for C17 screen_core host transport (md_transport_host_*), sharing the exact
 * Noise_IK_25519_ChaChaPoly_BLAKE2b, FEC, ABR, and reliable control channel already compiled
 * in libfastcontrol_screen.so.
 */
object ScreenHostNative {
    @Volatile
    private var shellLoaded: Boolean = false

    fun ensureLoaded() {
        if (shellLoaded) return
        ScreenNative.ensureLoaded()
        shellLoaded = true
    }

    /**
     * Loads `libfastcontrol_screen.so` safely inside UID-2000 `app_process` (`ShellHostMain`),
     * where `System.loadLibrary` alone cannot find the uncompressed `.so` inside `base.apk`.
     * Never throws; returns `true` when native JNI entry points are ready.
     */
    fun ensureLoadedForShell(explicitApkPath: String? = null): Boolean {
        if (shellLoaded) return true
        synchronized(this) {
            if (shellLoaded) return true
            // 1. Standard Android app path (or explicit -Djava.library.path)
            val stdLoaded = try {
                ScreenNative.ensureLoaded()
                true
            } catch (_: Throwable) {
                false
            }
            if (stdLoaded) {
                shellLoaded = true
                return true
            }

            // 2. Direct zip-path dlopen from base.apk!/lib/<abi>/libfastcontrol_screen.so
            val candidateApks = LinkedHashSet<String>()
            if (!explicitApkPath.isNullOrBlank()) {
                candidateApks.add(explicitApkPath.trim())
            }
            runCatching {
                ScreenHostNative::class.java.protectionDomain?.codeSource?.location?.path
            }.getOrNull()?.takeIf { it.isNotBlank() }?.let { candidateApks.add(it) }
            System.getProperty("java.class.path")
                ?.split(File.pathSeparatorChar)
                ?.map { it.trim() }
                ?.filter { it.endsWith(".apk", ignoreCase = true) }
                ?.forEach { candidateApks.add(it) }

            val abis = runCatching { Build.SUPPORTED_ABIS?.toList().orEmpty() }
                .getOrDefault(emptyList())
                .ifEmpty { listOf("arm64-v8a", "armeabi-v7a", "x86_64") }

            for (apk in candidateApks) {
                for (abi in abis) {
                    val zipLibPath = "$apk!/lib/$abi/libfastcontrol_screen.so"
                    val ok = try {
                        System.load(zipLibPath)
                        true
                    } catch (_: Throwable) {
                        false
                    }
                    if (ok) {
                        shellLoaded = true
                        return true
                    }
                }
            }
            return false
        }
    }

    @JvmStatic
    external fun nativeHostCreate(
        seed64: ByteArray,
        listenPort: Int,
        hostName: String,
        listener: NativeHostListener,
    ): Long

    @JvmStatic
    external fun nativeHostStart(handle: Long): Int

    @JvmStatic
    external fun nativeHostGetBoundPort(handle: Long): Int

    @JvmStatic
    external fun nativeHostRegisterDevice(
        handle: Long,
        x25519Pk: ByteArray,
        ed25519Pk: ByteArray,
        deviceName: String,
    ): Long

    @JvmStatic
    external fun nativeHostRevokeDevice(handle: Long, x25519Pk: ByteArray): Int

    @JvmStatic
    external fun nativeHostSendVideo(
        handle: Long,
        bitstream: ByteArray,
        length: Int,
        frameId: Int,
        ptsUs: Long,
        codec: Int,
        width: Int,
        height: Int,
        flags: Int,
    ): Int

    @JvmStatic
    external fun nativeHostSendVideoDirect(
        handle: Long,
        directBuf: ByteBuffer,
        offset: Int,
        length: Int,
        frameId: Int,
        ptsUs: Long,
        codec: Int,
        width: Int,
        height: Int,
        flags: Int,
    ): Int

    @JvmStatic
    external fun nativeHostSendAudio(
        handle: Long,
        pcmBytes: ByteArray,
        length: Int,
        seq: Int,
        ptsUs: Long,
        sampleRate: Int,
        channels: Int,
        format: Int,
        frameSamples: Int,
    ): Int

    @JvmStatic
    external fun nativeHostSendClipboardText(handle: Long, utf8Bytes: ByteArray): Int

    @JvmStatic
    external fun nativeHostSendAndroidState(
        handle: Long,
        screenOff: Boolean,
        captureMode: Int,
        locked: Boolean,
    ): Int

    @JvmStatic
    external fun nativeHostDisconnectPeer(handle: Long)

    @JvmStatic
    external fun nativeHostSetVideoActive(handle: Long, active: Boolean)

    @JvmStatic
    external fun nativeHostSetActiveCodec(handle: Long, codec: Int)

    @JvmStatic
    external fun nativeHostSetMaxBitrateKbps(handle: Long, maxBitrateKbps: Int)

    @JvmStatic
    external fun nativeHostUpdatePerf(
        handle: Long,
        captureEncodeUs: Int,
        fpsX10: Int,
        bitrateKbps: Int,
        width: Int,
        height: Int,
    )

    @JvmStatic
    external fun nativeHostGetTelemetry(handle: Long): NativeTelemetry?

    @JvmStatic
    external fun nativeHostStop(handle: Long)

    @JvmStatic
    external fun nativeHostDestroy(handle: Long)
}
