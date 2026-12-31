package net.siraj.fastcontrol.host.shell

import android.annotation.SuppressLint
import android.content.ClipData
import android.content.ClipboardManager
import android.content.Context
import android.os.Build
import android.os.SystemClock
import android.view.InputDevice
import android.view.InputEvent
import android.view.KeyCharacterMap
import android.view.KeyEvent
import android.view.MotionEvent
import java.lang.reflect.InvocationTargetException
import java.lang.reflect.Method
import java.util.concurrent.ConcurrentHashMap
import java.util.concurrent.atomic.AtomicLong

/**
 * UID-2000 input injection (`InputManager.injectInputEvent`) and background
 * clipboard controller (`ClipboardManager` via `FakeContext`), supporting
 * multi-touch, scroll, raw keys, lockscreen wake/PIN unlock, and clipboard sync.
 */
@SuppressLint("PrivateApi", "BlockedPrivateApi", "SoonBlockedPrivateApi", "DiscouragedPrivateApi")
internal class ShellInputController(
    private val onClipboardChanged: (String) -> Unit,
    private val onDisplayStateChanged: (ShellProtocol.DisplayInfoMsg) -> Unit,
    private val onError: (Int, String) -> Unit,
) {
    private val inputManagerObj: Any? by lazy { resolveInputManager() }
    private val injectMethod: Method? by lazy {
        val mgr = inputManagerObj ?: return@lazy null
        runCatching {
            mgr.javaClass.getMethod("injectInputEvent", InputEvent::class.java, Int::class.javaPrimitiveType)
        }.getOrNull()
    }
    private val setDisplayIdMethod: Method? by lazy {
        runCatching { InputEvent::class.java.getMethod("setDisplayId", Int::class.javaPrimitiveType) }.getOrNull()
    }

    private val clipboardManager: ClipboardManager? by lazy {
        runCatching {
            ShellEnvironment.getFakeContext().getSystemService(Context.CLIPBOARD_SERVICE) as? ClipboardManager
        }.getOrNull()
    }

    private val keyCharMap: KeyCharacterMap by lazy {
        KeyCharacterMap.load(KeyCharacterMap.VIRTUAL_KEYBOARD)
    }

    private val pointerLock = Any()
    private val activePointers = LinkedHashMap<Int, PointerState>()
    private var touchDownTimeMs: Long = 0L
    private val keyDownTimes = ConcurrentHashMap<Int, Long>()
    private val lastPermErrorLogMs = AtomicLong(0L)

    @Volatile
    private var lastSetClipboardText: String? = null
    @Volatile
    private var clipListenerRegistered = false

    private val clipListener = ClipboardManager.OnPrimaryClipChangedListener {
        val text = getClipboardText() ?: return@OnPrimaryClipChangedListener
        if (text == lastSetClipboardText) {
            return@OnPrimaryClipChangedListener
        }
        lastSetClipboardText = text
        onClipboardChanged(text)
    }

    private data class PointerState(
        val pointerId: Int,
        var x: Float,
        var y: Float,
        var pressure: Float,
    )

    fun hasInputCapability(): Boolean = inputManagerObj != null && injectMethod != null

    fun hasClipboardCapability(): Boolean = clipboardManager != null

    fun startClipboardWatch() {
        val cm = clipboardManager ?: return
        if (clipListenerRegistered) return
        try {
            cm.addPrimaryClipChangedListener(clipListener)
            clipListenerRegistered = true
        } catch (t: Throwable) {
            ShellLog.w("Could not register clipboard listener: ${t.message}")
        }
    }

    fun stopClipboardWatch() {
        val cm = clipboardManager ?: return
        if (!clipListenerRegistered) return
        clipListenerRegistered = false
        runCatching { cm.removePrimaryClipChangedListener(clipListener) }
    }

    internal data class DisplaySize(val width: Int, val height: Int)

    @Volatile
    private var cachedDisplaySize: DisplaySize? = null

    fun updateCachedDisplaySize(width: Int, height: Int) {
        if (width > 0 && height > 0) {
            cachedDisplaySize = DisplaySize(width, height)
        }
    }

    fun invalidateCachedDisplaySize() {
        cachedDisplaySize = null
    }

    internal fun getCachedDisplaySize(): DisplaySize? = cachedDisplaySize

    private fun resolveDisplaySize(displayId: Int): DisplaySize {
        if (displayId == 0) {
            val cached = cachedDisplaySize
            if (cached != null) return cached
        }
        val info = ShellDisplayControl.getDisplayInfo(displayId)
        val size = DisplaySize(info.width, info.height)
        if (displayId == 0 && info.width > 0 && info.height > 0) {
            cachedDisplaySize = size
        }
        return size
    }

    fun injectTouch(msg: ShellProtocol.TouchMsg, displayId: Int = 0) {
        val size = resolveDisplaySize(displayId)
        val px = normToPixel(msg.normX, size.width)
        val py = normToPixel(msg.normY, size.height)
        val pressure = (msg.pressure.coerceIn(0, 65535) / 65535.0f)
        val now = SystemClock.uptimeMillis()

        synchronized(pointerLock) {
            val pointerId = msg.pointerId.coerceIn(0, MAX_POINTERS - 1)
            when (msg.action) {
                ShellProtocol.TOUCH_DOWN -> {
                    val wasEmpty = activePointers.isEmpty()
                    if (wasEmpty) {
                        touchDownTimeMs = now
                    }
                    activePointers[pointerId] = PointerState(pointerId, px, py, if (pressure > 0f) pressure else 1.0f)
                    val idx = indexOfPointer(pointerId)
                    val action = if (activePointers.size == 1) {
                        MotionEvent.ACTION_DOWN
                    } else {
                        MotionEvent.ACTION_POINTER_DOWN or (idx shl MotionEvent.ACTION_POINTER_INDEX_SHIFT)
                    }
                    dispatchTouchEvent(action, now, displayId)
                }

                ShellProtocol.TOUCH_MOVE -> {
                    val state = activePointers[pointerId]
                    if (state == null) {
                        if (activePointers.isEmpty()) touchDownTimeMs = now
                        activePointers[pointerId] = PointerState(pointerId, px, py, if (pressure > 0f) pressure else 1.0f)
                        dispatchTouchEvent(MotionEvent.ACTION_DOWN, now, displayId)
                    } else {
                        state.x = px
                        state.y = py
                        state.pressure = if (pressure > 0f) pressure else 1.0f
                        dispatchTouchEvent(MotionEvent.ACTION_MOVE, now, displayId)
                    }
                }

                ShellProtocol.TOUCH_UP, ShellProtocol.TOUCH_CANCEL -> {
                    val state = activePointers[pointerId] ?: return
                    state.x = px
                    state.y = py
                    state.pressure = 0f
                    val idx = indexOfPointer(pointerId)
                    val action = when {
                        msg.action == ShellProtocol.TOUCH_CANCEL -> MotionEvent.ACTION_CANCEL
                        activePointers.size == 1 -> MotionEvent.ACTION_UP
                        else -> MotionEvent.ACTION_POINTER_UP or (idx shl MotionEvent.ACTION_POINTER_INDEX_SHIFT)
                    }
                    dispatchTouchEvent(action, now, displayId)
                    if (msg.action == ShellProtocol.TOUCH_CANCEL) {
                        activePointers.clear()
                    } else {
                        activePointers.remove(pointerId)
                    }
                }
            }
        }
    }

    fun releaseAllTouches(displayId: Int = 0) {
        synchronized(pointerLock) {
            if (activePointers.isEmpty()) return
            val now = SystemClock.uptimeMillis()
            dispatchTouchEvent(MotionEvent.ACTION_CANCEL, now, displayId)
            activePointers.clear()
        }
    }

    private fun indexOfPointer(pointerId: Int): Int {
        var idx = 0
        for (k in activePointers.keys) {
            if (k == pointerId) return idx
            idx++
        }
        return 0
    }

    private fun dispatchTouchEvent(action: Int, eventTime: Long, displayId: Int) {
        val count = activePointers.size
        if (count == 0) return
        val props = Array(count) { MotionEvent.PointerProperties() }
        val coords = Array(count) { MotionEvent.PointerCoords() }
        var i = 0
        for (p in activePointers.values) {
            props[i].id = p.pointerId
            props[i].toolType = MotionEvent.TOOL_TYPE_FINGER
            coords[i].x = p.x
            coords[i].y = p.y
            coords[i].pressure = p.pressure
            coords[i].size = 1.0f
            i++
        }
        val ev = MotionEvent.obtain(
            touchDownTimeMs,
            eventTime,
            action,
            count,
            props,
            coords,
            0,
            0,
            1.0f,
            1.0f,
            0,
            0,
            InputDevice.SOURCE_TOUCHSCREEN,
            0,
        )
        try {
            injectInputEvent(ev, displayId)
        } finally {
            ev.recycle()
        }
    }

    fun injectScroll(msg: ShellProtocol.ScrollMsg, displayId: Int = 0) {
        if (msg.dxPx == 0 && msg.dyPx == 0) return
        val size = resolveDisplaySize(displayId)
        val px = normToPixel(msg.normX, size.width)
        val py = normToPixel(msg.normY, size.height)
        val now = SystemClock.uptimeMillis()

        val hScroll = scaleScrollDelta(-msg.dxPx)
        val vScroll = scaleScrollDelta(msg.dyPx)

        val props = arrayOf(
            MotionEvent.PointerProperties().apply {
                id = 0
                toolType = MotionEvent.TOOL_TYPE_MOUSE
            },
        )
        val coords = arrayOf(
            MotionEvent.PointerCoords().apply {
                x = px
                y = py
                setAxisValue(MotionEvent.AXIS_HSCROLL, hScroll)
                setAxisValue(MotionEvent.AXIS_VSCROLL, vScroll)
            },
        )

        val ev = MotionEvent.obtain(
            now,
            now,
            MotionEvent.ACTION_SCROLL,
            1,
            props,
            coords,
            0,
            0,
            1.0f,
            1.0f,
            0,
            0,
            InputDevice.SOURCE_MOUSE,
            0,
        )
        try {
            injectInputEvent(ev, displayId)
        } finally {
            ev.recycle()
        }
    }

    fun injectKey(msg: ShellProtocol.KeyMsg, displayId: Int = 0) {
        val now = SystemClock.uptimeMillis()
        when (msg.action) {
            ShellProtocol.KEY_DOWN -> {
                val downTime = if (msg.repeat == 0) {
                    keyDownTimes[msg.androidKeycode] = now
                    now
                } else {
                    keyDownTimes[msg.androidKeycode] ?: now
                }
                val ev = KeyEvent(
                    downTime,
                    now,
                    KeyEvent.ACTION_DOWN,
                    msg.androidKeycode,
                    msg.repeat,
                    msg.androidMetastate,
                    KeyCharacterMap.VIRTUAL_KEYBOARD,
                    0,
                    0,
                    InputDevice.SOURCE_KEYBOARD,
                )
                injectInputEvent(ev, displayId)
            }

            ShellProtocol.KEY_UP -> {
                val downTime = keyDownTimes.remove(msg.androidKeycode) ?: now
                val ev = KeyEvent(
                    downTime,
                    now,
                    KeyEvent.ACTION_UP,
                    msg.androidKeycode,
                    0,
                    msg.androidMetastate,
                    KeyCharacterMap.VIRTUAL_KEYBOARD,
                    0,
                    0,
                    InputDevice.SOURCE_KEYBOARD,
                )
                injectInputEvent(ev, displayId)
            }

            ShellProtocol.KEY_PRESS_RELEASE -> {
                pressReleaseKey(msg.androidKeycode, msg.androidMetastate, displayId)
            }
        }
    }

    fun injectText(text: String, displayId: Int = 0) {
        if (text.isEmpty()) return
        val unicodeBatch = StringBuilder()
        var i = 0
        while (i < text.length) {
            val ch = text[i]
            val events = if (ch.code < 0x80) keyCharMap.getEvents(charArrayOf(ch)) else null
            if (events != null && events.isNotEmpty()) {
                if (unicodeBatch.isNotEmpty()) {
                    pasteViaClipboard(unicodeBatch.toString(), displayId)
                    unicodeBatch.setLength(0)
                }
                for (ev in events) {
                    injectInputEvent(ev, displayId)
                }
            } else {
                unicodeBatch.append(ch)
            }
            i++
        }
        if (unicodeBatch.isNotEmpty()) {
            pasteViaClipboard(unicodeBatch.toString(), displayId)
        }
    }

    fun handleAction(msg: ShellProtocol.ActionMsg, displayId: Int = 0) {
        when (msg.actionId) {
            ShellProtocol.ACTION_BACK -> pressReleaseKey(KeyEvent.KEYCODE_BACK, 0, displayId)
            ShellProtocol.ACTION_HOME -> pressReleaseKey(KeyEvent.KEYCODE_HOME, 0, displayId)
            ShellProtocol.ACTION_RECENTS -> pressReleaseKey(KeyEvent.KEYCODE_APP_SWITCH, 0, displayId)
            ShellProtocol.ACTION_WAKE -> wakeDevice(displayId)
            ShellProtocol.ACTION_POWER -> {
                pressReleaseKey(KeyEvent.KEYCODE_POWER, 0, displayId)
                onDisplayStateChanged(ShellDisplayControl.snapshotDisplayMsg(displayId))
            }
            ShellProtocol.ACTION_SCREEN_OFF -> {
                val targetOff = when (msg.arg) {
                    ShellProtocol.SCREEN_OFF_ARG_ON -> false
                    ShellProtocol.SCREEN_OFF_ARG_OFF -> true
                    else -> !ShellDisplayControl.isPhysicalScreenOff()
                }
                applyScreenOff(targetOff, displayId)
            }
            ShellProtocol.ACTION_VOLUME_UP -> pressReleaseKey(KeyEvent.KEYCODE_VOLUME_UP, 0, displayId)
            ShellProtocol.ACTION_VOLUME_DOWN -> pressReleaseKey(KeyEvent.KEYCODE_VOLUME_DOWN, 0, displayId)
            ShellProtocol.ACTION_NOTIFICATIONS -> ShellServices.expandNotificationsPanel()
            ShellProtocol.ACTION_EXPAND_SETTINGS -> ShellServices.expandSettingsPanel()
            ShellProtocol.ACTION_COLLAPSE_PANELS -> ShellServices.collapsePanels()
            ShellProtocol.ACTION_ROTATE -> ShellServices.toggleRotation(displayId)
        }
    }

    fun applyScreenOff(screenOff: Boolean, displayId: Int = 0) {
        if (!screenOff) {
            ShellDisplayControl.setPhysicalDisplayPower(displayId, true)
            ShellServices.userActivity(displayId)
        } else {
            val ok = ShellDisplayControl.setPhysicalDisplayPower(displayId, false)
            if (!ok) {
                onError(ShellProtocol.ERR_SCREEN_POWER, "Could not turn off physical display on this ROM")
            }
        }
        onDisplayStateChanged(ShellDisplayControl.snapshotDisplayMsg(displayId))
    }

    fun wakeDevice(displayId: Int = 0) {
        if (!ShellServices.isScreenInteractive(displayId)) {
            pressReleaseKey(KeyEvent.KEYCODE_WAKEUP, 0, displayId)
        }
        ShellServices.userActivity(displayId)
        onDisplayStateChanged(ShellDisplayControl.snapshotDisplayMsg(displayId))
    }

    fun getClipboardText(): String? {
        val cm = clipboardManager ?: return null
        return try {
            val clip = cm.primaryClip ?: return null
            if (clip.itemCount <= 0) return null
            clip.getItemAt(0).text?.toString()
        } catch (t: Throwable) {
            ShellLog.w("getClipboardText failed: ${t.message}")
            null
        }
    }

    fun setClipboardText(text: String, paste: Boolean, displayId: Int = 0): Boolean {
        val cm = clipboardManager
        if (cm == null) {
            onError(ShellProtocol.ERR_CLIPBOARD, "Clipboard service unavailable")
            return false
        }
        try {
            val existing = getClipboardText()
            if (existing != text) {
                lastSetClipboardText = text
                cm.setPrimaryClip(ClipData.newPlainText(null, text))
            }
            if (paste) {
                injectPasteShortcut(displayId)
            }
            return true
        } catch (t: Throwable) {
            ShellLog.w("setClipboardText failed: ${t.message}")
            onError(ShellProtocol.ERR_CLIPBOARD, "Clipboard write failed: ${t.message}")
            return false
        }
    }

    private fun pasteViaClipboard(text: String, displayId: Int) {
        setClipboardText(text, paste = true, displayId = displayId)
    }

    private fun injectPasteShortcut(displayId: Int) {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.N) {
            pressReleaseKey(KeyEvent.KEYCODE_PASTE, 0, displayId)
        } else {
            pressReleaseKey(KeyEvent.KEYCODE_V, KeyEvent.META_CTRL_ON or KeyEvent.META_CTRL_LEFT_ON, displayId)
        }
    }

    private fun pressReleaseKey(keyCode: Int, metaState: Int, displayId: Int) {
        val now = SystemClock.uptimeMillis()
        val down = KeyEvent(
            now,
            now,
            KeyEvent.ACTION_DOWN,
            keyCode,
            0,
            metaState,
            KeyCharacterMap.VIRTUAL_KEYBOARD,
            0,
            0,
            InputDevice.SOURCE_KEYBOARD,
        )
        val up = KeyEvent(
            now,
            now,
            KeyEvent.ACTION_UP,
            keyCode,
            0,
            metaState,
            KeyCharacterMap.VIRTUAL_KEYBOARD,
            0,
            0,
            InputDevice.SOURCE_KEYBOARD,
        )
        injectInputEvent(down, displayId)
        injectInputEvent(up, displayId)
    }

    private fun injectInputEvent(event: InputEvent, displayId: Int): Boolean {
        val mgr = inputManagerObj ?: return false
        val method = injectMethod ?: return false
        if (displayId != 0) {
            runCatching { setDisplayIdMethod?.invoke(event, displayId) }
        }
        return try {
            (method.invoke(mgr, event, INJECT_MODE_ASYNC) as? Boolean) ?: false
        } catch (e: InvocationTargetException) {
            val cause = e.cause
            if (cause is SecurityException) {
                val now = SystemClock.uptimeMillis()
                val prev = lastPermErrorLogMs.get()
                if (now - prev >= 3000L && lastPermErrorLogMs.compareAndSet(prev, now)) {
                    ShellLog.e("Input injection denied: enable USB debugging (Security settings)", cause)
                    onError(
                        ShellProtocol.ERR_INPUT_PERM,
                        "Input injection denied (enable USB debugging Security settings on device)",
                    )
                }
                return false
            }
            ShellLog.w("injectInputEvent failed: ${cause?.message ?: e.message}")
            false
        } catch (t: Throwable) {
            ShellLog.w("injectInputEvent failed: ${t.message}")
            false
        }
    }

    private fun resolveInputManager(): Any? {
        runCatching {
            val svc = ShellEnvironment.getFakeContext().getSystemService(Context.INPUT_SERVICE)
            if (svc != null) return svc
        }
        runCatching {
            val globalCls = Class.forName("android.hardware.input.InputManagerGlobal")
            val inst = globalCls.getMethod("getInstance").invoke(null)
            if (inst != null) return inst
        }
        return runCatching {
            android.hardware.input.InputManager::class.java.getMethod("getInstance").invoke(null)
        }.getOrNull()
    }

    companion object {
        private const val INJECT_MODE_ASYNC = 0
        private const val MAX_POINTERS = 10

        internal fun normToPixel(norm: Int, extent: Int): Float {
            if (extent <= 1) return 0f
            val clamped = norm.coerceIn(0, 65535)
            return (clamped.toFloat() / 65535.0f) * (extent - 1).toFloat()
        }

        internal fun scaleScrollDelta(px: Int): Float {
            if (px == 0) return 0f
            return (px.toFloat() / 48.0f).coerceIn(-12.0f, 12.0f)
        }
    }
}
