package net.siraj.fastcontrol.host.shell

import android.annotation.SuppressLint
import android.app.Application
import android.app.Instrumentation
import android.app.KeyguardManager
import android.content.AttributionSource
import android.content.ContentResolver
import android.content.Context
import android.content.ContextWrapper
import android.content.Intent
import android.content.pm.ApplicationInfo
import android.os.Binder
import android.os.Build
import android.os.Bundle
import android.os.IBinder
import android.os.IInterface
import android.os.Looper
import android.os.Process
import android.os.SystemClock
import android.system.Os
import android.util.Log
import java.lang.reflect.Method
import java.util.concurrent.atomic.AtomicBoolean

internal object ShellLog {
    private const val TAG = "FastControlShell"

    fun i(msg: String) {
        System.err.println("[fastcontrol-shell] I: $msg")
        runCatching { Log.i(TAG, msg) }
    }

    fun w(msg: String) {
        System.err.println("[fastcontrol-shell] W: $msg")
        runCatching { Log.w(TAG, msg) }
    }

    fun e(msg: String, t: Throwable? = null) {
        val full = msg + if (t != null) " (${t.javaClass.simpleName}: ${t.message})" else ""
        System.err.println("[fastcontrol-shell] E: $full")
        runCatching {
            if (t != null) Log.e(TAG, msg, t) else Log.e(TAG, msg)
        }
    }
}

/**
 * Bootstraps an `app_process` UID-2000 environment with `ActivityThread`,
 * `ConfigurationController` (Samsung Android 12+ / One UI 8.0), `FakeContext`
 * (`com.android.shell`), and reflection wrappers for core Android system services.
 */
@SuppressLint("PrivateApi", "BlockedPrivateApi", "SoonBlockedPrivateApi", "DiscouragedPrivateApi")
internal object ShellEnvironment {
    const val SHELL_PACKAGE = "com.android.shell"

    private val initialized = AtomicBoolean(false)
    @Volatile
    private var activityThreadClass: Class<*>? = null
    @Volatile
    private var activityThreadInstance: Any? = null
    @Volatile
    private var fakeContextInstance: FakeShellContext? = null

    private val getServiceMethod: Method by lazy {
        Class.forName("android.os.ServiceManager").getDeclaredMethod("getService", String::class.java)
    }

    fun initProcess() {
        if (!initialized.compareAndSet(false, true)) return
        dropRootIfNeeded()
        prepareMainLooper()
        bootstrapActivityThread()
    }

    @Suppress("DEPRECATION")
    private fun dropRootIfNeeded() {
        try {
            if (Os.getuid() == 0) {
                Os.setuid(Process.SHELL_UID)
            }
        } catch (t: Throwable) {
            ShellLog.w("Could not drop root UID: ${t.message}")
        }
    }

    private fun prepareMainLooper() {
        if (Looper.getMainLooper() != null) return
        try {
            @Suppress("DEPRECATION")
            Looper.prepareMainLooper()
        } catch (_: Throwable) {
            try {
                if (Looper.myLooper() == null) {
                    Looper.prepare()
                }
                val sMainLooper = Looper::class.java.getDeclaredField("sMainLooper")
                sMainLooper.isAccessible = true
                sMainLooper.set(null, Looper.myLooper())
            } catch (t: Throwable) {
                ShellLog.e("Could not initialize main Looper", t)
            }
        }
    }

