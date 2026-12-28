package net.siraj.fastcontrol.session

import net.siraj.fastcontrol.Store
import net.siraj.fastcontrol.bridge.MdConstants
import net.siraj.fastcontrol.bridge.NativeTelemetry
import okhttp3.HttpUrl.Companion.toHttpUrlOrNull
import java.net.Inet4Address
import java.net.InetAddress
import java.util.concurrent.atomic.AtomicLong

/** Monotonic generation guard so stale async bootstrap/connect work cannot mutate a newer session. */
internal class SessionAttemptTracker {
    private val gen = AtomicLong(0L)

    fun begin(): Long = gen.incrementAndGet()

    fun invalidate(): Long = gen.incrementAndGet()

    fun current(): Long = gen.get()

    fun isCurrent(id: Long): Boolean = id > 0L && gen.get() == id
}

/**
 * Named-reason reference owner for WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON.
 * Prevents Live Screen and Voice Recording from clobbering each other's keep-awake state.
 */
internal class KeepScreenOnOwner(
    private val onStateChanged: (Boolean) -> Unit,
) {
    private val lock = Any()
    private val reasons = LinkedHashSet<String>()

    fun setHeld(reason: String, held: Boolean) {
        val nextState: Boolean?
        synchronized(lock) {
            val before = reasons.isNotEmpty()
            if (held) {
                reasons.add(reason)
            } else {
                reasons.remove(reason)
            }
            val after = reasons.isNotEmpty()
            nextState = if (before != after) after else null
        }
        if (nextState != null) {
            onStateChanged(nextState)
        }
    }

    fun isHeld(): Boolean = synchronized(lock) { reasons.isNotEmpty() }

    fun clearAll() {
        val hadAny: Boolean
        synchronized(lock) {
            hadAny = reasons.isNotEmpty()
            reasons.clear()
        }
        if (hadAny) {
            onStateChanged(false)
        }
    }
}

/**
 * Tracks held mouse buttons and hardware keys so teardown/disconnect always releases them
 * cleanly on the Mac host without leaving stuck buttons or modifiers.
 */
internal class InputReleaseDispatcher {
    private val lock = Any()
    private val heldButtons = LinkedHashSet<Int>()
    private val heldKeys = LinkedHashSet<Int>()

    fun recordMouseEvent(action: Int, button: Int) {
        if (button == MdConstants.BTN_NONE) return
        synchronized(lock) {
            when (action) {
                MdConstants.MOUSE_DOWN, MdConstants.MOUSE_DOWN_AT_CURSOR -> heldButtons.add(button)
                MdConstants.MOUSE_UP, MdConstants.MOUSE_UP_AT_CURSOR -> heldButtons.remove(button)
            }
        }
    }

    fun recordKeyEvent(macKeycode: Int, isDown: Boolean) {
        synchronized(lock) {
            if (isDown) {
                heldKeys.add(macKeycode)
            } else {
                heldKeys.remove(macKeycode)
            }
        }
    }

    fun releaseAll(
        sendMouseUp: (button: Int) -> Unit,
        sendKeyUp: (macKeycode: Int) -> Unit,
    ) {
        val buttons: List<Int>
        val keys: List<Int>
        synchronized(lock) {
            buttons = heldButtons.toList()
            keys = heldKeys.toList()
            heldButtons.clear()
            heldKeys.clear()
        }
        for (btn in buttons) {
            sendMouseUp(btn)
        }
        for (key in keys) {
            sendKeyUp(key)
        }
    }

    fun hasHeldInputs(): Boolean = synchronized(lock) {
        heldButtons.isNotEmpty() || heldKeys.isNotEmpty()
    }
}

/** Routes native session state changes into UI phases and recovery actions. */
internal class SessionStateCallbackRouter {
    data class Action(
        val phase: ScreenPhase,
        val requestIdr: Boolean = false,
        val resetDecoder: Boolean = false,
        val releaseHeldInputs: Boolean = false,
    )

