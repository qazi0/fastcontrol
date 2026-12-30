package net.siraj.fastcontrol.host

import android.accessibilityservice.AccessibilityService
import android.accessibilityservice.GestureDescription
import android.content.ClipData
import android.content.ClipboardManager
import android.graphics.Path
import android.os.Build
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.view.accessibility.AccessibilityEvent
import android.view.accessibility.AccessibilityNodeInfo

/**
 * Tier 2 pure-app input fallback when UID-2000 ShellHostMain is not running (for example
 * immediately after a reboot before ADB shell daemon respawn).
 *
 * Uses zero background polling; executes touch/drag/scroll gestures, navigation global actions,
 * and focused-field text injection strictly on demand when a paired Mac viewer sends input.
 */
class FastControlAccessibilityService : AccessibilityService() {

    private val mainHandler = Handler(Looper.getMainLooper())
    private var dragActive = false
    private var dragStartX = 0f
    private var dragStartY = 0f
    private var dragLastX = 0f
    private var dragLastY = 0f
    private var dragPath: Path? = null

    override fun onServiceConnected() {
        super.onServiceConnected()
        instance = this
    }

    override fun onAccessibilityEvent(event: AccessibilityEvent?) = Unit

    override fun onInterrupt() = Unit

    override fun onDestroy() {
        if (instance === this) {
            instance = null
        }
        mainHandler.removeCallbacksAndMessages(null)
        super.onDestroy()
    }

    fun dispatchTouch(action: Int, normX: Int, normY: Int, dispW: Int, dispH: Int) {
        val w = dispW.coerceAtLeast(1)
        val h = dispH.coerceAtLeast(1)
        val px = ((normX.coerceIn(0, 65535) / 65535f) * (w - 1)).coerceIn(0f, (w - 1).toFloat())
        val py = ((normY.coerceIn(0, 65535) / 65535f) * (h - 1)).coerceIn(0f, (h - 1).toFloat())
        mainHandler.post {
            when (action) {
                ShellIpcWire.TOUCH_DOWN -> {
                    dragActive = true
                    dragStartX = px
                    dragStartY = py
                    dragLastX = px
                    dragLastY = py
                    dragPath = Path().apply { moveTo(px, py) }
                }
                ShellIpcWire.TOUCH_MOVE -> {
                    if (dragActive) {
                        val dx = px - dragLastX
                        val dy = py - dragLastY
                        if (dx * dx + dy * dy >= 16f) {
                            dragPath?.lineTo(px, py)
                            dragLastX = px
                            dragLastY = py
                        }
                    }
                }
                ShellIpcWire.TOUCH_UP -> {
                    if (!dragActive) {
                        tapPoint(px, py)
                    } else {
                        val p = dragPath ?: Path().apply { moveTo(dragStartX, dragStartY) }
                        val dx = px - dragStartX
                        val dy = py - dragStartY
                        val distSq = dx * dx + dy * dy
                        if (distSq < 144f) {
                            tapPoint(px, py)
                        } else {
                            p.lineTo(px, py)
                            val durMs = (120L + (kotlin.math.sqrt(distSq.toDouble()) * 0.25).toLong())
                                .coerceIn(120L, 420L)
                            val stroke = GestureDescription.StrokeDescription(p, 0L, durMs)
                            dispatchGesture(GestureDescription.Builder().addStroke(stroke).build(), null, null)
                        }
                    }
                    dragActive = false
                    dragPath = null
                }
                ShellIpcWire.TOUCH_CANCEL -> {
                    dragActive = false
                    dragPath = null
                }
            }
        }
    }

