package net.siraj.fastcontrol.session

import net.siraj.fastcontrol.bridge.MdConstants
import net.siraj.fastcontrol.input.MacKeyMap

internal const val MAX_HTTP_CLIPBOARD_TEXT_BYTES = 256 * 1024
internal const val EXTRA_SHARE_CONSUMED = "net.siraj.fastcontrol.internal.SHARE_CONSUMED"

internal sealed class SharedPayload {
    data class Text(val text: String, val autoPaste: Boolean) : SharedPayload()
    data class Images(val uriStrings: List<String>) : SharedPayload()
}

internal data class ShareRouteDecision(
    val stayInLiveScreen: Boolean,
    val copyToPhoneClipboard: Boolean,
    val targetServerId: String?,
)

internal sealed class PhoneClipboardContent {
    data class Text(val text: String) : PhoneClipboardContent()
    data class Image(val uriString: String) : PhoneClipboardContent()
    data object EmptyOrUnreadable : PhoneClipboardContent()
}

internal sealed class ClipboardPastePlan {
    data class SyncTextAndPaste(
        val text: String,
        val pasteKeyCode: Int,
        val pasteModifiers: Int,
        val useAtomicHttpFirst: Boolean,
    ) : ClipboardPastePlan()

    data class SyncImageAndPaste(val uriString: String) : ClipboardPastePlan()

    data class RemotePasteKeyOnly(
        val pasteKeyCode: Int,
        val pasteModifiers: Int,
    ) : ClipboardPastePlan()
}

internal fun pasteModifierForPlatform(hostPlatform: String): Int =
    if (hostPlatform == "windows") MdConstants.MOD_CTRL else MdConstants.MOD_CMD

/**
 * Pure text extraction for Android share intents (ACTION_SEND, ACTION_SEND_MULTIPLE,
 * ACTION_PROCESS_TEXT). Falls back to ClipData item text when EXTRA_TEXT is absent.
 */
internal fun extractSharedTextPayload(
    action: String?,
    mimeType: String?,
    extraText: CharSequence?,
    extraTextList: List<CharSequence>?,
    processText: CharSequence?,
    clipTexts: List<CharSequence>,
): SharedPayload.Text? {
    val cleanMime = mimeType?.substringBefore(';')?.trim()?.lowercase().orEmpty()
    return when (action) {
        "android.intent.action.PROCESS_TEXT" -> {
            val value = processText?.toString().orEmpty()
            if (value.isNotEmpty()) SharedPayload.Text(value, autoPaste = true) else null
        }
        "android.intent.action.SEND" -> {
            val direct = extraText?.toString().orEmpty()
            if (direct.isNotEmpty()) {
                return SharedPayload.Text(direct, autoPaste = false)
            }
            if (cleanMime.startsWith("text/") || cleanMime.isEmpty()) {
                val clipFallback = clipTexts.firstOrNull { it.isNotEmpty() }?.toString().orEmpty()
                if (clipFallback.isNotEmpty()) {
                    return SharedPayload.Text(clipFallback, autoPaste = false)
                }
            }
            null
        }
        "android.intent.action.SEND_MULTIPLE" -> {
            val joined = extraTextList
                ?.mapNotNull { it.toString().takeIf(String::isNotEmpty) }
                ?.joinToString("\n")
                .orEmpty()
            if (joined.isNotEmpty()) {
                return SharedPayload.Text(joined, autoPaste = false)
            }
            if (cleanMime.startsWith("text/") || cleanMime.isEmpty()) {
                val clipJoined = clipTexts
                    .mapNotNull { it.toString().takeIf(String::isNotEmpty) }
                    .joinToString("\n")
                if (clipJoined.isNotEmpty()) {
                    return SharedPayload.Text(clipJoined, autoPaste = false)
                }
            }
            null
        }
        else -> null
    }
}

/**
 * Decides whether a share intent stays inside the active Live Screen overlay (and mirrors
 * shared text to Android's clipboard + remote host) or preserves the dormant home flow.
 */
internal fun decideShareRoute(
    liveScreenActive: Boolean,
    activeScreenServerId: String?,
    payload: SharedPayload,
): ShareRouteDecision {
    if (!liveScreenActive) {
        return ShareRouteDecision(
            stayInLiveScreen = false,
            copyToPhoneClipboard = false,
            targetServerId = null,
        )
    }
    return ShareRouteDecision(
        stayInLiveScreen = true,
        copyToPhoneClipboard = payload is SharedPayload.Text,
        targetServerId = activeScreenServerId?.takeIf { it.isNotBlank() },
    )
}

