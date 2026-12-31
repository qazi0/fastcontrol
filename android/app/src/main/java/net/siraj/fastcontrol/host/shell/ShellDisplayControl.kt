package net.siraj.fastcontrol.host.shell

import android.annotation.SuppressLint
import android.content.Context
import android.graphics.Rect
import android.hardware.display.DisplayManager
import android.hardware.display.VirtualDisplay
import android.hardware.display.VirtualDisplayConfig
import android.media.projection.MediaProjection
import android.os.Build
import android.os.Handler
import android.os.IBinder
import android.system.Os
import android.view.Display
import android.view.Surface
import java.lang.reflect.InvocationTargetException
import java.lang.reflect.Method
import java.lang.reflect.Proxy
import java.util.concurrent.Executor
import java.util.concurrent.atomic.AtomicBoolean
import java.util.regex.Pattern
import kotlin.math.max
import kotlin.math.roundToInt

internal data class ShellDisplayInfo(
    val displayId: Int,
    val width: Int,
    val height: Int,
    val rotation: Int,
    val layerStack: Int,
    val flags: Int,
    val densityDpi: Int,
    val maxRefreshHz: Int,
)

internal class MirrorDisplayHandle(
    private val virtualDisplay: VirtualDisplay?,
    private val surfaceControlToken: IBinder?,
    val usedRefreshConfig: Boolean = false,
) {
    val usingDisplayManager: Boolean get() = virtualDisplay != null
    val refreshRateHz: Float
        get() = runCatching { virtualDisplay?.display?.refreshRate ?: 0f }.getOrDefault(0f)

    fun release() {
        try {
            virtualDisplay?.release()
        } catch (t: Throwable) {
            ShellLog.w("VirtualDisplay release failed: ${t.message}")
        }
        if (surfaceControlToken != null) {
            ShellDisplayControl.destroySurfaceControlDisplay(surfaceControlToken)
        }
    }
}

internal class DisplayListenerHandle(val proxy: Any)

/**
 * Android 11-16 hidden reflection controller for:
 * - Display info and max refresh rate lookup (`DisplayManagerGlobal`)
 * - Rotation/size change callbacks (`DisplayManagerGlobal.registerDisplayListener`)
 * - Zero-popup mirroring (`DisplayManager.createVirtualDisplay` primary, `SurfaceControl` fallback)
 * - Physical screen-off mode (`DisplayControl` + `SurfaceControl.setDisplayPowerMode`, with automatic restore)
 */
@SuppressLint("PrivateApi", "BlockedPrivateApi", "SoonBlockedPrivateApi", "DiscouragedPrivateApi")
internal object ShellDisplayControl {
    const val POWER_MODE_OFF = 0
    const val POWER_MODE_NORMAL = 2
    private const val EVENT_FLAG_DISPLAY_CHANGED = 1L shl 2

    private val physicalScreenOff = AtomicBoolean(false)

    private val displayManagerGlobal: Any? by lazy {
        try {
            val cls = Class.forName("android.hardware.display.DisplayManagerGlobal")
            cls.getDeclaredMethod("getInstance").invoke(null)
        } catch (t: Throwable) {
            ShellLog.e("Could not get DisplayManagerGlobal", t)
            null
        }
    }

    private val dmCreateVirtualDisplayMethod: Method? by lazy {
        runCatching {
            android.hardware.display.DisplayManager::class.java.getMethod(
                "createVirtualDisplay",
                String::class.java,
                Int::class.javaPrimitiveType,
                Int::class.javaPrimitiveType,
                Int::class.javaPrimitiveType,
                Surface::class.java,
            )
        }.getOrNull()
    }

    private val surfaceControlClass: Class<*>? by lazy {
        runCatching { Class.forName("android.view.SurfaceControl") }.getOrNull()
    }

    private val scCreateDisplayMethod: Method? by lazy {
        runCatching {
            surfaceControlClass?.getMethod("createDisplay", String::class.java, Boolean::class.javaPrimitiveType)
        }.getOrNull()
    }

