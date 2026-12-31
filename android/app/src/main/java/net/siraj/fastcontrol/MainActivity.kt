package net.siraj.fastcontrol

import android.Manifest
import android.annotation.SuppressLint
import android.content.ActivityNotFoundException
import android.content.ClipData
import android.content.ClipboardManager
import android.content.Context
import android.content.Intent
import android.content.pm.ActivityInfo
import android.content.pm.ApplicationInfo
import android.content.pm.PackageManager
import android.content.res.Configuration
import android.graphics.Color
import android.media.projection.MediaProjectionManager
import android.net.Uri
import android.os.Build
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.os.Message
import android.os.SystemClock
import android.os.VibrationEffect
import android.os.Vibrator
import android.os.VibratorManager
import android.provider.MediaStore
import android.provider.Settings
import android.view.KeyEvent
import android.view.View
import android.view.ViewGroup
import android.view.WindowInsets
import android.view.WindowInsetsController
import android.view.WindowManager
import android.webkit.JavascriptInterface
import android.webkit.RenderProcessGoneDetail
import android.webkit.ValueCallback
import android.webkit.WebChromeClient
import android.webkit.WebResourceRequest
import android.webkit.WebResourceResponse
import android.webkit.WebSettings
import android.webkit.WebView
import android.webkit.WebViewClient
import android.widget.FrameLayout
import android.widget.Toast
import androidx.activity.ComponentActivity
import androidx.activity.OnBackPressedCallback
import androidx.core.view.WindowCompat
import androidx.core.view.WindowInsetsCompat
import androidx.core.view.WindowInsetsControllerCompat
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.ComposeView
import androidx.compose.ui.platform.ViewCompositionStrategy
import net.siraj.fastcontrol.host.AndroidHostService
import net.siraj.fastcontrol.session.EXTRA_SHARE_CONSUMED
import net.siraj.fastcontrol.session.KeepScreenOnOwner
import net.siraj.fastcontrol.session.ScreenIdentityStore
import net.siraj.fastcontrol.session.ScreenOrigin
import net.siraj.fastcontrol.session.ScreenSessionController
import net.siraj.fastcontrol.session.ShareIntentDeduplicator
import net.siraj.fastcontrol.session.SharedPayload
import net.siraj.fastcontrol.session.decideShareRoute
import net.siraj.fastcontrol.session.extractSharedTextPayload
import net.siraj.fastcontrol.ui.FastControlTheme
import net.siraj.fastcontrol.ui.HostSettingsSheet
import net.siraj.fastcontrol.ui.LiveScreenOverlay
import net.siraj.fastcontrol.ui.QrScannerOverlay
import org.json.JSONArray
import org.json.JSONObject
import java.io.ByteArrayInputStream
import java.io.File
import java.io.FileNotFoundException
import java.lang.ref.WeakReference

/** Tracks the double-back-to-exit confirmation window on the root screen. */
internal class BackExitTracker(
    private val windowMs: Long = DEFAULT_WINDOW_MS,
) {
    companion object {
        const val DEFAULT_WINDOW_MS = 2000L
    }

    private var lastPressMs: Long = Long.MIN_VALUE

    @Synchronized
    fun onRootBackPress(nowMs: Long): Boolean {
        val armed = lastPressMs != Long.MIN_VALUE &&
            nowMs >= lastPressMs &&
            (nowMs - lastPressMs) <= windowMs
        if (armed) {
            lastPressMs = Long.MIN_VALUE
            return true
        }
        lastPressMs = nowMs
        return false
    }

    @Synchronized
    fun reset() {
        lastPressMs = Long.MIN_VALUE
    }
}

class MainActivity : ComponentActivity() {

    companion object {
        const val ASSET_HOST = "appassets.androidplatform.net"
        const val START_URL = "https://$ASSET_HOST/index.html"
        const val ACTION_OPEN_THREAD = "net.siraj.fastcontrol.OPEN_THREAD"
        const val EXTRA_SERVER = "server"
        const val EXTRA_THREAD = "thread"
        const val EXTRA_PROVIDER = "provider"
        internal const val BACK_EXIT_TOAST = "Press Back Again To Exit"
        internal const val HANDLE_BACK_JS =
            "(function(){try{return typeof window.handleAndroidBack==='function'?Boolean(window.handleAndroidBack()):null;}catch(e){return null;}})()"
        private const val REQ_FILES = 1
        private const val REQ_NOTIFY = 2
        private const val REQ_MIC = 3
        private const val REQ_SAVE_IMAGE = 4
        private const val REQ_ATTACHMENTS = 5
        private const val REQ_CAMERA = 6
        private const val REQ_QR_SCAN = 7
        private const val REQ_SCREEN_MIC = 8
        private const val REQ_SCREEN_PASTE_IMAGE = 9
        private const val REQ_HOST_MEDIA_PROJECTION = 10
        private const val BACKGROUND_PAUSE_DELAY_MS = 2_500L
        private const val DISCOVERY_BURST_MS = 20_000L

        internal enum class BackAction {
            HANDLED,
            WEBVIEW_BACK,
            SHOW_EXIT_TOAST,
            EXIT_APP,
        }

        internal fun resolveBackAction(
            jsResult: String?,
            canWebViewGoBack: Boolean,
            tracker: BackExitTracker,
            nowMs: Long,
        ): BackAction {
            val normalized = jsResult?.trim()
            if (normalized == "true") {
                tracker.reset()
                return BackAction.HANDLED
            }
            if ((normalized == null || normalized == "null") && canWebViewGoBack) {
                tracker.reset()
                return BackAction.WEBVIEW_BACK
            }
            return if (tracker.onRootBackPress(nowMs)) {
                BackAction.EXIT_APP
            } else {
                BackAction.SHOW_EXIT_TOAST
            }
        }

        internal fun threadIntentExtras(
            serverId: String,
            threadId: String,
            provider: String?,
        ): Map<String, String> = mapOf(
            EXTRA_SERVER to serverId,
            EXTRA_THREAD to threadId,
            EXTRA_PROVIDER to Providers.normalize(provider),
        )

        internal fun openThreadIntent(
            context: Context,
            serverId: String,
            threadId: String,
            provider: String?,
            dataUri: Uri? = null,
        ): Intent {
            val intent = Intent(context, MainActivity::class.java).setAction(ACTION_OPEN_THREAD)
            for ((k, v) in threadIntentExtras(serverId, threadId, provider)) {
                intent.putExtra(k, v)
            }
            if (dataUri != null) intent.setData(dataUri)
            return intent
        }

        internal fun threadLaunchExtras(
            action: String?,
            serverId: String?,
            threadId: String?,
            provider: String?,
        ): ThreadDeepLink? {
            if (action != ACTION_OPEN_THREAD) return null
            if (serverId.isNullOrEmpty() || threadId.isNullOrEmpty()) return null
            return ThreadDeepLink(
                serverId = serverId,
                threadId = threadId,
                provider = Providers.normalize(provider),
            )
        }

        internal fun describeThreadLaunch(
            action: String?,
            serverId: String?,
            threadId: String?,
            provider: String?,
        ): JSONObject? {
            val link = threadLaunchExtras(action, serverId, threadId, provider) ?: return null
            return JSONObject()
                .put("type", "thread")
                .put("server", link.serverId)
                .put("thread", link.threadId)
                .put("provider", link.provider)
        }

        internal fun buildVoiceSessionState(
            id: String,
            serverId: String,
            address: String,
            thread: String,
            provider: String?,
            draft: String,
        ): JSONObject = JSONObject()
            .put("id", id)
            .put("server", serverId)
            .put("base", address)
            .put("thread", thread)
            .put("provider", Providers.normalize(provider))
            .put("phase", "preparing")
            .put("draft", draft.take(65536))
    }

    private lateinit var rootContainer: FrameLayout
    private lateinit var webContainer: FrameLayout
    private lateinit var webView: WebView
    private lateinit var overlayComposeView: ComposeView
    private lateinit var screenIdentityStore: ScreenIdentityStore
    private lateinit var screenController: ScreenSessionController
    private lateinit var downloads: Downloads
    private lateinit var uploads: ImageUploads
    private lateinit var audioStreams: AudioStreams

    private val discoveryKey = "main-${System.identityHashCode(this)}"
    private var rendererDead = false
    private var webViewCovered = false
    private var lastInsetLeft = 0
    private var lastInsetTop = 0
    private var lastInsetRight = 0
    private var lastInsetBottom = 0
    private val popupCatchers = ArrayList<WebView>()
    private var pendingScreenMicCallback: (() -> Unit)? = null
    private val qrScannerVisible = mutableStateOf(false)
    private val hostSettingsVisible = mutableStateOf(false)

    private val keepScreenOnOwner = KeepScreenOnOwner { keepOn ->
        runOnUiThread {
            if (isDestroyed) return@runOnUiThread
            if (keepOn) {
                window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
            } else {
                window.clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
            }
        }
    }

    private val relayTransport by lazy {
        RelayTransport(applicationContext) { event ->
            evalWeb("window.onRelaySocket && window.onRelaySocket($event)")
        }
    }

    private var fileCallback: ValueCallback<Array<Uri>>? = null
    private var awaitingMic = false
    private var awaitingCamera = false
    @Volatile private var pendingVoice: String? = null
    @Volatile private var launchingVoice: String? = null
    private var voiceCompressed = false

    private val voiceObserver: (String) -> Unit = { json ->
        if (!isDestroyed && UiState.resumed) {
            val type = JSONObject(json).optString("type")
            if (type != "level") {
                launchingVoice = null
                updateVoiceScreenState()
            }
            if (type in setOf("captureState", "transcript", "error", "cancelled")) restoreVoiceSession()
            else evalWeb("window.onVoiceEvent && window.onVoiceEvent($json)")
        }
    }

    private var pendingImage: File? = null
    private var pendingAttachments: String? = null
    private var pendingAppInstall = false
    private var networkMonitor: NetworkMonitor? = null

    private val updateObserver: (String) -> Unit = { state ->
        evalWeb("window.onAppUpdate && window.onAppUpdate($state)")
    }