    fun route(
        nativeState: Int,
        telemetry: NativeTelemetry,
        firstFrameRendered: Boolean,
    ): Action = when (nativeState) {
        MdConstants.STATE_CONNECTED -> Action(
            phase = if (firstFrameRendered) ScreenPhase.LIVE else ScreenPhase.OPENING,
            requestIdr = !firstFrameRendered,
        )
        MdConstants.STATE_RESUMING -> Action(
            phase = ScreenPhase.RECONNECTING,
            resetDecoder = true,
            releaseHeldInputs = true,
        )
        MdConstants.STATE_HANDSHAKING, MdConstants.STATE_PAIRING -> Action(
            phase = if (firstFrameRendered) ScreenPhase.RECONNECTING else ScreenPhase.OPENING,
        )
        MdConstants.STATE_DISCONNECTED -> Action(
            phase = ScreenPhase.RECONNECTING,
            resetDecoder = true,
            releaseHeldInputs = true,
        )
        else -> Action(
            phase = ScreenPhase.IDLE,
            releaseHeldInputs = true,
        )
    }
}

data class ScreenEndpoint(
    val host: String,
    val port: Int,
    val pathKind: Int,
)

/**
 * Builds an ordered, deduplicated list of UDP screen endpoints preferring LAN IPv4,
 * then .local mDNS, then Tailscale CGNAT/MagicDNS, then direct fallback hosts.
 */
internal object ScreenEndpointBuilder {
    fun build(
        bootstrapEndpoints: List<ScreenEndpoint>,
        serverUrls: List<String>,
        discoveredLanHost: String? = null,
        udpPort: Int = MdConstants.DEFAULT_PORT,
    ): List<ScreenEndpoint> {
        val safePort = udpPort.coerceIn(1, 65535)
        val seen = LinkedHashSet<String>()
        val candidates = ArrayList<ScreenEndpoint>()

        fun add(rawHost: String?, port: Int, explicitKind: Int?) {
            val host = rawHost?.trim()?.trimEnd('.')?.removePrefix("[")?.removeSuffix("]").orEmpty()
            if (host.isEmpty() || host == "0.0.0.0" || host == "::") return
            val p = port.coerceIn(1, 65535)
            val key = "${host.lowercase()}:$p"
            if (!seen.add(key)) return
            val kind = explicitKind?.takeIf { it != MdConstants.PATH_UNKNOWN } ?: classifyHost(host)
            candidates.add(ScreenEndpoint(host = host, port = p, pathKind = kind))
        }

        if (!discoveredLanHost.isNullOrBlank()) {
            add(discoveredLanHost, safePort, MdConstants.PATH_LAN)
        }
        for (ep in bootstrapEndpoints) {
            add(ep.host, ep.port, ep.pathKind)
        }
        for (url in serverUrls) {
            val parsed = url.toHttpUrlOrNull() ?: continue
            add(parsed.host, safePort, null)
        }

        return candidates.sortedBy { priorityOf(it) }
    }

    internal fun parsePathKind(raw: String?): Int = when (raw?.trim()?.lowercase()) {
        "lan" -> MdConstants.PATH_LAN
        "tailscale" -> MdConstants.PATH_TAILSCALE
        "direct" -> MdConstants.PATH_DIRECT
        else -> MdConstants.PATH_UNKNOWN
    }

    internal fun classifyHost(host: String): Int {
        val lower = host.lowercase()
        if (lower.endsWith(".ts.net")) return MdConstants.PATH_TAILSCALE
        if (lower.endsWith(".local")) return MdConstants.PATH_LAN
        if (Store.isStableFallbackHost("https://$lower")) return MdConstants.PATH_TAILSCALE
        val addr = runCatching { InetAddress.getByName(lower) }.getOrNull()
        if (addr is Inet4Address && addr.isSiteLocalAddress) return MdConstants.PATH_LAN
        return MdConstants.PATH_DIRECT
    }

    private fun priorityOf(ep: ScreenEndpoint): Int {
        val lower = ep.host.lowercase()
        return when {
            ep.pathKind == MdConstants.PATH_LAN && !lower.endsWith(".local") -> 0
            ep.pathKind == MdConstants.PATH_LAN -> 1
            ep.pathKind == MdConstants.PATH_TAILSCALE -> 2
            else -> 3
        }
    }
}