    private fun bootstrapActivityThread() {
        try {
            val atClass = Class.forName("android.app.ActivityThread")
            val ctor = atClass.getDeclaredConstructor()
            ctor.isAccessible = true
            val at = ctor.newInstance()

            val currentField = atClass.getDeclaredField("sCurrentActivityThread")
            currentField.isAccessible = true
            currentField.set(null, at)

            val sysField = atClass.getDeclaredField("mSystemThread")
            sysField.isAccessible = true
            sysField.setBoolean(at, true)

            activityThreadClass = atClass
            activityThreadInstance = at

            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
                // Required on Samsung One UI (Android 12-16) where DisplayManagerGlobal calls getConfiguration().
                fillConfigurationController(atClass, at)
            }

            if (!Build.BRAND.equals("ONYX", ignoreCase = true)) {
                fillBoundApplication(atClass, at)
            }

            val sysCtx = getSystemContext(atClass, at)
            val fake = FakeShellContext(sysCtx)
            fakeContextInstance = fake

            fillInitialApplication(atClass, at, fake)
        } catch (t: Throwable) {
            ShellLog.e("ActivityThread bootstrap warning", t)
        }
    }

    private fun fillConfigurationController(atClass: Class<*>, at: Any) {
        try {
            val ccClass = Class.forName("android.app.ConfigurationController")
            val atInternalClass = Class.forName("android.app.ActivityThreadInternal")
            val ctor = ccClass.getDeclaredConstructor(atInternalClass)
            ctor.isAccessible = true
            val cc = ctor.newInstance(at)
            val field = atClass.getDeclaredField("mConfigurationController")
            field.isAccessible = true
            field.set(at, cc)
        } catch (t: Throwable) {
            ShellLog.w("ConfigurationController setup skipped: ${t.message}")
        }
    }

    private fun fillBoundApplication(atClass: Class<*>, at: Any) {
        try {
            val bindClass = Class.forName("android.app.ActivityThread\$AppBindData")
            val ctor = bindClass.getDeclaredConstructor()
            ctor.isAccessible = true
            val bindData = ctor.newInstance()
            val appInfo = ApplicationInfo().apply {
                packageName = SHELL_PACKAGE
            }
            val appInfoField = bindClass.getDeclaredField("appInfo")
            appInfoField.isAccessible = true
            appInfoField.set(bindData, appInfo)

            val mBoundField = atClass.getDeclaredField("mBoundApplication")
            mBoundField.isAccessible = true
            mBoundField.set(at, bindData)
        } catch (t: Throwable) {
            ShellLog.w("AppBindData setup skipped: ${t.message}")
        }
    }

    private fun fillInitialApplication(atClass: Class<*>, at: Any, ctx: Context) {
        try {
            val app = Instrumentation.newApplication(Application::class.java, ctx)
            val field = atClass.getDeclaredField("mInitialApplication")
            field.isAccessible = true
            field.set(at, app)
        } catch (t: Throwable) {
            ShellLog.w("InitialApplication setup skipped: ${t.message}")
        }
    }

    private fun getSystemContext(atClass: Class<*>, at: Any): Context? {
        return try {
            val m = atClass.getDeclaredMethod("getSystemContext")
            m.invoke(at) as? Context
        } catch (t: Throwable) {
            ShellLog.w("getSystemContext failed: ${t.message}")
            null
        }
    }

    fun getFakeContext(): Context {
        initProcess()
        return fakeContextInstance ?: throw IllegalStateException("FakeShellContext unavailable")
    }

    fun getBinderService(serviceName: String, interfaceType: String): IInterface? {
        return try {
            val binder = getServiceMethod.invoke(null, serviceName) as? IBinder ?: return null
            val stubClass = Class.forName("$interfaceType\$Stub")
            val asInterface = stubClass.getMethod("asInterface", IBinder::class.java)
            asInterface.invoke(null, binder) as? IInterface
        } catch (t: Throwable) {
            ShellLog.w("Service lookup failed for $serviceName: ${t.message}")
            null
        }
    }

    fun resolvePackageUid(packageName: String): Int {
        try {
            val pm = getFakeContext().packageManager
            val info = pm.getApplicationInfo(packageName, 0)
            if (info.uid > 0) return info.uid
        } catch (_: Throwable) {
            // Fall through to IPackageManager binder lookup.
        }
        try {
            val ipm = getBinderService("package", "android.content.pm.IPackageManager") ?: return -1
            val cls = ipm.javaClass
            return try {
                val m = cls.getMethod("getPackageUid", String::class.java, Long::class.javaPrimitiveType, Int::class.javaPrimitiveType)
                (m.invoke(ipm, packageName, 0L, 0) as? Int) ?: -1
            } catch (_: NoSuchMethodException) {
                val m = cls.getMethod("getPackageUid", String::class.java, Int::class.javaPrimitiveType, Int::class.javaPrimitiveType)
                (m.invoke(ipm, packageName, 0, 0) as? Int) ?: -1
            }
        } catch (t: Throwable) {
            ShellLog.w("resolvePackageUid failed for $packageName: ${t.message}")
            return -1
        }
    }

    private class FakeShellContext(base: Context?) : ContextWrapper(base) {
        private val fakeResolver: ContentResolver = object : ContentResolver(this) {}

        override fun getPackageName(): String = SHELL_PACKAGE

        override fun getOpPackageName(): String = SHELL_PACKAGE

        @android.annotation.TargetApi(Build.VERSION_CODES.S)
        override fun getAttributionSource(): AttributionSource {
            return AttributionSource.Builder(Process.SHELL_UID)
                .setPackageName(SHELL_PACKAGE)
                .build()
        }

        override fun getDeviceId(): Int = 0

        override fun getApplicationContext(): Context = this

        override fun createPackageContext(packageName: String?, flags: Int): Context = this

        override fun getContentResolver(): ContentResolver = fakeResolver

        override fun getSystemService(name: String): Any? {
            val service = super.getSystemService(name) ?: return null
            if (Context.CLIPBOARD_SERVICE == name || "semclipboard" == name || Context.ACTIVITY_SERVICE == name) {
                try {
                    val field = service.javaClass.getDeclaredField("mContext")
                    field.isAccessible = true
                    field.set(service, this)
                } catch (t: Throwable) {
                    ShellLog.w("Could not patch mContext on $name: ${t.message}")
                }
            }
            return service
        }
    }
}