    fun dispatchScroll(normX: Int, normY: Int, dxPx: Int, dyPx: Int, dispW: Int, dispH: Int) {
        if (dxPx == 0 && dyPx == 0) return
        val w = dispW.coerceAtLeast(1).toFloat()
        val h = dispH.coerceAtLeast(1).toFloat()
        val sx = ((normX.coerceIn(0, 65535) / 65535f) * (w - 1f)).coerceIn(w * 0.1f, w * 0.9f)
        val sy = ((normY.coerceIn(0, 65535) / 65535f) * (h - 1f)).coerceIn(h * 0.15f, h * 0.85f)
        val ex = (sx + dxPx.coerceIn(-400, 400)).coerceIn(8f, w - 8f)
        val ey = (sy + dyPx.coerceIn(-500, 500)).coerceIn(8f, h - 8f)
        if (kotlin.math.abs(ex - sx) < 4f && kotlin.math.abs(ey - sy) < 4f) return
        mainHandler.post {
            val path = Path().apply {
                moveTo(sx, sy)
                lineTo(ex, ey)
            }
            val stroke = GestureDescription.StrokeDescription(path, 0L, 140L)
            dispatchGesture(GestureDescription.Builder().addStroke(stroke).build(), null, null)
        }
    }

    fun performAndroidAction(actionId: Int): Boolean {
        val globalAction = when (actionId) {
            ShellIpcWire.ACTION_BACK -> GLOBAL_ACTION_BACK
            ShellIpcWire.ACTION_HOME -> GLOBAL_ACTION_HOME
            ShellIpcWire.ACTION_RECENTS -> GLOBAL_ACTION_RECENTS
            ShellIpcWire.ACTION_NOTIFICATIONS -> GLOBAL_ACTION_NOTIFICATIONS
            ShellIpcWire.ACTION_EXPAND_SETTINGS -> GLOBAL_ACTION_QUICK_SETTINGS
            ShellIpcWire.ACTION_POWER -> {
                if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.P) GLOBAL_ACTION_LOCK_SCREEN
                else GLOBAL_ACTION_POWER_DIALOG
            }
            else -> return false
        }
        return runCatching { performGlobalAction(globalAction) }.getOrDefault(false)
    }

    fun injectText(text: String) {
        if (text.isEmpty()) return
        mainHandler.post {
            val focused = findFocus(AccessibilityNodeInfo.FOCUS_INPUT) ?: return@post
            try {
                val cm = getSystemService(ClipboardManager::class.java)
                cm?.setPrimaryClip(ClipData.newPlainText("fastcontrol", text))
                val pasted = focused.performAction(AccessibilityNodeInfo.ACTION_PASTE)
                if (!pasted) {
                    val current = focused.text?.toString().orEmpty()
                    val args = Bundle().apply {
                        putCharSequence(AccessibilityNodeInfo.ACTION_ARGUMENT_SET_TEXT_CHARSEQUENCE, current + text)
                    }
                    focused.performAction(AccessibilityNodeInfo.ACTION_SET_TEXT, args)
                }
            } finally {
                @Suppress("DEPRECATION")
                runCatching { focused.recycle() }
            }
        }
    }

    fun injectBackspace() {
        mainHandler.post {
            val focused = findFocus(AccessibilityNodeInfo.FOCUS_INPUT) ?: return@post
            try {
                val current = focused.text?.toString().orEmpty()
                if (current.isNotEmpty()) {
                    val args = Bundle().apply {
                        putCharSequence(
                            AccessibilityNodeInfo.ACTION_ARGUMENT_SET_TEXT_CHARSEQUENCE,
                            current.dropLast(1),
                        )
                    }
                    focused.performAction(AccessibilityNodeInfo.ACTION_SET_TEXT, args)
                }
            } finally {
                @Suppress("DEPRECATION")
                runCatching { focused.recycle() }
            }
        }
    }

    private fun tapPoint(px: Float, py: Float) {
        val path = Path().apply { moveTo(px, py) }
        val stroke = GestureDescription.StrokeDescription(path, 0L, 40L)
        dispatchGesture(GestureDescription.Builder().addStroke(stroke).build(), null, null)
    }

    companion object {
        @Volatile
        var instance: FastControlAccessibilityService? = null
            private set

        val isEnabled: Boolean
            get() = instance != null
    }
}