    private val discoveryObserver: (DiscoveredRelay) -> Unit = { discovery ->
        val payload = jsSafeJson(discovery.toJson().toString())
        evalWeb("window.onRelayDiscovered && window.onRelayDiscovered($payload)")
    }

    private val uploadObserver: (String) -> Unit = { event ->
        evalWeb("window.onImageUpload && window.onImageUpload($event)")
    }

    private fun jsSafeJson(json: String): String =
        json.replace("\u2028", "\\u2028").replace("\u2029", "\\u2029")

    private fun evalWeb(script: String) {
        if (isDestroyed || rendererDead || !::webView.isInitialized) return
        if (Looper.myLooper() == Looper.getMainLooper()) {
            webView.evaluateJavascript(script, null)
        } else {
            mainHandler.post {
                if (!isDestroyed && !rendererDead && ::webView.isInitialized) {
                    webView.evaluateJavascript(script, null)
                }
            }
        }
    }

    @Volatile private var pendingLaunch = ""
    private val backExitTracker = BackExitTracker()
    private val shareDeduplicator = ShareIntentDeduplicator()
    private var exitToast: Toast? = null
    private val mainHandler = Handler(Looper.getMainLooper())
    private val backgroundPauseRunnable = Runnable { relayTransport.pauseAll() }
    private val stopMainDiscoveryRunnable = Runnable { RelayDiscovery.release(discoveryKey) }
    @Volatile private var runningWatchServers: List<String> = emptyList()

    private fun startMainDiscoveryBurst() {
        mainHandler.removeCallbacks(stopMainDiscoveryRunnable)
        RelayDiscovery.acquire(applicationContext, discoveryKey, discoveryObserver)
        mainHandler.postDelayed(stopMainDiscoveryRunnable, DISCOVERY_BURST_MS)
    }

    @SuppressLint("SetJavaScriptEnabled")
    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        if ((applicationInfo.flags and ApplicationInfo.FLAG_DEBUGGABLE) != 0) {
            WebView.setWebContentsDebuggingEnabled(true)
        }

        pendingAttachments = savedInstanceState?.getString("pendingAttachments")
        pendingAppInstall = savedInstanceState?.getBoolean("pendingAppInstall") ?: false
        pendingVoice = savedInstanceState?.getString("pendingVoice")
        awaitingMic = savedInstanceState?.getBoolean("awaitingMic") ?: false
        awaitingCamera = savedInstanceState?.getBoolean("awaitingCamera") ?: false
        voiceCompressed = savedInstanceState?.getBoolean("voiceCompressed") ?: false
        shareDeduplicator.restoreHandledKey(savedInstanceState?.getString("lastHandledShareKey"))