/**
 * Lightweight reflection wrappers for PowerManager, WindowManager, StatusBarManager,
 * Keyguard locked state, and ActivityManager under UID 2000.
 */
@SuppressLint("PrivateApi", "BlockedPrivateApi", "SoonBlockedPrivateApi", "DiscouragedPrivateApi")
internal object ShellServices {
    private val powerManager: IInterface? by lazy {
        ShellEnvironment.getBinderService("power", "android.os.IPowerManager")
    }

    private val windowManager: IInterface? by lazy {
        ShellEnvironment.getBinderService("window", "android.view.IWindowManager")
    }

    private val statusBarManager: IInterface? by lazy {
        ShellEnvironment.getBinderService("statusbar", "com.android.internal.statusbar.IStatusBarService")
    }

    private val activityManager: IInterface? by lazy {
        try {
            val cls = Class.forName("android.app.ActivityManagerNative")
            cls.getDeclaredMethod("getDefault").invoke(null) as? IInterface
        } catch (_: Throwable) {
            ShellEnvironment.getBinderService("activity", "android.app.IActivityManager")
        }
    }

    private val isInteractiveMethod: Method? by lazy {
        val pm = powerManager ?: return@lazy null
        try {
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.UPSIDE_DOWN_CAKE) {
                pm.javaClass.getMethod("isDisplayInteractive", Int::class.javaPrimitiveType)
            } else {
                pm.javaClass.getMethod("isInteractive")
            }
        } catch (_: Throwable) {
            runCatching { pm.javaClass.getMethod("isInteractive") }.getOrNull()
        }
    }

    private val userActivityMethod: Method? by lazy {
        val pm = powerManager ?: return@lazy null
        try {
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
                pm.javaClass.getMethod(
                    "userActivity",
                    Int::class.javaPrimitiveType,
                    Long::class.javaPrimitiveType,
                    Int::class.javaPrimitiveType,
                    Int::class.javaPrimitiveType,
                )
            } else {
                pm.javaClass.getMethod(
                    "userActivity",
                    Long::class.javaPrimitiveType,
                    Int::class.javaPrimitiveType,
                    Int::class.javaPrimitiveType,
                )
            }
        } catch (_: Throwable) {
            null
        }
    }

    fun isScreenInteractive(displayId: Int = 0): Boolean {
        val pm = powerManager ?: return true
        val m = isInteractiveMethod ?: return true
        return try {
            if (m.parameterCount == 1) {
                (m.invoke(pm, displayId) as? Boolean) ?: true
            } else {
                (m.invoke(pm) as? Boolean) ?: true
            }
        } catch (_: Throwable) {
            true
        }
    }

    private const val USER_ACTIVITY_EVENT_OTHER = 0
    private const val USER_ACTIVITY_FLAG_NO_CHANGE_LIGHTS = 1

    fun userActivity(displayId: Int = 0, noChangeLights: Boolean = false) {
        val pm = powerManager ?: return
        val m = userActivityMethod ?: return
        try {
            val now = SystemClock.uptimeMillis()
            val flags = if (noChangeLights) USER_ACTIVITY_FLAG_NO_CHANGE_LIGHTS else 0
            if (m.parameterCount == 4) {
                m.invoke(pm, displayId, now, USER_ACTIVITY_EVENT_OTHER, flags)
            } else {
                m.invoke(pm, now, USER_ACTIVITY_EVENT_OTHER, flags)
            }
        } catch (_: Throwable) {
            // Best-effort keep-active pulse.
        }
    }

    fun isKeyguardLocked(): Boolean {
        try {
            val wm = windowManager
            if (wm != null) {
                val m = wm.javaClass.getMethod("isKeyguardLocked")
                val locked = m.invoke(wm) as? Boolean
                if (locked != null) return locked
            }
        } catch (_: Throwable) {
            // Fall back to KeyguardManager.
        }
        return try {
            val km = ShellEnvironment.getFakeContext().getSystemService(Context.KEYGUARD_SERVICE) as? KeyguardManager
            km?.isKeyguardLocked ?: false
        } catch (_: Throwable) {
            false
        }
    }

    fun expandNotificationsPanel() {
        val sb = statusBarManager ?: return
        try {
            sb.javaClass.getMethod("expandNotificationsPanel").invoke(sb)
        } catch (_: NoSuchMethodException) {
            runCatching {
                sb.javaClass.getMethod("expandNotificationsPanel", Int::class.javaPrimitiveType).invoke(sb, 0)
            }
        } catch (t: Throwable) {
            ShellLog.w("expandNotificationsPanel failed: ${t.message}")
        }
    }

    fun expandSettingsPanel() {
        val sb = statusBarManager ?: return
        try {
            sb.javaClass.getMethod("expandSettingsPanel", String::class.java).invoke(sb, null)
        } catch (_: NoSuchMethodException) {
            runCatching { sb.javaClass.getMethod("expandSettingsPanel").invoke(sb) }
        } catch (t: Throwable) {
            ShellLog.w("expandSettingsPanel failed: ${t.message}")
        }
    }

    fun collapsePanels() {
        val sb = statusBarManager ?: return
        runCatching { sb.javaClass.getMethod("collapsePanels").invoke(sb) }
    }

    fun toggleRotation(displayId: Int = 0) {
        val wm = windowManager ?: return
        try {
            val cls = wm.javaClass
            val frozen = runCatching {
                cls.getMethod("isDisplayRotationFrozen", Int::class.javaPrimitiveType).invoke(wm, displayId) as Boolean
            }.getOrElse {
                runCatching { cls.getMethod("isRotationFrozen").invoke(wm) as Boolean }.getOrDefault(false)
            }
            val currentRot = runCatching {
                cls.getMethod("getDefaultDisplayRotation").invoke(wm) as Int
            }.getOrElse {
                runCatching { cls.getMethod("getRotation").invoke(wm) as Int }.getOrDefault(0)
            }
            val nextRot = (currentRot and 1) xor 1

            try {
                cls.getMethod(
                    "freezeDisplayRotation",
                    Int::class.javaPrimitiveType,
                    Int::class.javaPrimitiveType,
                    String::class.java,
                ).invoke(wm, displayId, nextRot, "fastcontrol#rotate")
            } catch (_: NoSuchMethodException) {
                try {
                    cls.getMethod(
                        "freezeDisplayRotation",
                        Int::class.javaPrimitiveType,
                        Int::class.javaPrimitiveType,
                    ).invoke(wm, displayId, nextRot)
                } catch (_: NoSuchMethodException) {
                    cls.getMethod("freezeRotation", Int::class.javaPrimitiveType).invoke(wm, nextRot)
                }
            }

            if (!frozen) {
                if (displayId == 0) SystemClock.sleep(10)
                try {
                    cls.getMethod(
                        "thawDisplayRotation",
                        Int::class.javaPrimitiveType,
                        String::class.java,
                    ).invoke(wm, displayId, "fastcontrol#rotate")
                } catch (_: NoSuchMethodException) {
                    try {
                        cls.getMethod("thawDisplayRotation", Int::class.javaPrimitiveType).invoke(wm, displayId)
                    } catch (_: NoSuchMethodException) {
                        cls.getMethod("thawRotation").invoke(wm)
                    }
                }
            }
        } catch (t: Throwable) {
            ShellLog.w("toggleRotation failed: ${t.message}")
        }
    }

    fun startActivityAsShell(intent: Intent) {
        val am = activityManager ?: return
        try {
            val iAppThread = Class.forName("android.app.IApplicationThread")
            val profilerInfo = Class.forName("android.app.ProfilerInfo")
            val m = am.javaClass.getMethod(
                "startActivityAsUser",
                iAppThread,
                String::class.java,
                Intent::class.java,
                String::class.java,
                IBinder::class.java,
                String::class.java,
                Int::class.javaPrimitiveType,
                Int::class.javaPrimitiveType,
                profilerInfo,
                Bundle::class.java,
                Int::class.javaPrimitiveType,
            )
            m.invoke(am, null, ShellEnvironment.SHELL_PACKAGE, intent, null, null, null, 0, 0, null, null, -2)
        } catch (t: Throwable) {
            ShellLog.w("startActivityAsShell failed: ${t.message}")
        }
    }

    fun forceStopPackage(packageName: String) {
        val am = activityManager ?: return
        runCatching {
            am.javaClass.getMethod("forceStopPackage", String::class.java, Int::class.javaPrimitiveType)
                .invoke(am, packageName, -2)
        }
    }
}
