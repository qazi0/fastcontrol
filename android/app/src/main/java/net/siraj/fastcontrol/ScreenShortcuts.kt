package net.siraj.fastcontrol

import android.content.Context
import android.content.Intent
import android.content.pm.ShortcutInfo
import android.content.pm.ShortcutManager
import android.graphics.drawable.Icon

/**
 * Publishes dynamic launcher shortcuts and supports pinned home-screen shortcuts
 * that launch straight into a paired Mac's Live Screen at t=0ms without waiting on WebView.
 */
object ScreenShortcuts {
    const val ACTION_OPEN_SCREEN = "net.siraj.fastcontrol.OPEN_SCREEN"
    const val EXTRA_SERVER = "server"
    private const val MAX_DYNAMIC_SHORTCUTS = 3

    fun shortcutId(serverId: String): String = "screen_${serverId.trim()}"

    fun shortLabel(serverName: String): String {
        val clean = serverName.trim().ifBlank { "Mac" }
        val full = "$clean Screen"
        return if (full.length <= 22) full else clean.take(15).trimEnd() + " Screen"
    }

    fun longLabel(serverName: String): String {
        val clean = serverName.trim().ifBlank { "Mac" }
        return "Open $clean Live Screen"
    }

    fun orderServers(servers: List<Server>, preferredServerId: String? = null): List<Server> {
        if (servers.isEmpty()) return emptyList()
        val pref = preferredServerId?.trim().orEmpty()
        if (pref.isEmpty()) return servers.take(MAX_DYNAMIC_SHORTCUTS)
        val first = servers.firstOrNull { it.id == pref }
        val rest = servers.filter { it.id != pref }
        return (listOfNotNull(first) + rest).take(MAX_DYNAMIC_SHORTCUTS)
    }

    fun buildLaunchIntent(context: Context, serverId: String): Intent =
        Intent(context, MainActivity::class.java)
            .setAction(ACTION_OPEN_SCREEN)
            .putExtra(EXTRA_SERVER, serverId)
            .addFlags(Intent.FLAG_ACTIVITY_CLEAR_TOP or Intent.FLAG_ACTIVITY_SINGLE_TOP)

    private fun buildShortcutInfo(context: Context, server: Server): ShortcutInfo {
        val name = server.name.ifBlank { server.id }
        return ShortcutInfo.Builder(context, shortcutId(server.id))
            .setShortLabel(shortLabel(name))
            .setLongLabel(longLabel(name))
            .setIcon(Icon.createWithResource(context, R.drawable.ic_shortcut_screen))
            .setIntent(buildLaunchIntent(context, server.id))
            .build()
    }

    fun syncDynamicShortcuts(context: Context, preferredServerId: String? = null) {
        runCatching {
            val sm = context.getSystemService(ShortcutManager::class.java) ?: return
            val ordered = orderServers(Store.servers(context), preferredServerId)
            val infos = ordered.map { buildShortcutInfo(context, it) }
            sm.dynamicShortcuts = infos
            if (infos.isNotEmpty()) {
                val pinnedIds = sm.pinnedShortcuts.map { it.id }.toSet()
                val toUpdate = infos.filter { it.id in pinnedIds }
                if (toUpdate.isNotEmpty()) {
                    sm.updateShortcuts(toUpdate)
                }
            }
        }
    }

    fun reportUsed(context: Context, serverId: String?) {
        val id = serverId?.trim().orEmpty()
        if (id.isEmpty()) return
        runCatching {
            context.getSystemService(ShortcutManager::class.java)?.reportShortcutUsed(shortcutId(id))
        }
    }

    fun canPin(context: Context): Boolean =
        runCatching {
            context.getSystemService(ShortcutManager::class.java)?.isRequestPinShortcutSupported == true
        }.getOrDefault(false)

    fun requestPin(context: Context, serverId: String?): Boolean {
        val sm = context.getSystemService(ShortcutManager::class.java) ?: return false
        if (!sm.isRequestPinShortcutSupported) return false
        val servers = Store.servers(context)
        val server = serverId?.trim()?.takeIf { it.isNotEmpty() }?.let { id ->
            servers.firstOrNull { it.id == id }
        } ?: servers.firstOrNull() ?: return false
        val info = buildShortcutInfo(context, server)
        return runCatching { sm.requestPinShortcut(info, null) }.getOrDefault(false)
    }
}