        val bg = getColor(R.color.bg)
        rootContainer = FrameLayout(this).apply { setBackgroundColor(bg) }
        webContainer = FrameLayout(this).apply {
            setBackgroundColor(bg)
            layoutParams = FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.MATCH_PARENT,
            )
        }
        webView = WebView(this).apply {
            setBackgroundColor(bg)
            layoutParams = FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.MATCH_PARENT,
            )
        }
        webContainer.addView(webView)
        rootContainer.addView(webContainer)

        screenIdentityStore = ScreenIdentityStore(applicationContext)
        screenController = ScreenSessionController(
            context = applicationContext,
            identityStore = screenIdentityStore,
            onEmitWebScreenState = { payload ->
                evalWeb("window.onScreenState && window.onScreenState(${jsSafeJson(payload.toString())})")
            },
            onEmitWebVoiceState = { payload ->
                evalWeb("window.onVoiceCallState && window.onVoiceCallState(${jsSafeJson(payload.toString())})")
            },
            onEmitWebPrefs = { payload ->
                evalWeb("window.onScreenPrefs && window.onScreenPrefs(${jsSafeJson(payload.toString())})")
            },
            onKeepScreenOnChanged = { reason, keepOn ->
                keepScreenOnOwner.setHeld(reason, keepOn)
            },
            onDisplayRefreshRateChanged = { highRefresh ->
                runOnUiThread { setHighRefreshRate(highRefresh) }
            },
            onRequestRotate = {
                runOnUiThread { toggleScreenOrientation() }
            },
            onRequestImagePicker = {
                runOnUiThread { launchScreenPasteImagePicker() }
            },
            onRequestMicPermission = { onGranted ->
                runOnUiThread { requestScreenMicPermission(onGranted) }
            },
            onHaptic = {
                triggerLightHaptic()
            },
        )

        overlayComposeView = ComposeView(this).apply {
            layoutParams = FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.MATCH_PARENT,
            )
            setViewCompositionStrategy(ViewCompositionStrategy.DisposeOnViewTreeLifecycleDestroyed)
            setContent {
                FastControlTheme {
                    val screenState by screenController.state.collectAsState()
                    val hostState by AndroidHostService.stateFlow.collectAsState()
                    val showQr by qrScannerVisible
                    val showHostSheet by hostSettingsVisible
                    LaunchedEffect(screenState.visible, showQr) {
                        onLiveScreenVisibilityChanged(screenState.visible, showQr)
                    }
                    LiveScreenOverlay(
                        state = screenState,
                        cursorPacked = screenController.cursorPacked,
                        viewportTransform = screenController.viewportTransform,
                        cursorClickSeq = screenController.cursorClickSeq,
                        callbacks = screenController,
                        onWebViewTransition = { alpha, translationXPx ->
                            applyWebViewTransition(alpha, translationXPx)
                        },
                        modifier = Modifier.fillMaxSize(),
                    )
                    if (showQr) {
                        QrScannerOverlay(
                            onScanned = { raw ->
                                qrScannerVisible.value = false
                                val parsed = QrPairingParser.parsePairingQr(raw)
                                val payload = parsed?.toJson()?.toString()
                                    ?: JSONObject().put("ok", false).put("message", "Could Not Read Pairing QR Code").toString()
                                deliverQrScanResult(payload)
                            },
                            onClose = {
                                qrScannerVisible.value = false
                                deliverQrScanResult(JSONObject().put("ok", false).put("cancelled", true).toString())
                            },
                            modifier = Modifier.fillMaxSize(),
                        )
                    }
                    if (showHostSheet) {
                        HostSettingsSheet(
                            state = hostState,
                            onToggleEnabled = { enabled ->
                                AndroidHostService.setEnabled(applicationContext, enabled)
                            },
                            onStopTurboDaemon = {
                                AndroidHostService.stopTurboDaemon(applicationContext)
                            },
                            onStartTurboWireless = {
                                AndroidHostService.startTurboWireless(applicationContext)
                            },
                            onBeginWirelessPair = {
                                AndroidHostService.beginWirelessPairing(applicationContext)
                                runCatching {
                                    startActivity(Intent(Settings.ACTION_APPLICATION_DEVELOPMENT_SETTINGS))
                                }.onFailure {
                                    runCatching { startActivity(Intent(Settings.ACTION_SETTINGS)) }
                                }
                            },
                            onSubmitWirelessPairCode = { raw ->
                                AndroidHostService.submitWirelessPairCode(applicationContext, raw)
                            },
                            onCancelWirelessPair = {
                                AndroidHostService.cancelWirelessPairing(applicationContext)
                            },
                            onCopyPairingLink = { uri ->
                                getSystemService(ClipboardManager::class.java)
                                    ?.setPrimaryClip(ClipData.newPlainText("FastControl Pairing", uri))
                            },
                            onGenerateCode = {
                                AndroidHostService.generatePairingCode()
                            },
                            onOpenAccessibilitySettings = {
                                runCatching {
                                    startActivity(Intent(Settings.ACTION_ACCESSIBILITY_SETTINGS))
                                }
                            },
                            onRequestScreenCapture = {
                                requestHostMediaProjection()
                            },
                            onClose = {
                                hostSettingsVisible.value = false
                            },
                            modifier = Modifier.fillMaxSize(),
                        )
                    }
                }
            }
        }
        rootContainer.addView(overlayComposeView)
        setContentView(rootContainer)
        setupEdgeToEdge()
        registerBackCallback()

        webView.settings.apply {
            javaScriptEnabled = true
            domStorageEnabled = true
            // Follow the system font size setting, which WebView ignores by default.
            textZoom = (resources.configuration.fontScale * 100).toInt()
            mixedContentMode = WebSettings.MIXED_CONTENT_ALWAYS_ALLOW
            allowFileAccess = false
            allowContentAccess = true
            setSupportMultipleWindows(true)
            javaScriptCanOpenWindowsAutomatically = false
        }
        audioStreams = AudioStreams(applicationContext)
        webView.webViewClient = ShellClient()
        webView.webChromeClient = ShellChrome()
        webView.addJavascriptInterface(Bridge(this), "CodexAndroid")
        AppUpdates.initialize(applicationContext)
        uploads = ImageUploads()
        downloads = Downloads(
            context = applicationContext,
            emit = { event ->
                evalWeb("window.onImageDownload && window.onImageDownload($event)")
            },
            chooseFile = { file, mime, name ->
                runOnUiThread {
                    if (isDestroyed) {
                        file.delete()
                        return@runOnUiThread
                    }
                    if (pendingImage != null) {
                        file.delete()
                        evalWeb("window.onImageDownload && window.onImageDownload({ok:false,message:'Finish Saving The Previous File First'})")
                        return@runOnUiThread
                    }
                    pendingImage = file
                    val save = Intent(Intent.ACTION_CREATE_DOCUMENT)
                        .addCategory(Intent.CATEGORY_OPENABLE)
                        .setType(mime)
                        .putExtra(Intent.EXTRA_TITLE, name)
                    try {
                        startActivityForResult(save, REQ_SAVE_IMAGE)
                    } catch (_: ActivityNotFoundException) {
                        pendingImage = null
                        file.delete()
                        evalWeb("window.onImageDownload && window.onImageDownload({ok:false,message:'No File Picker Is Available'})")
                    }
                }
            },
        )

        AndroidHostService.startIfEnabled(applicationContext)
        if (savedInstanceState == null) {
            ScreenShortcuts.syncDynamicShortcuts(applicationContext)
            val launchedHost = handleHostSettingsIntent(intent)
            val launchedScreen = !launchedHost && handleScreenShortcutIntent(intent)
            if (!launchedHost && !launchedScreen && !handleShareIntent(intent, fromSavedState = false)) {
                pendingLaunch = describeIntent(intent)
            }
            webView.loadUrl(START_URL)
        } else {
            pendingLaunch = savedInstanceState.getString("pendingLaunch", "")
            if (webView.restoreState(savedInstanceState) == null) webView.loadUrl(START_URL)
            val resumeScreenSid = savedInstanceState.getString("screenResumeServerId", "").trim()
            if (resumeScreenSid.isNotEmpty()) {
                screenController.openScreen(serverId = resumeScreenSid)
            }
            handleShareIntent(intent, fromSavedState = true)
        }

        networkMonitor = NetworkMonitor(
            context = applicationContext,
            tag = "MainActivityNet",
            onFastChange = { event ->
                screenController.onFastNetworkChange(event)
            },
            onChange = { event ->
                relayTransport.onNetworkChange()
                if (event.lanChanged && event.online) {
                    startMainDiscoveryBurst()
                    RelayDiscovery.restart(applicationContext)
                }
                val payload = event.toJson().toString()
                evalWeb("var fn = window.onAndroidNetworkChange || window.onNetworkChange; if (fn) fn($payload);")
            },
        )
    }

    override fun onStart() {
        super.onStart()
        mainHandler.removeCallbacks(backgroundPauseRunnable)
        networkMonitor?.start()
        startMainDiscoveryBurst()
    }

    override fun onStop() {
        mainHandler.removeCallbacks(stopMainDiscoveryRunnable)
        RelayDiscovery.release(discoveryKey)
        networkMonitor?.stop()
        if (!isChangingConfigurations) {
            screenController.onHostStopped()
            mainHandler.removeCallbacks(backgroundPauseRunnable)
            mainHandler.postDelayed(backgroundPauseRunnable, BACKGROUND_PAUSE_DELAY_MS)
        }
        super.onStop()
    }

    override fun onSaveInstanceState(outState: Bundle) {
        super.onSaveInstanceState(outState)
        if (!rendererDead && ::webView.isInitialized) {
            webView.saveState(outState)
        }
        outState.putString("pendingLaunch", pendingLaunch)
        outState.putString("pendingAttachments", pendingAttachments)
        outState.putBoolean("pendingAppInstall", pendingAppInstall)
        outState.putString("pendingVoice", pendingVoice)
        outState.putBoolean("awaitingMic", awaitingMic)
        outState.putBoolean("awaitingCamera", awaitingCamera)
        outState.putBoolean("voiceCompressed", voiceCompressed)
        outState.putString("screenResumeServerId", screenController.activeScreenServerIdForRestore().orEmpty())
        outState.putString("lastHandledShareKey", shareDeduplicator.currentHandledKey())
    }

    override fun onNewIntent(intent: Intent) {
        super.onNewIntent(intent)
        setIntent(intent)
        resetBackExit()
        if (handleHostSettingsIntent(intent)) {
            return
        }
        if (handleScreenShortcutIntent(intent)) {
            return
        }
        if (handleShareIntent(intent, fromSavedState = false)) {
            return
        }
        val launch = describeIntent(intent)
        if (launch.isNotEmpty()) {
            screenController.closeScreen(capturePoster = false)
            pendingLaunch = launch
            evalWeb("window.onAndroidIntent && window.onAndroidIntent()")
        }
    }

    override fun onResume() {
        super.onResume()
        mainHandler.removeCallbacks(backgroundPauseRunnable)
        UiState.resumed = true
        resetBackExit()
        AppUpdates.observer = updateObserver
        if (!rendererDead) {
            webView.onResume()
            webView.evaluateJavascript("window.onAndroidForeground && window.onAndroidForeground()", null)
        }
        VoiceCaptureService.observer = voiceObserver
        ImageUploads.observer = uploadObserver
        screenController.onHostResumed()
        AndroidHostService.refresh(applicationContext)
        evalWeb("window.restoreAttachmentUploads && window.restoreAttachmentUploads()")
        launchPendingVoice()
        updateVoiceScreenState()
        restoreVoiceSession()
        evalWeb("window.restoreAppUpdates && window.restoreAppUpdates()")
        replayDiscoveries()
        AppUpdates.installReturned()
        if (pendingAppInstall) {
            pendingAppInstall = false
            if (packageManager.canRequestPackageInstalls()) requestAppInstall()
            else AppUpdates.installBlocked("Allow Updates From fastcontrol In Android Settings, Then Tap Install")
        }
    }

    override fun onPause() {
        UiState.resumed = false
        if (AppUpdates.observer === updateObserver) AppUpdates.observer = null
        if (!rendererDead) {
            webView.evaluateJavascript("window.onAndroidBackground && window.onAndroidBackground()", null)
            webView.evaluateJavascript("window.pauseChatAudio && window.pauseChatAudio()", null)
        }
        if (!isChangingConfigurations && Store.notificationsEnabled(this)) {
            val activeIds = runningWatchServers
            if (activeIds.isNotEmpty()) {
                try {
                    startForegroundService(RelayWatchService.watchIntent(this, activeIds))
                } catch (_: Exception) {
                }
            }
        }
        if (VoiceCaptureService.observer === voiceObserver) VoiceCaptureService.observer = null
        if (ImageUploads.observer === uploadObserver) ImageUploads.observer = null
        updateVoiceScreenState()
        if (!rendererDead) {
            webView.onPause()
        }
        super.onPause()
    }

    override fun onDestroy() {
        resetBackExit()
        mainHandler.removeCallbacks(backgroundPauseRunnable)
        mainHandler.removeCallbacks(stopMainDiscoveryRunnable)
        RelayDiscovery.release(discoveryKey)
        networkMonitor?.stop()
        networkMonitor = null
        if (AppUpdates.observer === updateObserver) AppUpdates.observer = null
        if (VoiceCaptureService.observer === voiceObserver) VoiceCaptureService.observer = null
        if (ImageUploads.observer === uploadObserver) ImageUploads.observer = null
        pendingScreenMicCallback = null
        fileCallback?.onReceiveValue(null)
        fileCallback = null
        pendingImage?.delete()
        pendingImage = null
        for (catcher in popupCatchers.toList()) {
            runCatching { catcher.destroy() }
        }
        popupCatchers.clear()
        downloads.cancelAll()
        screenController.release()
        keepScreenOnOwner.clearAll()
        relayTransport.dispose()
        if (!rendererDead && ::webView.isInitialized) {
            runCatching { webView.stopLoading() }
            runCatching { webView.removeJavascriptInterface("CodexAndroid") }
            runCatching { webView.webViewClient = WebViewClient() }
            runCatching { webView.webChromeClient = null }
            runCatching { webContainer.removeView(webView) }
            runCatching { webView.destroy() }
        }
        super.onDestroy()
    }

    override fun dispatchKeyEvent(event: KeyEvent): Boolean {
        if (::screenController.isInitialized && screenController.onHardwareKeyEvent(event)) {
            return true
        }
        return super.dispatchKeyEvent(event)
    }

    // ---- Live Screen Transitions, Scroll Preservation, Refresh Rate, And System Bars ----

    private fun setStickyImmersive(enabled: Boolean) {
        if (isDestroyed) return
        val controller = WindowCompat.getInsetsController(window, window.decorView)
        if (enabled) {
            controller.systemBarsBehavior =
                WindowInsetsControllerCompat.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE
            controller.hide(WindowInsetsCompat.Type.systemBars())
        } else {
            controller.show(WindowInsetsCompat.Type.systemBars())
        }
    }

    override fun onWindowFocusChanged(hasFocus: Boolean) {
        super.onWindowFocusChanged(hasFocus)
        if (hasFocus && webViewCovered) {
            setStickyImmersive(true)
            applySystemBarAppearance(darkCanvas = true)
        }
    }

    private fun onLiveScreenVisibilityChanged(visible: Boolean, qrOpen: Boolean = false) {
        if (isDestroyed) return
        webViewCovered = visible
        if (visible) {
            // Prevent the hidden WebView from keeping or stealing IME focus while Live Screen is open.
            webView.clearFocus()
            webContainer.descendantFocusability = ViewGroup.FOCUS_BLOCK_DESCENDANTS
            // Pin WebView pixel size BEFORE hiding system bars so immersive bar transitions
            // cannot resize the WebView or shift scroll position.
            val w = webView.width
            val h = webView.height
            if (w > 0 && h > 0) {
                val lp = webView.layoutParams
                if (lp.width != w || lp.height != h) {
                    lp.width = w
                    lp.height = h
                    webView.layoutParams = lp
                }
            }
            applySystemBarAppearance(darkCanvas = true)
            setStickyImmersive(true)
        } else {
            webContainer.descendantFocusability = ViewGroup.FOCUS_AFTER_DESCENDANTS
            // Restore system bars and appearance BEFORE unpinning WebView so insets settle cleanly.
            setStickyImmersive(false)
            applySystemBarAppearance(darkCanvas = qrOpen || isNight())
            if (requestedOrientation != ActivityInfo.SCREEN_ORIENTATION_UNSPECIFIED) {
                requestedOrientation = ActivityInfo.SCREEN_ORIENTATION_UNSPECIFIED
            }
            webContainer.setPadding(lastInsetLeft, lastInsetTop, lastInsetRight, lastInsetBottom)
            val lp = webView.layoutParams
            if (lp.width != ViewGroup.LayoutParams.MATCH_PARENT ||
                lp.height != ViewGroup.LayoutParams.MATCH_PARENT
            ) {
                lp.width = ViewGroup.LayoutParams.MATCH_PARENT
                lp.height = ViewGroup.LayoutParams.MATCH_PARENT
                webView.layoutParams = lp
            }
            rootContainer.requestApplyInsets()
        }
    }

    private fun applyWebViewTransition(alpha: Float, translationXPx: Float) {
        if (isDestroyed || rendererDead || !::webView.isInitialized) return
        val clamped = alpha.coerceIn(0.0f, 1.0f)
        val wantVis = if (clamped <= 0.01f) View.INVISIBLE else View.VISIBLE
        if (webView.visibility != wantVis) {
            webView.visibility = wantVis
        }
        webView.alpha = clamped
        webView.translationX = translationXPx
    }

    private fun setHighRefreshRate(enabled: Boolean) {
        if (isDestroyed) return
        val attrs = window.attributes
        var targetModeId = 0
        var targetRefresh = 0f
        if (enabled) {
            val activeDisplay = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
                display
            } else {
                @Suppress("DEPRECATION")
                windowManager.defaultDisplay
            }
            val currentMode = activeDisplay?.mode
            val bestMode = activeDisplay?.supportedModes
                ?.filter {
                    currentMode == null ||
                        (it.physicalWidth == currentMode.physicalWidth &&
                            it.physicalHeight == currentMode.physicalHeight)
                }
                ?.maxByOrNull { it.refreshRate }
            if (bestMode != null) {
                targetModeId = bestMode.modeId
                targetRefresh = bestMode.refreshRate
            } else {
                targetRefresh = 120f
            }
        }
        if (attrs.preferredDisplayModeId != targetModeId || attrs.preferredRefreshRate != targetRefresh) {
            attrs.preferredDisplayModeId = targetModeId
            attrs.preferredRefreshRate = targetRefresh
            window.attributes = attrs
        }
    }

    private fun toggleScreenOrientation() {
        val isLandscape = resources.configuration.orientation == Configuration.ORIENTATION_LANDSCAPE
        requestedOrientation = if (isLandscape) {
            ActivityInfo.SCREEN_ORIENTATION_PORTRAIT
        } else {
            ActivityInfo.SCREEN_ORIENTATION_SENSOR_LANDSCAPE
        }
    }

    private fun handleShareIntent(intent: Intent?, fromSavedState: Boolean = false): Boolean {
        intent ?: return false
        val action = intent.action
        if (action != Intent.ACTION_SEND &&
            action != Intent.ACTION_SEND_MULTIPLE &&
            action != Intent.ACTION_PROCESS_TEXT
        ) {
            return false
        }

        val payload = extractSharedPayload(intent) ?: return false
        val dedupKey = buildShareDedupKey(action, intent.type, payload)
        val launchedFromHistory = (intent.flags and Intent.FLAG_ACTIVITY_LAUNCHED_FROM_HISTORY) != 0
        val alreadyConsumed = intent.getBooleanExtra(EXTRA_SHARE_CONSUMED, false)
        if (!shareDeduplicator.tryClaim(
                dedupKey = dedupKey,
                launchedFromHistory = launchedFromHistory,
                alreadyMarkedConsumed = alreadyConsumed,
                fromSavedState = fromSavedState,
                nowMs = SystemClock.elapsedRealtime(),
            )
        ) {
            // Returning true prevents a re-delivered share intent from falling through into
            // WebView launch routing or tearing down an active Live Screen session.
            return true
        }
        intent.putExtra(EXTRA_SHARE_CONSUMED, true)

        val route = decideShareRoute(
            liveScreenActive = screenController.isScreenSessionActive(),
            activeScreenServerId = screenController.activeScreenServerId(),
            payload = payload,
        )

        when (payload) {
            is SharedPayload.Text -> {
                if (route.copyToPhoneClipboard) {
                    screenController.copyTextToPhoneClipboard(payload.text)
                }
                screenController.sendClipboardText(
                    serverId = route.targetServerId,
                    text = payload.text,
                    paste = payload.autoPaste,
                    showInOverlayNotice = route.stayInLiveScreen,
                ) { _, msg ->
                    if (!route.stayInLiveScreen) {
                        Toast.makeText(this, msg, Toast.LENGTH_SHORT).show()
                    }
                }
            }
            is SharedPayload.Images -> {
                screenController.sendClipboardImageUris(
                    serverId = route.targetServerId,
                    uris = payload.uriStrings.mapNotNull { runCatching { Uri.parse(it) }.getOrNull() },
                    paste = true,
                ) { _, msg ->
                    if (!route.stayInLiveScreen) {
                        Toast.makeText(this, msg, Toast.LENGTH_SHORT).show()
                    }
                }
            }
        }
        return true
    }

    private fun extractSharedPayload(intent: Intent): SharedPayload? {
        val action = intent.action
        val cleanMime = intent.type?.substringBefore(';')?.trim()?.lowercase().orEmpty()
        val imageUris = extractSharedImageUris(intent, cleanMime)
        if (imageUris.isNotEmpty() && cleanMime.startsWith("image/")) {
            return SharedPayload.Images(imageUris.map { it.toString() })
        }

        val clipTexts = ArrayList<CharSequence>()
        val clip = intent.clipData
        if (clip != null) {
            for (i in 0 until clip.itemCount) {
                val item = clip.getItemAt(i)
                val direct = item.text
                if (!direct.isNullOrEmpty()) {
                    clipTexts.add(direct)
                } else if (item.uri == null || !isImageShareUri(item.uri, cleanMime)) {
                    runCatching { item.coerceToText(this) }
                        .getOrNull()
                        ?.takeIf { it.isNotEmpty() }
                        ?.let { clipTexts.add(it) }
                }
            }
        }

        val textPayload = extractSharedTextPayload(
            action = action,
            mimeType = intent.type,
            extraText = intent.getCharSequenceExtra(Intent.EXTRA_TEXT),
            extraTextList = intent.getCharSequenceArrayListExtra(Intent.EXTRA_TEXT),
            processText = intent.getCharSequenceExtra(Intent.EXTRA_PROCESS_TEXT),
            clipTexts = clipTexts,
        )
        if (textPayload != null) {
            return textPayload
        }
        if (imageUris.isNotEmpty()) {
            return SharedPayload.Images(imageUris.map { it.toString() })
        }
        return null
    }

    private fun extractSharedImageUris(intent: Intent, cleanMime: String): List<Uri> {
        val out = LinkedHashSet<Uri>()
        when (intent.action) {
            Intent.ACTION_SEND -> {
                val streamUri = if (Build.VERSION.SDK_INT >= 33) {
                    intent.getParcelableExtra(Intent.EXTRA_STREAM, Uri::class.java)
                } else {
                    @Suppress("DEPRECATION")
                    intent.getParcelableExtra(Intent.EXTRA_STREAM)
                }
                if (streamUri != null && isImageShareUri(streamUri, cleanMime)) {
                    out.add(streamUri)
                }
            }
            Intent.ACTION_SEND_MULTIPLE -> {
                val streams = if (Build.VERSION.SDK_INT >= 33) {
                    intent.getParcelableArrayListExtra(Intent.EXTRA_STREAM, Uri::class.java)
                } else {
                    @Suppress("DEPRECATION")
                    intent.getParcelableArrayListExtra(Intent.EXTRA_STREAM)
                }
                streams?.forEach { uri ->
                    if (isImageShareUri(uri, cleanMime)) {
                        out.add(uri)
                    }
                }
            }
        }
        if (out.isEmpty()) {
            val clip = intent.clipData
            if (clip != null) {
                for (i in 0 until clip.itemCount) {
                    val uri = clip.getItemAt(i).uri ?: continue
                    if (isImageShareUri(uri, cleanMime)) {
                        out.add(uri)
                    }
                }
            }
        }
        return out.toList()
    }

    private fun isImageShareUri(uri: Uri, cleanMime: String): Boolean {
        if (cleanMime.startsWith("image/")) return true
        return runCatching {
            contentResolver.getType(uri)?.startsWith("image/", ignoreCase = true) == true
        }.getOrDefault(false)
    }

    private fun buildShareDedupKey(action: String?, mimeType: String?, payload: SharedPayload): String = when (payload) {
        is SharedPayload.Text -> "$action|${mimeType.orEmpty()}|T|${payload.autoPaste}|${payload.text}"
        is SharedPayload.Images -> "$action|${mimeType.orEmpty()}|I|${payload.uriStrings.joinToString(",")}"
    }

    private fun requestScreenMicPermission(onGranted: () -> Unit) {
        if (checkSelfPermission(Manifest.permission.RECORD_AUDIO) == PackageManager.PERMISSION_GRANTED) {
            onGranted()
            return
        }
        pendingScreenMicCallback = onGranted
        requestPermissions(arrayOf(Manifest.permission.RECORD_AUDIO), REQ_SCREEN_MIC)
    }

    private fun launchScreenPasteImagePicker() {
        val picker = if (Build.VERSION.SDK_INT >= 33) {
            Intent(MediaStore.ACTION_PICK_IMAGES).apply {
                type = "image/*"
                addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION)
            }
        } else {
            Intent(Intent.ACTION_OPEN_DOCUMENT).apply {
                addCategory(Intent.CATEGORY_OPENABLE)
                type = "image/*"
                addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION)
            }
        }
        try {
            startActivityForResult(picker, REQ_SCREEN_PASTE_IMAGE)
        } catch (_: ActivityNotFoundException) {
            Toast.makeText(this, "No Image Picker Is Available", Toast.LENGTH_SHORT).show()
        }
    }

    private fun triggerLightHaptic() {
        val v = if (Build.VERSION.SDK_INT >= 31) {
            getSystemService(VibratorManager::class.java)?.defaultVibrator
        } else {
            @Suppress("DEPRECATION")
            getSystemService(Vibrator::class.java)
        }
        runCatching {
            v?.vibrate(VibrationEffect.createOneShot(12L, VibrationEffect.DEFAULT_AMPLITUDE))
        }
    }

    private fun replayDiscoveries() {
        if (isDestroyed) return
        for (discovery in RelayDiscovery.snapshotForSavedServers(this)) {
            val payload = jsSafeJson(discovery.toJson().toString())
            evalWeb("window.onRelayDiscovered && window.onRelayDiscovered($payload)")
        }
    }

    private fun updateVoiceScreenState() {
        if (isDestroyed) return
        val recording = UiState.resumed && VoiceCaptureService.isRecording
        keepScreenOnOwner.setHeld("voice_chat", recording)
    }

    private fun restoreVoiceSession() {
        if (!isDestroyed && UiState.resumed) {
            evalWeb("window.restoreVoiceSession && window.restoreVoiceSession()")
        }
    }

    private fun voiceSnapshot(): String {
        val snapshot = VoiceCaptureService.snapshot(this)
        return if (snapshot != "{}") snapshot else pendingVoice ?: launchingVoice ?: "{}"
    }

    private fun launchPendingVoice() {
        if (!UiState.resumed || awaitingMic || checkSelfPermission(Manifest.permission.RECORD_AUDIO) != PackageManager.PERMISSION_GRANTED) return
        val json = pendingVoice ?: return
        pendingVoice = null
        launchingVoice = json
        try {
            startForegroundService(
                Intent(this, VoiceCaptureService::class.java)
                    .setAction(VoiceCaptureService.START)
                    .putExtra("session", json)
                    .putExtra("compressed", voiceCompressed),
            )
        } catch (_: Exception) {
            launchingVoice = null
            VoiceCaptureService.failStart(this, JSONObject(json), "Return To fastcontrol To Start Recording")
        }
    }

    private fun handleHostSettingsIntent(intent: Intent?): Boolean {
        val data = intent?.data ?: return false
        if (intent.action == Intent.ACTION_VIEW &&
            data.scheme == "fastcontrol" &&
            data.host == "host"
        ) {
            AndroidHostService.refresh(applicationContext)
            hostSettingsVisible.value = true
            return true
        }
        return false
    }

    private fun requestHostMediaProjection() {
        val mgr = getSystemService(MediaProjectionManager::class.java) ?: return
        try {
            startActivityForResult(mgr.createScreenCaptureIntent(), REQ_HOST_MEDIA_PROJECTION)
        } catch (_: ActivityNotFoundException) {
            Toast.makeText(this, "Screen Capture Permission Is Unavailable", Toast.LENGTH_SHORT).show()
        }
    }

    /** Turns a launch intent into the JSON string handed to the page by consumeLaunchIntent. */
    private fun handleScreenShortcutIntent(intent: Intent?): Boolean {
        intent ?: return false
        val serverId = when {
            intent.action == ScreenShortcuts.ACTION_OPEN_SCREEN ->
                intent.getStringExtra(ScreenShortcuts.EXTRA_SERVER)?.trim()?.ifBlank { null }
            intent.action == Intent.ACTION_VIEW &&
                intent.data?.scheme == "fastcontrol" &&
                intent.data?.host == "screen" ->
                intent.data?.getQueryParameter("server")?.trim()?.ifBlank { null }
            else -> return false
        }
        ScreenShortcuts.reportUsed(applicationContext, serverId)
        ScreenShortcuts.syncDynamicShortcuts(applicationContext, serverId)
        screenController.openScreen(
            serverId = serverId,
            origin = ScreenOrigin(view = "home", label = "Back To Home"),
        )
        return true
    }

    private fun describeIntent(intent: Intent?): String {
        intent ?: return ""
        val threadJson = describeThreadLaunch(
            action = intent.action,
            serverId = intent.getStringExtra(EXTRA_SERVER),
            threadId = intent.getStringExtra(EXTRA_THREAD),
            provider = intent.getStringExtra(EXTRA_PROVIDER),
        )
        if (threadJson != null) return threadJson.toString()
        val data = intent.data
        if (intent.action == Intent.ACTION_VIEW && data != null &&
            data.scheme == "fastcontrol" && data.host == "pair"
        ) {
            val url = data.getQueryParameter("url") ?: return ""
            return JSONObject()
                .put("type", "pair")
                .put("url", url)
                .put("token", data.getQueryParameter("t") ?: "")
                .put("pin", data.getQueryParameter("pin") ?: "")
                .put("name", data.getQueryParameter("name") ?: "")
                .put("alts", runCatching { JSONArray(data.getQueryParameter("alts") ?: "[]") }.getOrDefault(JSONArray()))
                .toString()
        }
        return ""
    }

    // Insets and system bars

    private fun isNight() =
        (resources.configuration.uiMode and Configuration.UI_MODE_NIGHT_MASK) ==
            Configuration.UI_MODE_NIGHT_YES

    @Suppress("DEPRECATION")
    private fun applySystemBarAppearance(darkCanvas: Boolean) {
        val lightBars = !darkCanvas
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            val mask = WindowInsetsController.APPEARANCE_LIGHT_STATUS_BARS or
                WindowInsetsController.APPEARANCE_LIGHT_NAVIGATION_BARS
            window.insetsController?.setSystemBarsAppearance(if (lightBars) mask else 0, mask)
        } else {
            var flags = View.SYSTEM_UI_FLAG_LAYOUT_STABLE or
                View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN or
                View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION
            if (lightBars) {
                flags = flags or View.SYSTEM_UI_FLAG_LIGHT_STATUS_BAR or
                    View.SYSTEM_UI_FLAG_LIGHT_NAVIGATION_BAR
            }
            window.decorView.systemUiVisibility = flags
        }
    }

    @Suppress("DEPRECATION")
    private fun setupEdgeToEdge() {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            window.setDecorFitsSystemWindows(false)
        }
        applySystemBarAppearance(darkCanvas = isNight())
        if (Build.VERSION.SDK_INT < 35) {
            window.statusBarColor = Color.TRANSPARENT
            window.navigationBarColor = Color.TRANSPARENT
        }
        webContainer.setOnApplyWindowInsetsListener { v, insets ->
            if (!webViewCovered) {
                if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
                    val i = insets.getInsets(
                        WindowInsets.Type.systemBars() or WindowInsets.Type.ime() or
                            WindowInsets.Type.displayCutout(),
                    )
                    lastInsetLeft = i.left
                    lastInsetTop = i.top
                    lastInsetRight = i.right
                    lastInsetBottom = i.bottom
                } else {
                    lastInsetLeft = insets.systemWindowInsetLeft
                    lastInsetTop = insets.systemWindowInsetTop
                    lastInsetRight = insets.systemWindowInsetRight
                    lastInsetBottom = insets.systemWindowInsetBottom
                }
                v.setPadding(lastInsetLeft, lastInsetTop, lastInsetRight, lastInsetBottom)
            }
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) WindowInsets.CONSUMED
            else insets
        }
        webView.setOnApplyWindowInsetsListener { _, insets ->
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) WindowInsets.CONSUMED
            else insets.consumeSystemWindowInsets()
        }
        rootContainer.requestApplyInsets()
    }

    // Back navigation: Live Screen -> WebView -> Double-Back Exit Toast.

    private fun resetBackExit() {
        backExitTracker.reset()
        exitToast?.cancel()
        exitToast = null
    }

    private fun handleBackPress() {
        if (isDestroyed) return
        if (hostSettingsVisible.value) {
            resetBackExit()
            hostSettingsVisible.value = false
            return
        }
        if (::screenController.isInitialized && screenController.isScreenVisible()) {
            resetBackExit()
            screenController.onBack()
            return
        }
        if (rendererDead) {
            moveTaskToBack(true)
            return
        }
        webView.evaluateJavascript(HANDLE_BACK_JS) { raw ->
            if (isDestroyed) return@evaluateJavascript
            when (resolveBackAction(raw, webView.canGoBack(), backExitTracker, SystemClock.elapsedRealtime())) {
                BackAction.HANDLED -> {
                    exitToast?.cancel()
                    exitToast = null
                }
                BackAction.WEBVIEW_BACK -> {
                    exitToast?.cancel()
                    exitToast = null
                    webView.goBack()
                }
                BackAction.SHOW_EXIT_TOAST -> {
                    exitToast?.cancel()
                    exitToast = Toast.makeText(this, BACK_EXIT_TOAST, Toast.LENGTH_SHORT).also { it.show() }
                }
                BackAction.EXIT_APP -> {
                    exitToast?.cancel()
                    exitToast = null
                    moveTaskToBack(true)
                }
            }
        }
    }

    /**
     * Registers root WebView back handling on ComponentActivity's OnBackPressedDispatcher so
     * Compose PredictiveBackHandler inside LiveScreenOverlay layers cleanly on top when visible.
     */
    private fun registerBackCallback() {
        onBackPressedDispatcher.addCallback(
            this,
            object : OnBackPressedCallback(true) {
                override fun handleOnBackPressed() {
                    handleBackPress()
                }
            },
        )
    }

    // External links

    private fun requestAppInstall() {
        if (!UiState.resumed || AppUpdates.voiceBusy()) {
            AppUpdates.installBlocked("Finish Voice Recording Or Transcription Before Installing")
            return
        }
        val install = AppUpdates.installIntent() ?: return
        if (!packageManager.canRequestPackageInstalls()) {
            pendingAppInstall = true
            AppUpdates.installBlocked("Allow Updates From fastcontrol In Android Settings")
            try {
                startActivity(Intent(Settings.ACTION_MANAGE_UNKNOWN_APP_SOURCES, Uri.parse("package:$packageName")))
            } catch (_: ActivityNotFoundException) {
                pendingAppInstall = false
                AppUpdates.installReturned()
                AppUpdates.installBlocked("Open Android Settings To Allow Updates From fastcontrol")
            }
            return
        }
        try {
            startActivity(install)
        } catch (_: ActivityNotFoundException) {
            AppUpdates.installReturned()
            AppUpdates.installBlocked("Installer Unavailable. Download The APK From GitHub")
        }
    }

    private fun openExternal(uri: Uri) {
        try {
            startActivity(Intent(Intent.ACTION_VIEW, uri).addCategory(Intent.CATEGORY_BROWSABLE))
        } catch (_: ActivityNotFoundException) {
        }
    }

    private inner class ShellClient : WebViewClient() {
        override fun onPageFinished(view: WebView, url: String) {
            if (!isDestroyed && UiState.resumed) {
                view.evaluateJavascript(
                    "window.finishVoiceRestore && window.finishVoiceRestore(); window.restoreAttachmentUploads && window.restoreAttachmentUploads(); window.restoreAppUpdates && window.restoreAppUpdates()",
                    null,
                )
                replayDiscoveries()
            }
        }

        override fun shouldInterceptRequest(
            view: WebView,
            request: WebResourceRequest,
        ): WebResourceResponse? {
            val url = request.url
            if (url.host != ASSET_HOST) return relayTransport.intercept(request)
            if (url.scheme == "https" && url.path == "/relay-audio") return audioStreams.serve(request)
            return serveAsset(url.path ?: "/")
        }

        override fun onRenderProcessGone(view: WebView, detail: RenderProcessGoneDetail): Boolean {
            android.util.Log.w("fastcontrol", "renderer gone, crashed=${detail.didCrash()}")
            rendererDead = true
            runCatching { webContainer.removeView(view) }
            runCatching { view.destroy() }
            if (!isDestroyed) {
                recreate()
            }
            return true
        }

        override fun shouldOverrideUrlLoading(view: WebView, request: WebResourceRequest): Boolean {
            val url = request.url
            if (url.host == ASSET_HOST) return false
            openExternal(url)
            return true
        }
    }

    private fun serveAsset(rawPath: String): WebResourceResponse {
        var path = rawPath.trimStart('/')
        if (path.isEmpty() || path.endsWith("/")) path += "index.html"
        val mime = mimeFor(path)
        val encoding = if (mime.startsWith("text/") || mime.endsWith("json") ||
            mime.endsWith("javascript") || mime.endsWith("+xml")
        ) "utf-8" else null
        val headers = mapOf("Cache-Control" to "no-cache")
        return try {
            if (path.contains("..")) throw FileNotFoundException(path)
            val stream = assets.open("web/$path")
            WebResourceResponse(mime, encoding, 200, "OK", headers, stream)
        } catch (_: Exception) {
            WebResourceResponse(
                "text/plain",
                "utf-8",
                404,
                "Not Found",
                headers,
                ByteArrayInputStream(ByteArray(0)),
            )
        }
    }

    private fun mimeFor(path: String): String = when (path.substringAfterLast('.', "").lowercase()) {
        "html", "htm" -> "text/html"
        "js", "mjs" -> "text/javascript"
        "css" -> "text/css"
        "json" -> "application/json"
        "webmanifest" -> "application/manifest+json"
        "svg" -> "image/svg+xml"
        "png" -> "image/png"
        "jpg", "jpeg" -> "image/jpeg"
        "webp" -> "image/webp"
        "gif" -> "image/gif"
        "ico" -> "image/x-icon"
        "woff2" -> "font/woff2"
        "woff" -> "font/woff"
        "txt" -> "text/plain"
        else -> "application/octet-stream"
    }

    private inner class ShellChrome : WebChromeClient() {
        override fun onShowFileChooser(
            view: WebView,
            callback: ValueCallback<Array<Uri>>,
            params: FileChooserParams,
        ): Boolean {
            fileCallback?.onReceiveValue(null)
            fileCallback = callback
            val type = params.acceptTypes?.firstOrNull { it.isNotBlank() } ?: "image/*"
            val pick = Intent(Intent.ACTION_GET_CONTENT).apply {
                addCategory(Intent.CATEGORY_OPENABLE)
                setType(type)
                putExtra(
                    Intent.EXTRA_ALLOW_MULTIPLE,
                    params.mode == FileChooserParams.MODE_OPEN_MULTIPLE,
                )
            }
            return try {
                startActivityForResult(Intent.createChooser(pick, null), REQ_FILES)
                true
            } catch (_: ActivityNotFoundException) {
                fileCallback = null
                false
            }
        }

        override fun onCreateWindow(
            view: WebView,
            isDialog: Boolean,
            isUserGesture: Boolean,
            resultMsg: Message,
        ): Boolean {
            val href = view.hitTestResult.extra
            if (href != null && (href.startsWith("http://") || href.startsWith("https://"))) {
                openExternal(Uri.parse(href))
                return false
            }
            val catcher = WebView(applicationContext)
            popupCatchers.add(catcher)
            catcher.webViewClient = object : WebViewClient() {
                override fun shouldOverrideUrlLoading(v: WebView, r: WebResourceRequest): Boolean {
                    openExternal(r.url)
                    popupCatchers.remove(v)
                    runCatching { v.destroy() }
                    return true
                }
            }
            (resultMsg.obj as WebView.WebViewTransport).webView = catcher
            resultMsg.sendToTarget()
            return true
        }
    }

    @Deprecated("Deprecated in Java")
    override fun onActivityResult(requestCode: Int, resultCode: Int, data: Intent?) {
        if (requestCode == REQ_HOST_MEDIA_PROJECTION) {
            if (resultCode == RESULT_OK && data != null) {
                AndroidHostService.storeMediaProjectionGrant(applicationContext, resultCode, data)
            }
            return
        }
        if (requestCode == REQ_SCREEN_PASTE_IMAGE) {
            val uri = if (resultCode == RESULT_OK) data?.data else null
            if (uri != null) {
                screenController.sendClipboardImageUri(null, uri, paste = true)
            }
            return
        }
        if (requestCode == REQ_QR_SCAN) {
            val payload = when {
                resultCode == RESULT_OK -> data?.getStringExtra(QrScannerActivity.EXTRA_PAIRING_JSON)
                    ?: JSONObject().put("ok", false).put("message", "Could Not Read Pairing QR Code").toString()
                !data?.getStringExtra(QrScannerActivity.EXTRA_ERROR_MESSAGE).isNullOrBlank() ->
                    JSONObject().put("ok", false).put("message", data?.getStringExtra(QrScannerActivity.EXTRA_ERROR_MESSAGE)).toString()
                else -> JSONObject().put("ok", false).put("cancelled", true).toString()
            }
            deliverQrScanResult(payload)
            return
        }
        if (requestCode == REQ_ATTACHMENTS) {
            val saved = pendingAttachments
            pendingAttachments = null
            if (saved != null) {
                val request = JSONObject(saved)
                val uris = ArrayList<Uri>()
                if (resultCode == RESULT_OK && data != null) {
                    data.clipData?.let { clip -> for (i in 0 until minOf(clip.itemCount, 12)) uris += clip.getItemAt(i).uri }
                    if (uris.isEmpty()) data.data?.let { uris += it }
                }
                val server = Store.servers(this).find { it.id == request.optString("server") }
                uploads.selected(applicationContext, request.getString("id"), uris, server, request.getString("base"), data?.flags ?: 0)
            }
            return
        }
        if (requestCode == REQ_SAVE_IMAGE) {
            val file = pendingImage
            pendingImage = null
            if (file != null) {
                Thread({
                    try {
                        if (resultCode == RESULT_OK && data?.data != null) {
                            (contentResolver.openOutputStream(data.data!!) ?: error("Could Not Save File")).use { out ->
                                file.inputStream().use { it.copyTo(out) }
                            }
                            evalWeb("window.onImageDownload && window.onImageDownload({ok:true,message:'File Saved'})")
                        }
                    } catch (_: Exception) {
                        evalWeb("window.onImageDownload && window.onImageDownload({ok:false,message:'Could Not Save File'})")
                    } finally {
                        file.delete()
                    }
                }, "SaveImage").start()
            }
            return
        }
        if (requestCode != REQ_FILES) {
            super.onActivityResult(requestCode, resultCode, data)
            return
        }
        val cb = fileCallback ?: return
        fileCallback = null
        if (resultCode != RESULT_OK || data == null) {
            cb.onReceiveValue(null)
            return
        }
        val uris = ArrayList<Uri>()
        data.clipData?.let { clip -> for (i in 0 until clip.itemCount) uris += clip.getItemAt(i).uri }
        if (uris.isEmpty()) data.data?.let { uris += it }
        cb.onReceiveValue(if (uris.isEmpty()) null else uris.toTypedArray())
    }

    @Deprecated("Deprecated in Java")
    override fun onRequestPermissionsResult(
        requestCode: Int,
        permissions: Array<String>,
        grantResults: IntArray,
    ) {
        super.onRequestPermissionsResult(requestCode, permissions, grantResults)
        if (requestCode == REQ_SCREEN_MIC) {
            val cb = pendingScreenMicCallback
            pendingScreenMicCallback = null
            if (checkSelfPermission(Manifest.permission.RECORD_AUDIO) == PackageManager.PERMISSION_GRANTED) {
                cb?.invoke()
            } else {
                Toast.makeText(this, "Microphone Permission Is Required", Toast.LENGTH_SHORT).show()
            }
            return
        }
        if (requestCode == REQ_MIC) {
            val wanted = awaitingMic
            awaitingMic = false
            if (!wanted) return
            if (checkSelfPermission(Manifest.permission.RECORD_AUDIO) == PackageManager.PERMISSION_GRANTED) launchPendingVoice()
            else {
                pendingVoice?.let { VoiceCaptureService.failStart(this, JSONObject(it), "Microphone Permission Is Required") }
                pendingVoice = null
            }
            return
        }
        if (requestCode == REQ_CAMERA) {
            val wanted = awaitingCamera
            awaitingCamera = false
            if (!wanted) return
            if (checkSelfPermission(Manifest.permission.CAMERA) == PackageManager.PERMISSION_GRANTED) {
                launchQrScanner()
            } else {
                deliverQrScanResult(
                    JSONObject()
                        .put("ok", false)
                        .put("message", "Allow Camera Access To Scan Pairing QR Codes")
                        .toString(),
                )
            }
        }
    }

    private fun launchQrScanner() {
        if (isDestroyed) return
        if (checkSelfPermission(Manifest.permission.CAMERA) != PackageManager.PERMISSION_GRANTED) {
            awaitingCamera = true
            requestPermissions(arrayOf(Manifest.permission.CAMERA), REQ_CAMERA)
            return
        }
        qrScannerVisible.value = true
    }

    private fun deliverQrScanResult(json: String) {
        evalWeb("window.onQrScanResult && window.onQrScanResult(${jsSafeJson(json)})")
    }

    private fun applyNotifications(on: Boolean) {
        if (on) {
            if (Build.VERSION.SDK_INT >= 33 &&
                checkSelfPermission(Manifest.permission.POST_NOTIFICATIONS) !=
                PackageManager.PERMISSION_GRANTED
            ) {
                requestPermissions(arrayOf(Manifest.permission.POST_NOTIFICATIONS), REQ_NOTIFY)
            }
            if (!UiState.resumed && runningWatchServers.isNotEmpty()) {
                try {
                    startForegroundService(RelayWatchService.watchIntent(this, runningWatchServers))
                } catch (_: Exception) {
                }
            }
        } else {
            stopService(Intent(this, RelayWatchService::class.java))
        }
    }

    private fun openAttachments(requestId: String, serverId: String, base: String, photos: Boolean) = runOnUiThread {
        if (pendingAttachments != null) return@runOnUiThread
        pendingAttachments = JSONObject().put("id", requestId).put("server", serverId).put("base", base).toString()
        try {
            val picker = if (photos && Build.VERSION.SDK_INT >= 33) {
                Intent(MediaStore.ACTION_PICK_IMAGES).apply {
                    type = "image/*"
                    putExtra(MediaStore.EXTRA_PICK_IMAGES_MAX, 12)
                    addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION)
                }
            } else {
                Intent(Intent.ACTION_OPEN_DOCUMENT).apply {
                    addCategory(Intent.CATEGORY_OPENABLE)
                    type = if (photos) "image/*" else "*/*"
                    putExtra(Intent.EXTRA_ALLOW_MULTIPLE, true)
                    addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION or Intent.FLAG_GRANT_PERSISTABLE_URI_PERMISSION)
                }
            }
            startActivityForResult(picker, REQ_ATTACHMENTS)
        } catch (_: ActivityNotFoundException) {
            pendingAttachments = null
            evalWeb("window.onImageUpload && window.onImageUpload(${JSONObject().put("batch", requestId).put("type", "selectionComplete")})")
        }
    }

    private fun startVoiceRequest(
        id: String,
        serverId: String,
        base: String,
        thread: String,
        provider: String,
        compressed: Boolean,
        draft: String,
    ) = runOnUiThread {
        val existing = try { JSONObject(voiceSnapshot()) } catch (_: Exception) { JSONObject() }
        if (existing.optString("id").isNotEmpty()) {
            if (Store.servers(this).none { it.id == existing.optString("server") }) {
                VoiceCaptureService.cancel(existing.getString("id"))
                VoiceCaptureService.acknowledge(this, existing.getString("id"))
            } else if (existing.optString("phase") == "cancelled") {
                VoiceCaptureService.acknowledge(this, existing.getString("id"))
            } else {
                restoreVoiceSession()
                return@runOnUiThread
            }
        }
        val server = Store.servers(this).find { it.id == serverId }
        val address = base.ifEmpty { server?.url ?: "" }.trimEnd('/')
        val state = buildVoiceSessionState(id, serverId, address, thread, provider, draft)
        if (server == null || address !in server.urls.map { it.trimEnd('/') }) {
            VoiceCaptureService.failStart(this, state, "Reconnect To This Computer And Try Again")
            return@runOnUiThread
        }
        if (!UiState.resumed) {
            VoiceCaptureService.failStart(this, state, "Return To fastcontrol To Start Recording")
            return@runOnUiThread
        }
        pendingVoice = state.toString()
        voiceCompressed = compressed
        if (checkSelfPermission(Manifest.permission.RECORD_AUDIO) == PackageManager.PERMISSION_GRANTED) {
            launchPendingVoice()
        } else {
            awaitingMic = true
            val permissions = mutableListOf(Manifest.permission.RECORD_AUDIO)
            if (Build.VERSION.SDK_INT >= 33 &&
                checkSelfPermission(Manifest.permission.POST_NOTIFICATIONS) != PackageManager.PERMISSION_GRANTED
            ) {
                permissions.add(Manifest.permission.POST_NOTIFICATIONS)
            }
            requestPermissions(permissions.toTypedArray(), REQ_MIC)
        }
    }

    /**
     * Exposed to the page as window.CodexAndroid.
     * Non-inner class holding only a WeakReference to MainActivity so WebView never pins destroyed Activities.
     */
    private class Bridge(activity: MainActivity) {
        private val activityRef = WeakReference(activity)
        private val appContext = activity.applicationContext

        private inline fun withActivity(block: (MainActivity) -> Unit) {
            val act = activityRef.get() ?: return
            if (act.isDestroyed) return
            block(act)
        }

        @JavascriptInterface fun audioStreamVersion(): Int = 1

        @JavascriptInterface fun screenVersion(): Int = 1

        @JavascriptInterface
        fun openScreen(json: String) = withActivity { act ->
            val obj = runCatching { JSONObject(json) }.getOrNull() ?: JSONObject()
            val serverId = obj.optString("server").ifBlank { null }
            val preferredBase = obj.optString("base").ifBlank { null }
            val originObj = obj.optJSONObject("origin")
            val origin = ScreenOrigin(
                view = originObj?.optString("view", "home").orEmpty().ifBlank { "home" },
                label = originObj?.optString("label", "Back").orEmpty().ifBlank { "Back" },
            )
            val quality = if (obj.has("quality")) obj.optInt("quality") else null
            val targetFps = if (obj.has("targetFps")) obj.optInt("targetFps") else null
            val codec = obj.optString("codec").ifBlank { null }
            act.runOnUiThread {
                if (!act.isDestroyed) {
                    ScreenShortcuts.syncDynamicShortcuts(appContext, serverId)
                    ScreenShortcuts.reportUsed(appContext, serverId)
                    act.screenController.openScreen(
                        serverId = serverId,
                        origin = origin,
                        preferredBaseUrl = preferredBase,
                        qualityPreset = quality,
                        targetFps = targetFps,
                        codec = codec,
                    )
                }
            }
        }

        @JavascriptInterface
        fun canPinScreenShortcut(): Boolean = ScreenShortcuts.canPin(appContext)

        @JavascriptInterface
        fun pinScreenShortcut(serverId: String?): Boolean = ScreenShortcuts.requestPin(appContext, serverId)

        @JavascriptInterface
        fun closeScreen() = withActivity { act ->
            act.runOnUiThread {
                if (!act.isDestroyed) act.screenController.closeScreen(capturePoster = true)
            }
        }

        @JavascriptInterface
        fun getScreenState(): String =
            activityRef.get()?.takeIf { !it.isDestroyed }?.screenController?.getScreenStateJson()
                ?: JSONObject().put("v", 1).put("covered", false).put("phase", "idle").toString()

        @JavascriptInterface
        fun getScreenPrefs(): String =
            activityRef.get()?.takeIf { !it.isDestroyed }?.screenController?.getScreenPrefsJson()
                ?: ScreenIdentityStore(appContext).loadClientPrefs().toJson().toString()

        @JavascriptInterface
        fun setScreenPrefs(json: String) = withActivity { act ->
            act.screenController.setScreenPrefsJson(json)
        }

        @JavascriptInterface
        fun startVoiceCall(server: String) = withActivity { act ->
            act.runOnUiThread {
                if (!act.isDestroyed) act.screenController.startVoiceCallForServer(server.ifBlank { null })
            }
        }

        @JavascriptInterface
        fun endVoiceCall() = withActivity { act ->
            act.runOnUiThread {
                if (!act.isDestroyed) act.screenController.endVoiceCall()
            }
        }

        @JavascriptInterface
        fun startMacDictation(server: String) = withActivity { act ->
            act.runOnUiThread {
                if (!act.isDestroyed) act.screenController.startMacDictationForServer(server.ifBlank { null })
            }
        }

        @JavascriptInterface
        fun finishMacDictation() = withActivity { act ->
            act.runOnUiThread {
                if (!act.isDestroyed) act.screenController.finishMacDictation()
            }
        }

        @JavascriptInterface
        fun downloadFile(serverId: String, base: String, path: String) = withActivity { act ->
            val server = Store.servers(appContext).firstOrNull {
                it.id == serverId && base.trimEnd('/') in it.urls.map { u -> u.trimEnd('/') }
            } ?: return@withActivity
            val url = base.trimEnd('/') + "/file?path=" + java.net.URLEncoder.encode(path, "UTF-8")
            act.downloads.download(url, server.token, path.replace('\\', '/').substringAfterLast('/'), server)
        }

        @JavascriptInterface
        fun downloadRemoteFile(url: String, name: String) = withActivity { act ->
            if (Uri.parse(url).scheme in setOf("https", "http")) act.downloads.download(url, fileName = name)
        }

        @JavascriptInterface
        fun prepareRelayPairing(url: String, token: String, pin: String): Boolean =
            activityRef.get()?.takeIf { !it.isDestroyed }?.relayTransport?.preparePairing(url, token, pin) ?: false

        @JavascriptInterface
        fun clearRelayPairing() = withActivity { it.relayTransport.clearPairing() }

        @JavascriptInterface
        fun openRelaySocket(id: String, server: String, base: String) = withActivity {
            it.relayTransport.open(id, server, base)
        }

        @JavascriptInterface
        fun sendRelaySocket(id: String, text: String) = withActivity { it.relayTransport.send(id, text) }

        @JavascriptInterface
        fun closeRelaySocket(id: String) = withActivity { it.relayTransport.close(id) }

        @JavascriptInterface
        fun getServers(): String = Store.serversJson(appContext)

        @JavascriptInterface
        fun getDiscoveredRelays(): String = RelayDiscovery.snapshotJson(appContext)

        @JavascriptInterface
        fun downloadImage(serverId: String, base: String, path: String) = withActivity { act ->
            val server = Store.servers(appContext).firstOrNull {
                it.id == serverId && base.trimEnd('/') in it.urls.map { u -> u.trimEnd('/') }
            } ?: return@withActivity
            val url = base.trimEnd('/') + "/image?path=" + java.net.URLEncoder.encode(path, "UTF-8")
            act.downloads.download(url, server.token, server = server)
        }

        @JavascriptInterface
        fun downloadRemoteImage(url: String) = withActivity { act ->
            if (Uri.parse(url).scheme == "https") act.downloads.download(url)
        }

        @JavascriptInterface
        fun getAttachmentEvents(): String = ImageUploads.events()

        @JavascriptInterface
        fun acknowledgeAttachments(batch: String) = ImageUploads.acknowledge(batch)

        @JavascriptInterface
        fun pickAttachments(requestId: String, serverId: String, base: String) = withActivity {
            it.openAttachments(requestId, serverId, base, false)
        }

        @JavascriptInterface
        fun pickPhotos(requestId: String, serverId: String, base: String) = withActivity {
            it.openAttachments(requestId, serverId, base, true)
        }

        @JavascriptInterface
        fun getVoiceSession(): String =
            activityRef.get()?.takeIf { !it.isDestroyed }?.voiceSnapshot() ?: VoiceCaptureService.snapshot(appContext)

        @JavascriptInterface
        fun acknowledgeVoice(id: String) = withActivity { act ->
            act.runOnUiThread { VoiceCaptureService.acknowledge(appContext, id) }
        }

        @JavascriptInterface
        fun updateVoiceDraft(id: String, text: String) = withActivity { act ->
            act.runOnUiThread { VoiceCaptureService.updateDraft(id, text) }
        }

        @JavascriptInterface
        fun retryVoiceSession(id: String, serverId: String, base: String) = withActivity { act ->
            act.runOnUiThread {
                val state = try { JSONObject(act.voiceSnapshot()) } catch (_: Exception) { return@runOnUiThread }
                val server = Store.servers(appContext).find { it.id == serverId } ?: return@runOnUiThread
                if (!UiState.resumed || state.optString("id") != id || state.optString("server") != serverId ||
                    state.optString("phase") != "error" || !state.optBoolean("retryable") ||
                    base.trimEnd('/') !in server.urls.map { it.trimEnd('/') }
                ) return@runOnUiThread
                state.put("base", base.trimEnd('/'))
                try {
                    act.startForegroundService(
                        Intent(act, VoiceCaptureService::class.java)
                            .setAction(VoiceCaptureService.RETRY)
                            .putExtra("session", state.toString()),
                    )
                } catch (_: Exception) {
                    VoiceCaptureService.failStart(appContext, state, "Could Not Retry. Your Recording Is Saved")
                }
            }
        }

        @JavascriptInterface
        fun startVoice(requestId: String) = withActivity {
            it.startVoiceRequest(requestId, UiState.activeServer, "", UiState.activeThread, UiState.activeProvider, false, "")
        }

        @JavascriptInterface
        fun startVoiceCompressed(requestId: String) = withActivity {
            it.startVoiceRequest(requestId, UiState.activeServer, "", UiState.activeThread, UiState.activeProvider, true, "")
        }

        @JavascriptInterface
        fun startVoiceSession(
            id: String,
            server: String,
            base: String,
            thread: String,
            provider: String,
            compressed: Boolean,
            draft: String,
        ) = withActivity {
            it.startVoiceRequest(id, server, base, thread, provider, compressed, draft)
        }

        @JavascriptInterface
        fun stopVoice(serverId: String, base: String) = withActivity { act ->
            stopVoiceSession(JSONObject(act.voiceSnapshot()).optString("id"), serverId, base)
        }

        @JavascriptInterface
        fun stopVoiceSession(id: String, serverId: String, base: String) = withActivity { act ->
            val server = Store.servers(appContext).find {
                it.id == serverId && base.trimEnd('/') in it.urls.map { u -> u.trimEnd('/') }
            } ?: return@withActivity
            act.runOnUiThread { VoiceCaptureService.finish(id, server, base) }
        }

        @JavascriptInterface
        fun cancelVoice() = withActivity { act ->
            cancelVoiceSession(JSONObject(act.voiceSnapshot()).optString("id"))
        }

        @JavascriptInterface
        fun cancelVoiceSession(id: String) = withActivity { act ->
            act.runOnUiThread {
                if (JSONObject(act.pendingVoice ?: "{}").optString("id") == id) {
                    act.awaitingMic = false
                    act.pendingVoice = null
                }
                if (JSONObject(act.launchingVoice ?: "{}").optString("id") == id) {
                    act.launchingVoice = null
                }
                VoiceCaptureService.discardSaved(appContext, id)
                VoiceCaptureService.cancel(id)
            }
        }

        @JavascriptInterface
        fun setServers(json: String) {
            Store.setServersJson(appContext, json)
            val validIds = Store.servers(appContext).map { it.id }.toSet()
            activityRef.get()?.takeIf { !it.isDestroyed }?.let { act ->
                act.screenIdentityStore.pruneRemovedServers(validIds)
                act.runOnUiThread {
                    ScreenShortcuts.syncDynamicShortcuts(appContext)
                    RelayDiscovery.rematchSavedServers(appContext)
                    RelayWatchService.reloadIfRunning()
                }
            }
        }

        @JavascriptInterface
        fun setNotifications(on: Boolean) {
            Store.setNotificationsEnabled(appContext, on)
            withActivity { act -> act.runOnUiThread { act.applyNotifications(on) } }
        }

        @JavascriptInterface
        fun notificationsEnabled(): Boolean = Store.notificationsEnabled(appContext)

        @JavascriptInterface
        fun getNotificationPrefs(): String = Store.getNotificationPrefsJson(appContext)

        @JavascriptInterface
        fun setNotificationPrefs(json: String?) {
            Store.setNotificationPrefsJson(appContext, json)
        }

        @JavascriptInterface
        fun setRunningServers(json: String?) = withActivity { act ->
            val ids = try {
                val arr = JSONArray(json ?: "[]")
                (0 until arr.length()).mapNotNull { arr.optString(it).trim().takeIf(String::isNotEmpty) }.distinct()
            } catch (_: Exception) {
                emptyList()
            }
            act.runningWatchServers = ids
            act.runOnUiThread {
                if (RelayWatchService.isRunning) {
                    RelayWatchService.updateWatchedServers(ids)
                }
            }
        }

        @JavascriptInterface
        fun setActiveThread(serverId: String, threadId: String, provider: String) {
            val normalizedProvider = if (serverId.isNotEmpty() && threadId.isNotEmpty()) {
                Providers.normalize(provider)
            } else if (provider.isBlank()) {
                ""
            } else {
                Providers.normalize(provider)
            }
            UiState.activeProvider = normalizedProvider
            UiState.activeServer = serverId
            UiState.activeThread = threadId
            if (serverId.isNotEmpty() && threadId.isNotEmpty()) {
                RelayWatchService.cancelThreadNotification(appContext, serverId, threadId, normalizedProvider)
            }
        }

        @JavascriptInterface
        fun vibrate(ms: Int) {
            val v = if (Build.VERSION.SDK_INT >= 31) {
                appContext.getSystemService(VibratorManager::class.java)?.defaultVibrator
            } else {
                @Suppress("DEPRECATION")
                appContext.getSystemService(Vibrator::class.java)
            }
            v?.vibrate(
                VibrationEffect.createOneShot(ms.coerceIn(1, 5000).toLong(), VibrationEffect.DEFAULT_AMPLITUDE),
            )
        }

        @JavascriptInterface
        fun share(text: String) = withActivity { act ->
            val send = Intent(Intent.ACTION_SEND).setType("text/plain").putExtra(Intent.EXTRA_TEXT, text)
            act.runOnUiThread { act.startActivity(Intent.createChooser(send, null)) }
        }

        @JavascriptInterface
        fun copy(text: String) = withActivity { act ->
            act.runOnUiThread {
                appContext.getSystemService(ClipboardManager::class.java)
                    ?.setPrimaryClip(ClipData.newPlainText("fastcontrol", text))
            }
        }

        @JavascriptInterface
        fun consumeLaunchIntent(): String {
            val act = activityRef.get() ?: return ""
            synchronized(act) {
                val out = act.pendingLaunch
                act.pendingLaunch = ""
                return out
            }
        }

        @JavascriptInterface
        fun appUpdateState(): String = AppUpdates.snapshot

        @JavascriptInterface
        fun checkAppUpdates(manual: Boolean) = withActivity { act ->
            act.runOnUiThread { AppUpdates.checkForUpdates(manual) }
        }

        @JavascriptInterface
        fun downloadAppUpdate() = withActivity { act ->
            act.runOnUiThread { AppUpdates.download() }
        }

        @JavascriptInterface
        fun installAppUpdate() = withActivity { act ->
            act.runOnUiThread { act.requestAppInstall() }
        }

        @JavascriptInterface
        fun deferAppUpdate() = withActivity { act ->
            act.runOnUiThread {
                act.pendingAppInstall = false
                AppUpdates.later()
            }
        }

        @JavascriptInterface
        fun appVersion(): String =
            appContext.packageManager.getPackageInfo(appContext.packageName, 0).versionName ?: ""

        @JavascriptInterface
        fun scanPairingQr() = withActivity { act ->
            act.runOnUiThread { act.launchQrScanner() }
        }

        @JavascriptInterface
        fun openAndroidHostSettings() = withActivity { act ->
            act.runOnUiThread {
                AndroidHostService.refresh(appContext)
                act.hostSettingsVisible.value = true
            }
        }

        @JavascriptInterface
        fun setAndroidHostEnabled(enabled: Boolean) {
            AndroidHostService.setEnabled(appContext, enabled)
        }

        @JavascriptInterface
        fun getAndroidHostState(): String {
            val s = AndroidHostService.stateFlow.value
            return JSONObject()
                .put("enabled", s.enabled)
                .put("running", s.running)
                .put("streaming", s.streaming)
                .put("turboAvailable", s.turboAvailable)
                .put("activeMode", s.activeMode)
                .put("screenOff", s.screenOff)
                .put("accessibilityEnabled", s.accessibilityEnabled)
                .put("hasMediaProjectionGrant", s.hasMediaProjectionGrant)
                .put("hostName", s.hostName)
                .put("httpPort", s.httpPort)
                .put("udpPort", s.udpPort)
                .put("primaryUrl", s.primaryUrl)
                .put("pairingUri", s.pairingUri)
                .put("pairingCode", s.pairingCodeFormatted)
                .put("peerName", s.peerName)
                .put("pairedDeviceCount", s.pairedDeviceCount)
                .put("lastError", s.lastError)
                .toString()
        }

        @JavascriptInterface
        fun generateAndroidHostPairCode(): String {
            val offer = AndroidHostService.generatePairingCode()
            return if (offer != null) {
                JSONObject()
                    .put("ok", true)
                    .put("code", offer.code)
                    .put("formatted", offer.formatted)
                    .put("expiresInSec", offer.expiresInSec)
                    .toString()
            } else {
                JSONObject().put("ok", false).toString()
            }
        }
    }
}