/**
 * Deduplicates Android share intents across configuration changes, savedInstanceState
 * restoration, Recents history relaunches, and rapid duplicate system deliveries.
 */
internal class ShareIntentDeduplicator(
    private val burstWindowMs: Long = DEFAULT_BURST_WINDOW_MS,
) {
    private var lastHandledKey: String = ""
    private var lastHandledAtMs: Long = Long.MIN_VALUE
    private var restoredKey: String = ""

    fun restoreHandledKey(savedKey: String?) {
        restoredKey = savedKey.orEmpty()
        if (restoredKey.isNotEmpty()) {
            lastHandledKey = restoredKey
        }
    }

    fun currentHandledKey(): String = lastHandledKey

    fun tryClaim(
        dedupKey: String,
        launchedFromHistory: Boolean,
        alreadyMarkedConsumed: Boolean,
        fromSavedState: Boolean,
        nowMs: Long,
    ): Boolean {
        if (dedupKey.isEmpty() || launchedFromHistory || alreadyMarkedConsumed) {
            return false
        }
        if (fromSavedState && dedupKey == restoredKey) {
            return false
        }
        if (dedupKey == lastHandledKey &&
            lastHandledAtMs != Long.MIN_VALUE &&
            nowMs >= lastHandledAtMs &&
            (nowMs - lastHandledAtMs) < burstWindowMs
        ) {
            return false
        }
        lastHandledKey = dedupKey
        lastHandledAtMs = nowMs
        if (fromSavedState) {
            restoredKey = dedupKey
        }
        return true
    }

    companion object {
        const val DEFAULT_BURST_WINDOW_MS = 1_500L
    }
}

/**
 * Resolves Android clipboard item priority: explicit text first, then image URI (before
 * coerceToText turns an image content:// URI into a raw URI string), then coerced text.
 */
internal fun resolvePhoneClipboardContent(
    hasImageMime: Boolean,
    itemText: CharSequence?,
    itemUriString: String?,
    uriIsImage: Boolean,
    coercedText: CharSequence?,
): PhoneClipboardContent {
    val directText = itemText?.toString().orEmpty()
    if (directText.isNotEmpty()) {
        return PhoneClipboardContent.Text(directText)
    }
    val cleanUri = itemUriString?.trim().orEmpty()
    if (cleanUri.isNotEmpty() && (hasImageMime || uriIsImage)) {
        return PhoneClipboardContent.Image(cleanUri)
    }
    val fallbackText = coercedText?.toString().orEmpty()
    if (fallbackText.isNotEmpty()) {
        return PhoneClipboardContent.Text(fallbackText)
    }
    return PhoneClipboardContent.EmptyOrUnreadable
}

/**
 * Plans how Cmd+V (macOS) / Ctrl+V (Windows) should sync Android's clipboard and paste
 * into the active remote session with strict sync-before-paste ordering.
 */
internal fun planClipboardPaste(
    content: PhoneClipboardContent,
    hostPlatform: String,
    hasServer: Boolean,
): ClipboardPastePlan {
    val pasteMod = pasteModifierForPlatform(hostPlatform)
    return when (content) {
        is PhoneClipboardContent.Text -> {
            if (content.text.isEmpty()) {
                ClipboardPastePlan.RemotePasteKeyOnly(MacKeyMap.KVK_ANSI_V, pasteMod)
            } else {
                val utf8Size = content.text.toByteArray(Charsets.UTF_8).size
                ClipboardPastePlan.SyncTextAndPaste(
                    text = content.text,
                    pasteKeyCode = MacKeyMap.KVK_ANSI_V,
                    pasteModifiers = pasteMod,
                    useAtomicHttpFirst = hasServer && utf8Size <= MAX_HTTP_CLIPBOARD_TEXT_BYTES,
                )
            }
        }
        is PhoneClipboardContent.Image -> ClipboardPastePlan.SyncImageAndPaste(content.uriString)
        PhoneClipboardContent.EmptyOrUnreadable ->
            ClipboardPastePlan.RemotePasteKeyOnly(MacKeyMap.KVK_ANSI_V, pasteMod)
    }
}
