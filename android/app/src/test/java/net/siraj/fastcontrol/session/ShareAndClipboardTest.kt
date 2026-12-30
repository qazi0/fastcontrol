package net.siraj.fastcontrol.session

import net.siraj.fastcontrol.bridge.MdConstants
import net.siraj.fastcontrol.input.MacKeyMap
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class ShareAndClipboardTest {

    @Test
    fun shareTextRoutesIntoActiveLiveScreenAndCopiesToPhoneClipboard() {
        val payload = SharedPayload.Text("https://x.com/fastcontrol/status/123", autoPaste = false)
        val route = decideShareRoute(
            liveScreenActive = true,
            activeScreenServerId = "m5p",
            payload = payload,
        )
        assertTrue(route.stayInLiveScreen)
        assertTrue(route.copyToPhoneClipboard)
        assertEquals("m5p", route.targetServerId)
    }

    @Test
    fun shareImageRoutesIntoActiveLiveScreenWithoutPhoneTextCopy() {
        val uriStr = "content://media/external/images/media/42"
        val route = decideShareRoute(
            liveScreenActive = true,
            activeScreenServerId = "m5p",
            payload = SharedPayload.Images(listOf(uriStr)),
        )
        assertTrue(route.stayInLiveScreen)
        assertFalse(route.copyToPhoneClipboard)
        assertEquals("m5p", route.targetServerId)
    }

    @Test
    fun shareFallsBackToHomeFlowWhenNoLiveScreenSessionIsActive() {
        val route = decideShareRoute(
            liveScreenActive = false,
            activeScreenServerId = "m5p",
            payload = SharedPayload.Text("hello", autoPaste = false),
        )
        assertFalse(route.stayInLiveScreen)
        assertFalse(route.copyToPhoneClipboard)
        assertNull(route.targetServerId)
    }

    @Test
    fun shareExtractorSupportsExtraTextClipDataFallbackAndProcessText() {
        val direct = extractSharedTextPayload(
            action = "android.intent.action.SEND",
            mimeType = "text/plain; charset=utf-8",
            extraText = "https://x.com/post/1",
            extraTextList = null,
            processText = null,
            clipTexts = listOf("fallback"),
        )
        assertEquals(SharedPayload.Text("https://x.com/post/1", autoPaste = false), direct)

        // When EXTRA_TEXT is absent, fall back cleanly to ClipData item text.
        val clipFallback = extractSharedTextPayload(
            action = "android.intent.action.SEND",
            mimeType = "text/plain",
            extraText = null,
            extraTextList = null,
            processText = null,
            clipTexts = listOf("https://x.com/from-clip"),
        )
        assertEquals(SharedPayload.Text("https://x.com/from-clip", autoPaste = false), clipFallback)

        // Multi-text share joins items cleanly.
        val multi = extractSharedTextPayload(
            action = "android.intent.action.SEND_MULTIPLE",
            mimeType = "text/plain",
            extraText = null,
            extraTextList = listOf("first", "second"),
            processText = null,
            clipTexts = emptyList(),
        )
        assertEquals(SharedPayload.Text("first\nsecond", autoPaste = false), multi)

        // Process Text keeps autoPaste enabled.
        val processed = extractSharedTextPayload(
            action = "android.intent.action.PROCESS_TEXT",
            mimeType = "text/plain",
            extraText = null,
            extraTextList = null,
            processText = "selected phrase",
            clipTexts = emptyList(),
        )
        assertEquals(SharedPayload.Text("selected phrase", autoPaste = true), processed)
    }

    @Test
    fun shareDeduplicatorBlocksHistoryConfigChangeAndBurstDuplicates() {
        val dedup = ShareIntentDeduplicator(burstWindowMs = 1_500L)
        val key = "android.intent.action.SEND|text/plain|T|false|https://x.com/1"

        // First real share succeeds.
        assertTrue(
            dedup.tryClaim(
                dedupKey = key,
                launchedFromHistory = false,
                alreadyMarkedConsumed = false,
                fromSavedState = false,
                nowMs = 10_000L,
            ),
        )
        assertEquals(key, dedup.currentHandledKey())

        // Duplicate delivery of an already-marked Intent is blocked.
        assertFalse(
            dedup.tryClaim(
                dedupKey = key,
                launchedFromHistory = false,
                alreadyMarkedConsumed = true,
                fromSavedState = false,
                nowMs = 10_050L,
            ),
        )

        // Rapid duplicate burst within window is blocked even on a copied Intent.
        assertFalse(
            dedup.tryClaim(
                dedupKey = key,
                launchedFromHistory = false,
                alreadyMarkedConsumed = false,
                fromSavedState = false,
                nowMs = 10_800L,
            ),
        )

        // Recents history relaunch is always blocked.
        assertFalse(
            dedup.tryClaim(
                dedupKey = key,
                launchedFromHistory = true,
                alreadyMarkedConsumed = false,
                fromSavedState = false,
                nowMs = 20_000L,
            ),
        )

        // Config-change recreation restoring savedInstanceState blocks re-delivery of the same share.
        val recreated = ShareIntentDeduplicator(burstWindowMs = 1_500L)
        recreated.restoreHandledKey(dedup.currentHandledKey())
        assertFalse(
            recreated.tryClaim(
                dedupKey = key,
                launchedFromHistory = false,
                alreadyMarkedConsumed = false,
                fromSavedState = true,
                nowMs = 25_000L,
            ),
        )

        // A genuinely new share of the same URL later succeeds cleanly.
        assertTrue(
            dedup.tryClaim(
                dedupKey = key,
                launchedFromHistory = false,
                alreadyMarkedConsumed = false,
                fromSavedState = false,
                nowMs = 15_000L,
            ),
        )
    }

    @Test
    fun clipboardPastePlannerSelectsAtomicSyncBeforePasteAndPlatformModifiers() {
        val macPlan = planClipboardPaste(
            content = PhoneClipboardContent.Text("https://x.com/link"),
            hostPlatform = "darwin",
            hasServer = true,
        )
        assertEquals(
            ClipboardPastePlan.SyncTextAndPaste(
                text = "https://x.com/link",
                pasteKeyCode = MacKeyMap.KVK_ANSI_V,
                pasteModifiers = MdConstants.MOD_CMD,
                useAtomicHttpFirst = true,
            ),
            macPlan,
        )

        val winPlan = planClipboardPaste(
            content = PhoneClipboardContent.Text("hello windows"),
            hostPlatform = "windows",
            hasServer = true,
        )
        assertEquals(
            ClipboardPastePlan.SyncTextAndPaste(
                text = "hello windows",
                pasteKeyCode = MacKeyMap.KVK_ANSI_V,
                pasteModifiers = MdConstants.MOD_CTRL,
                useAtomicHttpFirst = true,
            ),
            winPlan,
        )

        // Payloads over 256 KB bypass the 256 KB HTTP endpoint limit and use UDP sync + wait + key.
        val huge = "x".repeat(MAX_HTTP_CLIPBOARD_TEXT_BYTES + 16)
        val hugePlan = planClipboardPaste(
            content = PhoneClipboardContent.Text(huge),
            hostPlatform = "darwin",
            hasServer = true,
        ) as ClipboardPastePlan.SyncTextAndPaste
        assertFalse(hugePlan.useAtomicHttpFirst)
        assertEquals(MdConstants.MOD_CMD, hugePlan.pasteModifiers)

        // Empty or unreadable clipboard falls back cleanly to remote Cmd+V / Ctrl+V.
        assertEquals(
            ClipboardPastePlan.RemotePasteKeyOnly(MacKeyMap.KVK_ANSI_V, MdConstants.MOD_CMD),
            planClipboardPaste(PhoneClipboardContent.EmptyOrUnreadable, "darwin", hasServer = true),
        )
        assertEquals(
            ClipboardPastePlan.RemotePasteKeyOnly(MacKeyMap.KVK_ANSI_V, MdConstants.MOD_CTRL),
            planClipboardPaste(PhoneClipboardContent.EmptyOrUnreadable, "windows", hasServer = true),
        )
    }

    @Test
    fun clipboardContentResolverHandlesTextImageUriAndFallbackCleanly() {
        val imgUri = "content://media/external/images/media/7"

        assertEquals(
            PhoneClipboardContent.Text("copied text"),
            resolvePhoneClipboardContent(
                hasImageMime = false,
                itemText = "copied text",
                itemUriString = null,
                uriIsImage = false,
                coercedText = "copied text",
            ),
        )

        // Image URI takes precedence over coerceToText so raw content:// URIs are never pasted as text.
        val imgContent = resolvePhoneClipboardContent(
            hasImageMime = true,
            itemText = null,
            itemUriString = imgUri,
            uriIsImage = true,
            coercedText = "content://media/external/images/media/7",
        )
        assertEquals(PhoneClipboardContent.Image(imgUri), imgContent)
        val imgPlan = planClipboardPaste(imgContent, "darwin", hasServer = true)
        assertNotNull(imgPlan as? ClipboardPastePlan.SyncImageAndPaste)

        // Coerced text fallback still works for non-image clips without explicit itemText.
        assertEquals(
            PhoneClipboardContent.Text("https://example.com"),
            resolvePhoneClipboardContent(
                hasImageMime = false,
                itemText = null,
                itemUriString = "https://example.com",
                uriIsImage = false,
                coercedText = "https://example.com",
            ),
        )

        assertEquals(
            PhoneClipboardContent.EmptyOrUnreadable,
            resolvePhoneClipboardContent(
                hasImageMime = false,
                itemText = "",
                itemUriString = null,
                uriIsImage = false,
                coercedText = "",
            ),
        )
    }
}