    private val scSetDisplayPowerModeMethod: Method? by lazy {
        runCatching {
            surfaceControlClass?.getMethod("setDisplayPowerMode", IBinder::class.java, Int::class.javaPrimitiveType)
        }.getOrNull()
    }

    private val scGetPhysicalDisplayIdsMethod: Method? by lazy {
        runCatching { surfaceControlClass?.getMethod("getPhysicalDisplayIds") }.getOrNull()
    }

    private val scGetPhysicalDisplayTokenMethod: Method? by lazy {
        runCatching { surfaceControlClass?.getMethod("getPhysicalDisplayToken", Long::class.javaPrimitiveType) }.getOrNull()
    }

    private val scGetBuiltInDisplayMethod: Method? by lazy {
        runCatching {
            if (Build.VERSION.SDK_INT < Build.VERSION_CODES.Q) {
                surfaceControlClass?.getMethod("getBuiltInDisplay", Int::class.javaPrimitiveType)
            } else {
                surfaceControlClass?.getMethod("getInternalDisplayToken")
            }
        }.getOrNull()
    }

    private val displayControlClass: Class<*>? by lazy {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.UPSIDE_DOWN_CAKE) return@lazy null
        try {
            val clfClass = Class.forName("com.android.internal.os.ClassLoaderFactory")
            val createMethod = clfClass.getDeclaredMethod(
                "createClassLoader",
                String::class.java,
                String::class.java,
                String::class.java,
                ClassLoader::class.java,
                Int::class.javaPrimitiveType,
                Boolean::class.javaPrimitiveType,
                String::class.java,
            )
            val classpath = Os.getenv("SYSTEMSERVERCLASSPATH") ?: "/system/framework/services.jar"
            val loader = createMethod.invoke(
                null,
                classpath,
                null,
                null,
                ClassLoader.getSystemClassLoader(),
                0,
                true,
                null,
            ) as ClassLoader
            val dcClass = loader.loadClass("com.android.server.display.DisplayControl")
            val loadLib0 = Runtime::class.java.getDeclaredMethod("loadLibrary0", Class::class.java, String::class.java)
            loadLib0.isAccessible = true
            loadLib0.invoke(Runtime.getRuntime(), dcClass, "android_servers")
            dcClass
        } catch (t: Throwable) {
            ShellLog.w("DisplayControl classloader init skipped: ${t.message}")
            null
        }
    }

    private val dcGetPhysicalDisplayIdsMethod: Method? by lazy {
        runCatching { displayControlClass?.getMethod("getPhysicalDisplayIds") }.getOrNull()
    }

    private val dcGetPhysicalDisplayTokenMethod: Method? by lazy {
        runCatching { displayControlClass?.getMethod("getPhysicalDisplayToken", Long::class.javaPrimitiveType) }.getOrNull()
    }

    private val dmgRequestDisplayPowerMethod: Method? by lazy {
        val dmg = displayManagerGlobal ?: return@lazy null
        runCatching {
            dmg.javaClass.getMethod("requestDisplayPower", Int::class.javaPrimitiveType, Boolean::class.javaPrimitiveType)
        }.getOrNull()
    }

    fun isPhysicalScreenOff(): Boolean = physicalScreenOff.get()

    fun hasDisplayManagerVirtualDisplay(): Boolean = dmCreateVirtualDisplayMethod != null

    fun hasSurfaceControlDisplay(): Boolean = scCreateDisplayMethod != null

    fun hasScreenPowerOffCapability(): Boolean {
        if (scSetDisplayPowerModeMethod == null) {
            return dmgRequestDisplayPowerMethod != null
        }
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.UPSIDE_DOWN_CAKE) {
            if (dcGetPhysicalDisplayIdsMethod != null && dcGetPhysicalDisplayTokenMethod != null) return true
        }
        return (scGetPhysicalDisplayIdsMethod != null && scGetPhysicalDisplayTokenMethod != null) ||
            scGetBuiltInDisplayMethod != null ||
            dmgRequestDisplayPowerMethod != null
    }

    fun getDisplayInfo(displayId: Int = 0): ShellDisplayInfo {
        val dmg = displayManagerGlobal
        if (dmg != null) {
            try {
                val info = dmg.javaClass.getMethod("getDisplayInfo", Int::class.javaPrimitiveType).invoke(dmg, displayId)
                if (info != null) {
                    val cls = info.javaClass
                    val w = cls.getDeclaredField("logicalWidth").getInt(info)
                    val h = cls.getDeclaredField("logicalHeight").getInt(info)
                    val rot = cls.getDeclaredField("rotation").getInt(info)
                    val layerStack = cls.getDeclaredField("layerStack").getInt(info)
                    val flags = cls.getDeclaredField("flags").getInt(info)
                    val dpi = cls.getDeclaredField("logicalDensityDpi").getInt(info)
                    val maxHz = extractMaxRefreshHz(cls, info)
                    if (w > 0 && h > 0) {
                        return ShellDisplayInfo(displayId, w, h, rot, layerStack, flags, dpi, maxHz)
                    }
                }
            } catch (t: Throwable) {
                ShellLog.w("DisplayManagerGlobal.getDisplayInfo failed, trying dumpsys: ${t.message}")
            }
        }
        return parseDumpsysDisplay(displayId)
            ?: ShellDisplayInfo(displayId, 1080, 1920, 0, 0, 0, 420, 60)
    }

    private fun extractMaxRefreshHz(cls: Class<*>, info: Any): Int {
        var maxHz = 60
        try {
            val modesField = cls.getDeclaredField("supportedModes")
            val modes = modesField.get(info) as? Array<*>
            if (modes != null) {
                for (m in modes) {
                    if (m is Display.Mode) {
                        val hz = m.refreshRate.roundToInt()
                        if (hz > maxHz) maxHz = hz
                    }
                }
            }
        } catch (_: Throwable) {
            // Fall through to getRefreshRate().
        }
        if (maxHz <= 60) {
            runCatching {
                val hz = (cls.getMethod("getRefreshRate").invoke(info) as? Float)?.roundToInt() ?: 60
                if (hz > maxHz) maxHz = hz
            }
        }
        return maxHz.coerceIn(30, 240)
    }

    private fun parseDumpsysDisplay(displayId: Int): ShellDisplayInfo? {
        return try {
            val proc = ProcessBuilder("dumpsys", "display").redirectErrorStream(true).start()
            val text = proc.inputStream.bufferedReader().use { it.readText() }
            proc.waitFor()
            val regex = Pattern.compile(
                "^    mOverrideDisplayInfo=DisplayInfo\\{\".*?, displayId $displayId\\b.*?, real ([0-9]+) x ([0-9]+).*?, " +
                    "rotation ([0-9]+).*?, density ([0-9]+).*?, layerStack ([0-9]+)",
                Pattern.MULTILINE,
            )
            val m = regex.matcher(text)
            if (!m.find()) return null
            ShellDisplayInfo(
                displayId = displayId,
                width = m.group(1)!!.toInt(),
                height = m.group(2)!!.toInt(),
                rotation = m.group(3)!!.toInt(),
                layerStack = m.group(5)!!.toInt(),
                flags = 0,
                densityDpi = m.group(4)!!.toInt(),
                maxRefreshHz = 60,
            )
        } catch (_: Throwable) {
            null
        }
    }

    fun snapshotDisplayMsg(displayId: Int = 0): ShellProtocol.DisplayInfoMsg {
        val info = getDisplayInfo(displayId)
        return ShellProtocol.DisplayInfoMsg(
            displayWidth = info.width,
            displayHeight = info.height,
            rotation = info.rotation,
            screenIsOn = ShellServices.isScreenInteractive(displayId),
            physicalScreenOff = physicalScreenOff.get(),
            locked = ShellServices.isKeyguardLocked(),
            maxRefreshHz = info.maxRefreshHz,
            densityDpi = info.densityDpi,
        )
    }

    @Throws(Exception::class)
    fun createMirrorDisplay(
        name: String,
        targetWidth: Int,
        targetHeight: Int,
        displayInfo: ShellDisplayInfo,
        surface: Surface,
        requestedRefreshHz: Float = 0f,
    ): MirrorDisplayHandle {
        var dmError: Throwable? = null
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.UPSIDE_DOWN_CAKE && requestedRefreshHz > 0f) {
            val vdWithRefresh = createVirtualDisplayWithRefreshConfig(
                name = name,
                targetWidth = targetWidth,
                targetHeight = targetHeight,
                displayInfo = displayInfo,
                surface = surface,
                requestedRefreshHz = requestedRefreshHz,
            )
            if (vdWithRefresh != null) {
                return MirrorDisplayHandle(vdWithRefresh, null, usedRefreshConfig = true)
            }
        }

        val dmMethod = dmCreateVirtualDisplayMethod
        if (dmMethod != null) {
            try {
                val vd = dmMethod.invoke(null, name, targetWidth, targetHeight, displayInfo.displayId, surface) as? VirtualDisplay
                if (vd != null) {
                    return MirrorDisplayHandle(vd, null, usedRefreshConfig = false)
                }
            } catch (t: Throwable) {
                dmError = t
                ShellLog.w("DisplayManager.createVirtualDisplay failed, falling back to SurfaceControl: ${t.message}")
            }
        }

        val scMethod = scCreateDisplayMethod
            ?: throw IllegalStateException("Neither DisplayManager nor SurfaceControl capture is available", dmError)
        val scClass = surfaceControlClass
            ?: throw IllegalStateException("SurfaceControl unavailable", dmError)
        val secure = Build.VERSION.SDK_INT < Build.VERSION_CODES.R ||
            (Build.VERSION.SDK_INT == Build.VERSION_CODES.R && !"S".equals(Build.VERSION.CODENAME))
        val token = scMethod.invoke(null, name, secure) as IBinder
        try {
            scClass.getMethod("openTransaction").invoke(null)
            try {
                scClass.getMethod("setDisplaySurface", IBinder::class.java, Surface::class.java)
                    .invoke(null, token, surface)
                scClass.getMethod("setDisplayProjection", IBinder::class.java, Int::class.javaPrimitiveType, Rect::class.java, Rect::class.java)
                    .invoke(null, token, 0, Rect(0, 0, displayInfo.width, displayInfo.height), Rect(0, 0, targetWidth, targetHeight))
                scClass.getMethod("setDisplayLayerStack", IBinder::class.java, Int::class.javaPrimitiveType)
                    .invoke(null, token, displayInfo.layerStack)
            } finally {
                scClass.getMethod("closeTransaction").invoke(null)
            }
            return MirrorDisplayHandle(null, token)
        } catch (t: Throwable) {
            destroySurfaceControlDisplay(token)
            throw t
        }
    }

    fun destroySurfaceControlDisplay(token: IBinder) {
        try {
            surfaceControlClass?.getMethod("destroyDisplay", IBinder::class.java)?.invoke(null, token)
        } catch (t: Throwable) {
            ShellLog.w("destroyDisplay failed: ${t.message}")
        }
    }

    @android.annotation.TargetApi(Build.VERSION_CODES.UPSIDE_DOWN_CAKE)
    private fun createVirtualDisplayWithRefreshConfig(
        name: String,
        targetWidth: Int,
        targetHeight: Int,
        displayInfo: ShellDisplayInfo,
        surface: Surface,
        requestedRefreshHz: Float,
    ): VirtualDisplay? {
        val dmg = displayManagerGlobal ?: return null
        val setDisplayIdToMirror = runCatching {
            VirtualDisplayConfig.Builder::class.java.getMethod(
                "setDisplayIdToMirror",
                Int::class.javaPrimitiveType,
            )
        }.getOrNull() ?: return null

        val dmgCreate5 = runCatching {
            dmg.javaClass.getMethod(
                "createVirtualDisplay",
                Context::class.java,
                MediaProjection::class.java,
                VirtualDisplayConfig::class.java,
                VirtualDisplay.Callback::class.java,
                Executor::class.java,
            )
        }.getOrNull()
        val dmgCreate6 = if (dmgCreate5 == null) {
            runCatching {
                dmg.javaClass.getMethod(
                    "createVirtualDisplay",
                    Context::class.java,
                    MediaProjection::class.java,
                    VirtualDisplayConfig::class.java,
                    VirtualDisplay.Callback::class.java,
                    Executor::class.java,
                    Context::class.java,
                )
            }.getOrNull()
        } else {
            null
        }
        if (dmgCreate5 == null && dmgCreate6 == null) return null

        val ctx = runCatching { ShellEnvironment.getFakeContext() }.getOrNull() ?: return null
        val density = max(1, displayInfo.densityDpi)
        val flagAttempts = intArrayOf(
            DisplayManager.VIRTUAL_DISPLAY_FLAG_PUBLIC or DisplayManager.VIRTUAL_DISPLAY_FLAG_AUTO_MIRROR,
            DisplayManager.VIRTUAL_DISPLAY_FLAG_AUTO_MIRROR,
        )
        for (flags in flagAttempts) {
            try {
                val builder = VirtualDisplayConfig.Builder(name, targetWidth, targetHeight, density)
                    .setFlags(flags)
                    .setSurface(surface)
                    .setRequestedRefreshRate(requestedRefreshHz)
                setDisplayIdToMirror.invoke(builder, displayInfo.displayId)
                val config = builder.build()
                val vd = if (dmgCreate5 != null) {
                    dmgCreate5.invoke(dmg, ctx, null, config, null, null) as? VirtualDisplay
                } else {
                    dmgCreate6!!.invoke(dmg, ctx, null, config, null, null, null) as? VirtualDisplay
                }
                if (vd != null) {
                    val actualHz = runCatching { vd.display?.refreshRate ?: 0f }.getOrDefault(0f)
                    ShellLog.i(
                        "VirtualDisplayConfig mirror created: reqHz=$requestedRefreshHz " +
                            "actualHz=$actualHz flags=0x${flags.toString(16)}",
                    )
                    return vd
                }
            } catch (t: Throwable) {
                val cause = (t as? InvocationTargetException)?.cause ?: t
                ShellLog.w(
                    "VirtualDisplayConfig refresh attempt failed (flags=0x${flags.toString(16)}): " +
                        "${cause.javaClass.simpleName}: ${cause.message}",
                )
            }
        }
        return null
    }

    fun registerDisplayListener(handler: Handler, onDisplayChanged: (Int) -> Unit): DisplayListenerHandle? {
        val dmg = displayManagerGlobal ?: return null
        return try {
            val listenerClass = Class.forName("android.hardware.display.DisplayManager\$DisplayListener")
            val proxy = Proxy.newProxyInstance(
                ClassLoader.getSystemClassLoader(),
                arrayOf(listenerClass),
            ) { _, method, args ->
                when (method.name) {
                    "onDisplayChanged" -> {
                        val id = (args?.getOrNull(0) as? Int) ?: 0
                        onDisplayChanged(id)
                        null
                    }
                    "toString" -> "FastControlDisplayListener"
                    else -> null
                }
            }
            try {
                dmg.javaClass.getMethod(
                    "registerDisplayListener",
                    listenerClass,
                    Handler::class.java,
                    Long::class.javaPrimitiveType,
                    String::class.java,
                ).invoke(dmg, proxy, handler, EVENT_FLAG_DISPLAY_CHANGED, ShellEnvironment.SHELL_PACKAGE)
            } catch (_: NoSuchMethodException) {
                try {
                    dmg.javaClass.getMethod(
                        "registerDisplayListener",
                        listenerClass,
                        Handler::class.java,
                        Long::class.javaPrimitiveType,
                    ).invoke(dmg, proxy, handler, EVENT_FLAG_DISPLAY_CHANGED)
                } catch (_: NoSuchMethodException) {
                    dmg.javaClass.getMethod("registerDisplayListener", listenerClass, Handler::class.java)
                        .invoke(dmg, proxy, handler)
                }
            }
            DisplayListenerHandle(proxy)
        } catch (t: Throwable) {
            ShellLog.w("registerDisplayListener failed: ${t.message}")
            null
        }
    }

    fun unregisterDisplayListener(handle: DisplayListenerHandle?) {
        val h = handle ?: return
        val dmg = displayManagerGlobal ?: return
        runCatching {
            val listenerClass = Class.forName("android.hardware.display.DisplayManager\$DisplayListener")
            dmg.javaClass.getMethod("unregisterDisplayListener", listenerClass).invoke(dmg, h.proxy)
        }
    }

    /**
     * Turns the physical display panel off (`on = false`, `POWER_MODE_OFF`) or back on
     * (`on = true`, `POWER_MODE_NORMAL`) while keeping logical rendering and input active.
     */
    fun setPhysicalDisplayPower(displayId: Int = 0, on: Boolean): Boolean {
        val mode = if (on) POWER_MODE_NORMAL else POWER_MODE_OFF
        val ok = applyPowerModeViaSurfaceControl(mode) || applyPowerModeViaRequestDisplayPower(displayId, on)
        if (ok) {
            physicalScreenOff.set(!on)
        }
        return ok
    }

    fun restorePhysicalDisplayPowerIfNeeded() {
        if (physicalScreenOff.get()) {
            val restored = setPhysicalDisplayPower(0, true)
            if (!restored) {
                physicalScreenOff.set(false)
            }
        }
    }

    private fun applyPowerModeViaSurfaceControl(mode: Int): Boolean {
        val setMode = scSetDisplayPowerModeMethod ?: return false

        val useHonorSingle = Build.VERSION.SDK_INT >= Build.VERSION_CODES.UPSIDE_DOWN_CAKE &&
            Build.BRAND.equals("honor", ignoreCase = true) &&
            scGetBuiltInDisplayMethod != null

        if (!useHonorSingle && Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
            val attempts = ArrayList<Pair<Method?, Method?>>(2)
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.UPSIDE_DOWN_CAKE) {
                attempts.add(dcGetPhysicalDisplayIdsMethod to dcGetPhysicalDisplayTokenMethod)
                attempts.add(scGetPhysicalDisplayIdsMethod to scGetPhysicalDisplayTokenMethod)
            } else {
                attempts.add(scGetPhysicalDisplayIdsMethod to scGetPhysicalDisplayTokenMethod)
            }

            for ((idsMethod, tokenMethod) in attempts) {
                if (idsMethod == null || tokenMethod == null) continue
                try {
                    val ids = idsMethod.invoke(null) as? LongArray
                    if (ids != null && ids.isNotEmpty()) {
                        var allOk = true
                        for (physId in ids) {
                            val token = tokenMethod.invoke(null, physId) as? IBinder
                            if (token != null) {
                                setMode.invoke(null, token, mode)
                            } else {
                                allOk = false
                            }
                        }
                        if (allOk) return true
                    }
                } catch (t: Throwable) {
                    ShellLog.w("Physical display power mode attempt failed: ${t.message}")
                }
            }
        }

        val builtInMethod = scGetBuiltInDisplayMethod ?: return false
        return try {
            val token = if (builtInMethod.parameterCount == 1) {
                builtInMethod.invoke(null, 0) as? IBinder
            } else {
                builtInMethod.invoke(null) as? IBinder
            }
            if (token != null) {
                setMode.invoke(null, token, mode)
                true
            } else {
                false
            }
        } catch (t: Throwable) {
            ShellLog.w("Built-in display power mode failed: ${t.message}")
            false
        }
    }

    private fun applyPowerModeViaRequestDisplayPower(displayId: Int, on: Boolean): Boolean {
        val dmg = displayManagerGlobal ?: return false
        val m = dmgRequestDisplayPowerMethod ?: return false
        return try {
            (m.invoke(dmg, displayId, on) as? Boolean) ?: false
        } catch (t: Throwable) {
            ShellLog.w("requestDisplayPower fallback failed: ${t.message}")
            false
        }
    }
}
