package net.siraj.fastcontrol.host.shell

import android.os.Build
import android.os.Handler
import android.os.Looper
import android.os.Process
import android.os.SystemClock
import net.siraj.fastcontrol.bridge.ScreenHostNative
import java.io.BufferedInputStream
import java.io.BufferedOutputStream
import java.io.BufferedReader
import java.io.File
import java.io.IOException
import java.io.InputStreamReader
import java.net.InetAddress
import java.net.InetSocketAddress
import java.net.ServerSocket
import java.net.Socket
import java.util.concurrent.Executors
import java.util.concurrent.RejectedExecutionException
import java.util.concurrent.Semaphore
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicReference
import java.util.concurrent.locks.ReentrantLock
import kotlin.concurrent.withLock
import kotlin.system.exitProcess

/**
 * On-device UID-2000 (`shell`) privileged daemon launched via `app_process` directly
 * from the installed FastControl APK DEX.
 *
 * Transport: Loopback-only TCP (`127.0.0.1:47919`, `SO_REUSEADDR`, `TCP_NODELAY`),
 * avoiding Android 11-16 SELinux `untrusted_app -> shell` UNIX socket `connectto`
 * denials while locking access with loopback-only bind + 256-bit constant-time
 * shared secret authentication in `C2S_HELLO`.
 *
 * Modes:
 * - Default (daemon): binds `127.0.0.1:<port>`, authenticates peers via 32-byte
 *   shared secret, and serves zero-popup 120 fps H.264/HEVC capture, 48 kHz PCM16
 *   audio, `InputManager` injection, physical screen-off power control, and
 *   background `ClipboardManager` sync.
 * - `--probe`: connects as probe client (`HELLO_FLAG_PROBE_ONLY`) and prints
 *   non-secret health and capability metadata.
 * - `--stop`: connects with the shared secret and sends `C2S_SHUTDOWN`.
 * - `--self-test`: read-only reflection & encoder check without starting a socket.
 */
object ShellHostMain {
    private const val AUTH_TIMEOUT_MS = 2_000
    private const val CONNECT_TIMEOUT_MS = 2_000
    private const val KEYGUARD_POLL_MS = 1_500L
    private const val SCREEN_OFF_KEEP_AWAKE_MS = 25_000L
    private const val MAX_CONCURRENT_HANDSHAKES = 4
    private const val AUTH_FAIL_BACKOFF_MS = 150L
    // Tight 128 KiB loopback TCP buffers prevent multi-frame FIFO bufferbloat under Wi-Fi stalls.
    private const val SEND_BUFFER_BYTES = 128 * 1024
    private const val RECV_BUFFER_BYTES = 128 * 1024

    private data class CliOptions(
        val port: Int = ShellProtocol.DEFAULT_PORT,
        val secretFile: String = ShellProtocol.DEFAULT_SECRET_FILE,
        val secretStdin: Boolean = false,
        val appPackage: String = ShellProtocol.DEFAULT_APP_PACKAGE,
        val probe: Boolean = false,
        val stop: Boolean = false,
        val selfTest: Boolean = false,
        val secretBroadcast: Boolean = false,
    )

    @JvmStatic
    fun main(args: Array<String>) {
        var exitCode = 0
        try {
            val opts = parseArgs(args)
            ShellEnvironment.initProcess()
            exitCode = when {
                opts.selfTest -> runSelfTest(opts)
                opts.probe -> runProbeClient(opts)
                opts.stop -> runStopClient(opts)
                else -> runDaemon(opts)
            }
        } catch (t: Throwable) {
            ShellLog.e("Fatal error in ShellHostMain", t)
            exitCode = 1
        }
        exitProcess(exitCode)
    }

    private fun parseArgs(args: Array<String>): CliOptions {
        var port = ShellProtocol.DEFAULT_PORT
        var secretFile = ShellProtocol.DEFAULT_SECRET_FILE
        var secretStdin = false
        var appPackage = ShellProtocol.DEFAULT_APP_PACKAGE
        var probe = false
        var stop = false
        var selfTest = false
        var secretBroadcast = false

        var i = 0
        while (i < args.size) {
            when (args[i]) {
                "--port" -> {
                    if (i + 1 < args.size) {
                        val parsed = args[++i].toIntOrNull()
                        if (parsed != null && parsed in 1024..65535) {
                            port = parsed
                        }
                    }
                }
                "--socket" -> {
                    // Accepted and ignored for CLI backward compatibility.
                    if (i + 1 < args.size) i++
                }
                "--secret-file" -> {
                    if (i + 1 < args.size) secretFile = args[++i]
                }
                "--secret-stdin" -> secretStdin = true
                "--pkg" -> {
                    if (i + 1 < args.size) appPackage = args[++i]
                }
                "--probe" -> probe = true
                "--stop" -> stop = true
                "--self-test" -> selfTest = true
                "--secret-broadcast" -> secretBroadcast = true
            }
            i++
        }
        return CliOptions(port, secretFile, secretStdin, appPackage, probe, stop, selfTest, secretBroadcast)
    }

    private fun loadSecret(opts: CliOptions): ByteArray {
        val rawHex = if (opts.secretStdin) {
            BufferedReader(InputStreamReader(System.`in`)).readLine() ?: ""
        } else {
            val f = File(opts.secretFile)
            if (!f.isFile || !f.canRead()) {
                throw IOException("Secret file missing or unreadable: ${opts.secretFile}")
            }
            f.readText()
        }
        return ShellProtocol.hexToSecret(rawHex)
            ?: throw IllegalArgumentException("Invalid 32-byte hex secret")
    }

    private fun probeCapabilities(inputController: ShellInputController?): Int {
        var caps = 0
        if (ShellDisplayControl.hasDisplayManagerVirtualDisplay()) caps = caps or ShellProtocol.CAP_VIDEO_DISPLAY_MANAGER
        if (ShellDisplayControl.hasSurfaceControlDisplay()) caps = caps or ShellProtocol.CAP_VIDEO_SURFACE_CONTROL
        if (ShellVideoEncoder.hasHardwareEncoder(ShellVideoEncoder.MIME_HEVC)) caps = caps or ShellProtocol.CAP_VIDEO_HEVC
        if (ShellVideoEncoder.hasHardwareEncoder(ShellVideoEncoder.MIME_AVC)) caps = caps or ShellProtocol.CAP_VIDEO_H264
        if (inputController?.hasInputCapability() == true) caps = caps or ShellProtocol.CAP_INPUT_INJECT
        if (ShellDisplayControl.hasScreenPowerOffCapability()) caps = caps or ShellProtocol.CAP_SCREEN_POWER_OFF
        if (inputController?.hasClipboardCapability() == true) caps = caps or ShellProtocol.CAP_CLIPBOARD
        if (ShellAudioCapturer.supportsPlaybackPolicy()) caps = caps or ShellProtocol.CAP_AUDIO_PLAYBACK
        if (ShellAudioCapturer.supportsRemoteSubmix()) caps = caps or ShellProtocol.CAP_AUDIO_REMOTE_SUBMIX
        if (ScreenHostNative.ensureLoadedForShell()) caps = caps or ShellProtocol.CAP_INPROCESS_UDP
        return caps
    }

    private fun runSelfTest(opts: CliOptions): Int {
        val input = ShellInputController({}, {}, { _, _ -> })
        val caps = probeCapabilities(input)
        val disp = ShellDisplayControl.snapshotDisplayMsg(0)
        val appUid = ShellEnvironment.resolvePackageUid(opts.appPackage)
        val avcEnc = ShellVideoEncoder.findBestEncoderName(ShellVideoEncoder.MIME_AVC) ?: "none"
        val hevcEnc = ShellVideoEncoder.findBestEncoderName(ShellVideoEncoder.MIME_HEVC) ?: "none"
        println(
            "SELF_TEST_OK api=${Build.VERSION.SDK_INT} model=${Build.MODEL} " +
                "uid=${Process.myUid()} app_uid=$appUid port=${opts.port} " +
                "display=${disp.displayWidth}x${disp.displayHeight}@${disp.maxRefreshHz}Hz " +
                "rot=${disp.rotation} dpi=${disp.densityDpi} " +
                "screen_on=${if (disp.screenIsOn) 1 else 0} locked=${if (disp.locked) 1 else 0} " +
                "caps=0x${caps.toString(16)} avc=$avcEnc hevc=$hevcEnc",
        )
        return 0
    }

    private fun loopbackAddress(): InetAddress = InetAddress.getByAddress(byteArrayOf(127, 0, 0, 1))

    private fun openLoopbackClientSocket(port: Int): Socket {
        val sock = Socket()
        sock.tcpNoDelay = true
        sock.connect(InetSocketAddress(loopbackAddress(), port), CONNECT_TIMEOUT_MS)
        sock.soTimeout = AUTH_TIMEOUT_MS
        return sock
    }

    private fun runProbeClient(opts: CliOptions): Int {
        val secret = loadSecret(opts)
        val sock = try {
            openLoopbackClientSocket(opts.port)
        } catch (t: Throwable) {
            System.err.println("PROBE_FAIL ${t.javaClass.simpleName}: ${t.message}")
            return 1
        }
        try {
            val out = BufferedOutputStream(sock.getOutputStream(), 4096)
            val input = BufferedInputStream(sock.getInputStream(), 4096)
            ShellProtocol.writeFrame(
                out,
                ShellProtocol.C2S_HELLO,
                ShellProtocol.encodeHello(
                    clientVersion = ShellProtocol.PROTOCOL_VERSION,
                    flags = ShellProtocol.HELLO_FLAG_PROBE_ONLY,
                    secret = secret,
                ),
            )
            val reply = ShellProtocol.readFrame(input)
                ?: throw IOException("Daemon closed connection during probe")
            if (reply.msgType == ShellProtocol.S2C_ERROR) {
                val err = ShellProtocol.decodeError(reply.payload)
                System.err.println("PROBE_ERROR code=${err.code} msg=${err.message}")
                return 2
            }
            if (reply.msgType != ShellProtocol.S2C_HELLO_ACK) {
                System.err.println("PROBE_ERROR unexpected msgType=0x${reply.msgType.toString(16)}")
                return 2
            }
            val ack = ShellProtocol.decodeHelloAck(reply.payload)
            println(
                "PROBE_OK ver=${ack.daemonVersion} api=${ack.apiLevel} model=${ack.deviceName} " +
                    "port=${opts.port} display=${ack.displayWidth}x${ack.displayHeight}@${ack.maxRefreshHz}Hz " +
                    "rot=${ack.rotation} screen_on=${if (ack.screenIsOn) 1 else 0} " +
                    "screen_off=${if (ack.physicalScreenOff) 1 else 0} locked=${if (ack.locked) 1 else 0} " +
                    "caps=0x${ack.capabilities.toString(16)}",
            )
            return 0
        } catch (t: Throwable) {
            System.err.println("PROBE_FAIL ${t.javaClass.simpleName}: ${t.message}")
            return 1
        } finally {
            runCatching { sock.close() }
        }
    }

    private fun runStopClient(opts: CliOptions): Int {
        val secret = loadSecret(opts)
        val sock = try {
            openLoopbackClientSocket(opts.port)
        } catch (t: Throwable) {
            System.err.println("STOP_FAIL ${t.javaClass.simpleName}: ${t.message}")
            return 1
        }
        try {
            val out = BufferedOutputStream(sock.getOutputStream(), 4096)
            val input = BufferedInputStream(sock.getInputStream(), 4096)
            ShellProtocol.writeFrame(
                out,
                ShellProtocol.C2S_HELLO,
                ShellProtocol.encodeHello(secret = secret),
            )
            val reply = ShellProtocol.readFrame(input) ?: return 1
            if (reply.msgType != ShellProtocol.S2C_HELLO_ACK) return 2
            ShellProtocol.writeFrame(out, ShellProtocol.C2S_SHUTDOWN)
            println("STOP_OK")
            return 0
        } catch (t: Throwable) {
            System.err.println("STOP_FAIL ${t.javaClass.simpleName}: ${t.message}")
            return 1
        } finally {
            runCatching { sock.close() }
        }
    }

    private fun runDaemon(opts: CliOptions): Int {
        val daemonSecret = loadSecret(opts)
        if (opts.secretBroadcast) {
            broadcastSecretFileIfRequested(opts)
        }
        val shuttingDown = AtomicBoolean(false)
        val activeSession = AtomicReference<ClientSession?>(null)
        val serverSocketRef = AtomicReference<ServerSocket?>(null)
        val handshakeSlots = Semaphore(MAX_CONCURRENT_HANDSHAKES)
        val cleanedUp = AtomicBoolean(false)

        fun cleanupOnce() {
            if (!cleanedUp.compareAndSet(false, true)) return
            // Restore physical display power FIRST before any blocking thread joins so a fast SIGKILL cannot leave the screen dark.
            ShellDisplayControl.restorePhysicalDisplayPowerIfNeeded()
            activeSession.getAndSet(null)?.close()
            ShellDisplayControl.restorePhysicalDisplayPowerIfNeeded()
            runCatching { serverSocketRef.getAndSet(null)?.close() }
        }

        fun triggerShutdown() {
            if (!shuttingDown.compareAndSet(false, true)) return
            ShellLog.i("Shutting down FastControl shell daemon")
            // Main Looper has quitAllowed=false on Android, so clean up and exit explicitly on a helper thread.
            Thread({
                cleanupOnce()
                exitProcess(0)
            }, "fc-shell-exit").start()
        }

        Runtime.getRuntime().addShutdownHook(
            Thread({
                shuttingDown.set(true)
                cleanupOnce()
            }, "fc-shell-shutdown"),
        )

        val loopbackAddr = loopbackAddress()
        val serverSocket = ServerSocket().apply {
            reuseAddress = true
            bind(InetSocketAddress(loopbackAddr, opts.port), 8)
        }
        serverSocketRef.set(serverSocket)

        val appUid = ShellEnvironment.resolvePackageUid(opts.appPackage)
        ShellLog.i(
            "Listening on ${ShellProtocol.LOOPBACK_HOST}:${opts.port} uid=${Process.myUid()} " +
                "api=${Build.VERSION.SDK_INT} model=${Build.MODEL} appUid=$appUid",
        )

        val acceptThread = Thread({
            try {
                while (!shuttingDown.get()) {
                    val client = try {
                        serverSocket.accept()
                    } catch (e: IOException) {
                        if (shuttingDown.get()) break
                        ShellLog.w("accept() interrupted: ${e.message}")
                        SystemClock.sleep(100L)
                        continue
                    }

                    val remoteAddr = client.inetAddress
                    if (remoteAddr == null || !remoteAddr.isLoopbackAddress) {
                        ShellLog.w("Rejected non-loopback peer")
                        runCatching { client.close() }
                        continue
                    }

                    if (!handshakeSlots.tryAcquire()) {
                        ShellLog.w("Rejected peer: too many concurrent handshakes")
                        runCatching { client.close() }
                        continue
                    }

                    val handshakeThread = Thread({
                        try {
                            handleAuthenticatedSocket(
                                client = client,
                                expectedSecret = daemonSecret,
                                activeSession = activeSession,
                                onShutdownRequested = { triggerShutdown() },
                            )
                        } finally {
                            handshakeSlots.release()
                        }
                    }, "fc-shell-auth")
                    handshakeThread.isDaemon = true
                    handshakeThread.start()
                }
            } finally {
                triggerShutdown()
            }
        }, "fc-shell-accept")
        acceptThread.isDaemon = true
        acceptThread.start()

        // Pump main Looper (0% idle CPU via epoll_wait) so DisplayListener and ClipboardManager dispatch.
        Looper.loop()
        return 0
    }

    private fun broadcastSecretFileIfRequested(opts: CliOptions) {
        if (opts.secretStdin) return
        try {
            val hex = File(opts.secretFile).readText().trim()
            if (ShellProtocol.hexToSecret(hex) == null) return
            val proc = ProcessBuilder(
                "am",
                "broadcast",
                "-n",
                ShellProtocol.BOOTSTRAP_RECEIVER_COMPONENT,
                "-a",
                ShellProtocol.ACTION_SHELL_SECRET,
                "-f",
                "0x01000000",
                "--user",
                "0",
                "--es",
                ShellProtocol.EXTRA_SECRET,
                hex,
            ).redirectErrorStream(true).start()
            proc.inputStream.use { it.readBytes() }
            proc.waitFor()
        } catch (t: Throwable) {
            ShellLog.w("Secret broadcast skipped: ${t.message}")
        }
    }

    private fun handleAuthenticatedSocket(
        client: Socket,
        expectedSecret: ByteArray,
        activeSession: AtomicReference<ClientSession?>,
        onShutdownRequested: () -> Unit,
    ) {
        val hello: ShellProtocol.HelloMsg
        val writer: ShellProtocol.FrameWriter
        val input: BufferedInputStream
        try {
            client.tcpNoDelay = true
            runCatching { client.sendBufferSize = SEND_BUFFER_BYTES }
            runCatching { client.receiveBufferSize = RECV_BUFFER_BYTES }
            client.soTimeout = AUTH_TIMEOUT_MS

            input = BufferedInputStream(client.getInputStream(), 32768)
            val bufferedOut = BufferedOutputStream(client.getOutputStream(), 65536)

            val first = ShellProtocol.readFrame(input, maxPayloadLen = 1024)
            if (first == null || first.msgType != ShellProtocol.C2S_HELLO) {
                runCatching {
                    ShellProtocol.writeFrame(
                        bufferedOut,
                        ShellProtocol.S2C_ERROR,
                        ShellProtocol.encodeError(ShellProtocol.ERR_AUTH, "Expected HELLO"),
                    )
                }
                runCatching { client.close() }
                return
            }
            hello = ShellProtocol.decodeHello(first.payload)
            if (!ShellProtocol.constantTimeEquals(hello.secret, expectedSecret)) {
                ShellLog.w("Rejected loopback peer: secret mismatch")
                SystemClock.sleep(AUTH_FAIL_BACKOFF_MS)
                runCatching {
                    ShellProtocol.writeFrame(
                        bufferedOut,
                        ShellProtocol.S2C_ERROR,
                        ShellProtocol.encodeError(ShellProtocol.ERR_AUTH, "Unauthorized"),
                    )
                }
                runCatching { client.close() }
                return
            }
            client.soTimeout = 0
            writer = ShellProtocol.FrameWriter(bufferedOut)
        } catch (t: Throwable) {
            ShellLog.w("Auth handshake failed: ${t.message}")
            runCatching { client.close() }
            return
        }

        val isProbeOnly = (hello.flags and ShellProtocol.HELLO_FLAG_PROBE_ONLY) != 0
        if (isProbeOnly) {
            handleProbeOrOneShot(client, input, writer)
            return
        }

        val session = ClientSession(
            socket = client,
            input = input,
            writer = writer,
            onClosed = { ended -> activeSession.compareAndSet(ended, null) },
            onShutdownRequested = onShutdownRequested,
        )
        val previous = activeSession.getAndSet(session)
        previous?.close()
        session.start()
    }

    private fun handleProbeOrOneShot(
        client: Socket,
        input: BufferedInputStream,
        writer: ShellProtocol.FrameWriter,
    ) {
        val helper = ShellInputController(
            onClipboardChanged = {},
            onDisplayStateChanged = {},
            onError = { code, msg ->
                runCatching {
                    writer.writeFrame(ShellProtocol.S2C_ERROR, ShellProtocol.encodeError(code, msg))
                }
            },
        )
        try {
            sendHelloAck(writer, probeCapabilities(helper))
            client.soTimeout = AUTH_TIMEOUT_MS
            while (true) {
                val frame = ShellProtocol.readFrame(input, maxPayloadLen = ShellProtocol.MAX_CLIPBOARD_LEN + 64) ?: break
                when (frame.msgType) {
                    ShellProtocol.C2S_PING -> {
                        val ts = ShellProtocol.decodePing(frame.payload)
                        writer.writeFrame(
                            ShellProtocol.S2C_PONG,
                            ShellProtocol.encodePong(ts, SystemClock.elapsedRealtimeNanos() / 1000L),
                        )
                    }
                    ShellProtocol.C2S_GET_DISPLAY_INFO -> {
                        writer.writeFrame(
                            ShellProtocol.S2C_DISPLAY_INFO,
                            ShellProtocol.encodeDisplayInfo(ShellDisplayControl.snapshotDisplayMsg(0)),
                        )
                    }
                    ShellProtocol.C2S_CLIPBOARD_GET -> {
                        val text = helper.getClipboardText() ?: ""
                        writer.writeFrame(
                            ShellProtocol.S2C_CLIPBOARD_DATA,
                            ShellProtocol.encodeClipboardData(ShellProtocol.CLIP_SOURCE_GET_REPLY, text),
                        )
                    }
                    ShellProtocol.C2S_CLIPBOARD_SET -> {
                        val msg = ShellProtocol.decodeClipboardSet(frame.payload)
                        helper.setClipboardText(msg.text, msg.paste, 0)
                    }
                    ShellProtocol.C2S_INPUT_ACTION -> {
                        helper.handleAction(ShellProtocol.decodeAction(frame.payload), 0)
                    }
                    ShellProtocol.C2S_SET_SCREEN_OFF -> {
                        helper.applyScreenOff(ShellProtocol.decodeSetScreenOff(frame.payload), 0)
                    }
                    else -> break
                }
            }
        } catch (_: Throwable) {
            // Probe clients close right after S2C_HELLO_ACK or one-shot reply.
        } finally {
            runCatching { client.close() }
        }
    }

    private fun sendHelloAck(writer: ShellProtocol.FrameWriter, caps: Int): ShellProtocol.DisplayInfoMsg {
        val disp = ShellDisplayControl.snapshotDisplayMsg(0)
        val ack = ShellProtocol.HelloAckMsg(
            daemonVersion = ShellProtocol.PROTOCOL_VERSION,
            apiLevel = Build.VERSION.SDK_INT,
            capabilities = caps,
            displayWidth = disp.displayWidth,
            displayHeight = disp.displayHeight,
            rotation = disp.rotation,
            screenIsOn = disp.screenIsOn,
            physicalScreenOff = disp.physicalScreenOff,
            locked = disp.locked,
            maxRefreshHz = disp.maxRefreshHz,
            deviceName = Build.MODEL ?: "Android",
        )
        writer.writeFrame(ShellProtocol.S2C_HELLO_ACK, ShellProtocol.encodeHelloAck(ack))
        return disp
    }

    private class ClientSession(
        private val socket: Socket,
        private val input: BufferedInputStream,
        private val writer: ShellProtocol.FrameWriter,
        private val onClosed: (ClientSession) -> Unit,
        private val onShutdownRequested: () -> Unit,
    ) {
        private val closed = AtomicBoolean(false)
        private val pendingBitrateBps = AtomicInteger(0)
        private val pendingKeyframe = AtomicBoolean(false)
        private val videoCtrlExecutor = Executors.newSingleThreadExecutor { runnable ->
            Thread(runnable, "fc-shell-vctrl").apply { isDaemon = true }
        }

        private val inputController = ShellInputController(
            onClipboardChanged = { text -> handleClipboardChanged(text) },
            onDisplayStateChanged = { info -> emitDisplayInfo(info) },
            onError = { code, msg ->
                sendSafe(ShellProtocol.S2C_ERROR, ShellProtocol.encodeError(code, msg))
            },
        )

        private val videoEncoder = ShellVideoEncoder(
            writer = writer,
            onDisplayInfoChanged = { info -> emitDisplayInfo(info) },
            onError = { code, msg ->
                sendSafe(ShellProtocol.S2C_ERROR, ShellProtocol.encodeError(code, msg))
            },
        )

        private val audioCapturer = ShellAudioCapturer(
            writer = writer,
            onError = { code, msg ->
                sendSafe(ShellProtocol.S2C_ERROR, ShellProtocol.encodeError(code, msg))
            },
        )

        private val directUdpHost = ShellDirectUdpHost(
            inputController = inputController,
            videoEncoder = videoEncoder,
            audioCapturer = audioCapturer,
            onUdpStateChanged = { stateMsg ->
                sendSafe(ShellProtocol.S2C_UDP_STATE, ShellProtocol.encodeUdpState(stateMsg))
            },
            onClipboardImage = { paste, imageBytes ->
                sendSafe(
                    ShellProtocol.S2C_UDP_CLIPBOARD_IMAGE,
                    ShellProtocol.encodeUdpClipboardImage(paste, imageBytes),
                )
            },
            onVideoRunningChanged = {
                stateMonitorLock.withLock { stateMonitorCond.signalAll() }
            },
            onDisplayInfoChanged = { info -> emitDisplayInfo(info) },
        )

        @Volatile
        private var sessionDisplayListener: DisplayListenerHandle? = null
        @Volatile
        private var stateMonitorThread: Thread? = null
        private val stateMonitorLock = ReentrantLock()
        private val stateMonitorCond = stateMonitorLock.newCondition()

        fun start() {
            val t = Thread({ runSessionLoop() }, "fc-shell-client")
            t.isDaemon = true
            t.start()
        }

        fun close() {
            if (!closed.compareAndSet(false, true)) return
            // Restore physical display power immediately before blocking stops/joins.
            ShellDisplayControl.restorePhysicalDisplayPowerIfNeeded()
            val dl = sessionDisplayListener
            sessionDisplayListener = null
            ShellDisplayControl.unregisterDisplayListener(dl)
            stateMonitorLock.withLock { stateMonitorCond.signalAll() }
            stateMonitorThread?.interrupt()
            videoCtrlExecutor.shutdownNow()
            runCatching { videoCtrlExecutor.awaitTermination(1_000L, TimeUnit.MILLISECONDS) }
            inputController.stopClipboardWatch()
            directUdpHost.close()
            audioCapturer.stop()
            videoEncoder.stop()
            inputController.releaseAllTouches(0)
            ShellDisplayControl.restorePhysicalDisplayPowerIfNeeded()
            runCatching { socket.shutdownInput() }
            runCatching { socket.close() }
            onClosed(this)
        }

        private fun handleClipboardChanged(text: String) {
            if (!directUdpHost.sendClipboardTextIfConnected(text)) {
                sendSafe(
                    ShellProtocol.S2C_CLIPBOARD_DATA,
                    ShellProtocol.encodeClipboardData(ShellProtocol.CLIP_SOURCE_ASYNC_CHANGE, text),
                )
            }
        }

        private fun emitDisplayInfo(info: ShellProtocol.DisplayInfoMsg) {
            inputController.updateCachedDisplaySize(info.displayWidth, info.displayHeight)
            directUdpHost.onDisplayStateChanged(info)
            sendSafe(ShellProtocol.S2C_DISPLAY_INFO, ShellProtocol.encodeDisplayInfo(info))
        }

        private fun submitVideoCtrl(task: () -> Unit): Boolean {
            if (closed.get()) return false
            return try {
                videoCtrlExecutor.execute {
                    if (closed.get()) return@execute
                    try {
                        task()
                    } catch (t: Throwable) {
                        if (!closed.get()) {
                            ShellLog.e("Video control task failed", t)
                        }
                    }
                }
                true
            } catch (_: RejectedExecutionException) {
                // Session is closing.
                false
            }
        }

        private fun sendSafe(msgType: Int, payload: ByteArray) {
            if (closed.get()) return
            try {
                writer.writeFrame(msgType, payload)
            } catch (_: IOException) {
                close()
            }
        }

        private fun runSessionLoop() {
            try {
                val initialDisp = sendHelloAck(writer, probeCapabilities(inputController))
                inputController.updateCachedDisplaySize(initialDisp.displayWidth, initialDisp.displayHeight)
                val mainLooper = Looper.getMainLooper()
                if (mainLooper != null) {
                    sessionDisplayListener = ShellDisplayControl.registerDisplayListener(Handler(mainLooper)) { changedId ->
                        if (changedId == 0 && !closed.get()) {
                            inputController.invalidateCachedDisplaySize()
                            val info = ShellDisplayControl.getDisplayInfo(0)
                            inputController.updateCachedDisplaySize(info.width, info.height)
                        }
                    }
                }
                inputController.startClipboardWatch()
                startKeyguardStateWatcher()

                while (!closed.get()) {
                    val frame = ShellProtocol.readFrame(input) ?: break
                    handleFrame(frame)
                }
            } catch (e: ShellProtocol.ProtocolException) {
                ShellLog.w("Client protocol error: ${e.message}")
                sendSafe(ShellProtocol.S2C_ERROR, ShellProtocol.encodeError(ShellProtocol.ERR_PROTOCOL, e.message ?: "Protocol error"))
            } catch (e: IOException) {
                if (!closed.get()) {
                    ShellLog.i("Client disconnected: ${e.message}")
                }
            } catch (t: Throwable) {
                ShellLog.e("Unexpected client session error", t)
            } finally {
                close()
            }
        }

        private fun startKeyguardStateWatcher() {
            // Sleeps indefinitely via wait() while video is idle (literal 0% idle CPU),
            // checks lock/interactive transitions while active, and keeps Android from
            // auto-locking during physical screen-off (POWER_MODE_OFF) viewing.
            val t = Thread({
                var lastLocked = ShellServices.isKeyguardLocked()
                var lastInteractive = ShellServices.isScreenInteractive(0)
                var lastKeepAwakeMs = 0L
                while (!closed.get()) {
                    try {
                        stateMonitorLock.withLock {
                            while (!closed.get() && !videoEncoder.isRunning()) {
                                lastKeepAwakeMs = 0L
                                stateMonitorCond.await()
                            }
                            if (!closed.get()) {
                                stateMonitorCond.await(KEYGUARD_POLL_MS, TimeUnit.MILLISECONDS)
                            }
                        }
                    } catch (_: InterruptedException) {
                        break
                    }
                    if (closed.get() || !videoEncoder.isRunning()) continue
                    val locked = ShellServices.isKeyguardLocked()
                    val interactive = ShellServices.isScreenInteractive(0)
                    if (ShellDisplayControl.isPhysicalScreenOff() && interactive) {
                        val nowMs = SystemClock.elapsedRealtime()
                        if (lastKeepAwakeMs == 0L || nowMs - lastKeepAwakeMs >= SCREEN_OFF_KEEP_AWAKE_MS) {
                            ShellServices.userActivity(0, noChangeLights = true)
                            lastKeepAwakeMs = nowMs
                        }
                    } else {
                        lastKeepAwakeMs = 0L
                    }
                    if (locked != lastLocked || interactive != lastInteractive) {
                        lastLocked = locked
                        lastInteractive = interactive
                        emitDisplayInfo(ShellDisplayControl.snapshotDisplayMsg(0))
                    }
                }
            }, "fc-shell-state")
            t.isDaemon = true
            stateMonitorThread = t
            t.start()
        }

        private fun handleFrame(frame: ShellProtocol.Frame) {
            when (frame.msgType) {
                ShellProtocol.C2S_PING -> {
                    val clientTs = ShellProtocol.decodePing(frame.payload)
                    val daemonTs = SystemClock.elapsedRealtimeNanos() / 1000L
                    sendSafe(ShellProtocol.S2C_PONG, ShellProtocol.encodePong(clientTs, daemonTs))
                }

                ShellProtocol.C2S_GET_DISPLAY_INFO -> {
                    emitDisplayInfo(ShellDisplayControl.snapshotDisplayMsg(0))
                }

                ShellProtocol.C2S_VIDEO_START -> {
                    val cfg = ShellProtocol.decodeVideoStart(frame.payload)
                    submitVideoCtrl {
                        val wantScreenOffOnStart =
                            (cfg.flags and ShellProtocol.VIDEO_START_FLAG_SCREEN_OFF_ON_START) != 0
                        if (!wantScreenOffOnStart && !ShellServices.isScreenInteractive(0)) {
                            ShellLog.i("Auto-waking sleeping display on C2S_VIDEO_START")
                            inputController.wakeDevice(0)
                        }
                        videoEncoder.startOrReconfigure(cfg)
                        stateMonitorLock.withLock { stateMonitorCond.signalAll() }
                    }
                }

                ShellProtocol.C2S_VIDEO_STOP -> {
                    submitVideoCtrl {
                        videoEncoder.stop()
                        stateMonitorLock.withLock { stateMonitorCond.signalAll() }
                        emitDisplayInfo(ShellDisplayControl.snapshotDisplayMsg(0))
                    }
                }

                ShellProtocol.C2S_VIDEO_KEYFRAME -> {
                    if (pendingKeyframe.compareAndSet(false, true)) {
                        submitVideoCtrl {
                            pendingKeyframe.set(false)
                            videoEncoder.requestKeyframe()
                        }
                    }
                }

                ShellProtocol.C2S_VIDEO_SET_BITRATE -> {
                    val bps = ShellProtocol.decodeSetBitrate(frame.payload).coerceAtLeast(1)
                    val prevPending = pendingBitrateBps.getAndSet(bps)
                    if (prevPending == 0) {
                        submitVideoCtrl {
                            val latest = pendingBitrateBps.getAndSet(0)
                            if (latest > 0) {
                                videoEncoder.setBitrate(latest)
                            }
                        }
                    }
                }

                ShellProtocol.C2S_AUDIO_START -> {
                    val cfg = ShellProtocol.decodeAudioStart(frame.payload)
                    submitVideoCtrl {
                        audioCapturer.start(cfg)
                    }
                }

                ShellProtocol.C2S_AUDIO_STOP -> {
                    submitVideoCtrl {
                        audioCapturer.stop()
                    }
                }

                ShellProtocol.C2S_UDP_START -> {
                    val req = try {
                        ShellProtocol.decodeUdpStart(frame.payload)
                    } finally {
                        frame.payload.fill(0)
                    }
                    val submitted = submitVideoCtrl {
                        val ack = try {
                            directUdpHost.start(req)
                        } finally {
                            req.seed64.fill(0)
                        }
                        sendSafe(ShellProtocol.S2C_UDP_ACK, ShellProtocol.encodeUdpAck(ack))
                    }
                    if (!submitted) {
                        req.seed64.fill(0)
                    }
                }

                ShellProtocol.C2S_UDP_STOP -> {
                    submitVideoCtrl {
                        val ack = directUdpHost.stop()
                        sendSafe(ShellProtocol.S2C_UDP_ACK, ShellProtocol.encodeUdpAck(ack))
                    }
                }

                ShellProtocol.C2S_UDP_UPSERT_CLIENT -> {
                    val entry = ShellProtocol.decodeUdpUpsertClient(frame.payload)
                    submitVideoCtrl {
                        val ack = directUdpHost.upsertClient(entry)
                        sendSafe(ShellProtocol.S2C_UDP_ACK, ShellProtocol.encodeUdpAck(ack))
                    }
                }

                ShellProtocol.C2S_UDP_REMOVE_CLIENT -> {
                    val pk = ShellProtocol.decodeUdpRemoveClient(frame.payload)
                    submitVideoCtrl {
                        val ack = directUdpHost.removeClient(pk)
                        sendSafe(ShellProtocol.S2C_UDP_ACK, ShellProtocol.encodeUdpAck(ack))
                    }
                }

                ShellProtocol.C2S_UDP_SET_LINK_BUDGET -> {
                    val budget = ShellProtocol.decodeUdpLinkBudget(frame.payload)
                    submitVideoCtrl {
                        val ack = directUdpHost.setLinkBudget(budget)
                        sendSafe(ShellProtocol.S2C_UDP_ACK, ShellProtocol.encodeUdpAck(ack))
                    }
                }

                ShellProtocol.C2S_UDP_DISCONNECT_PEER -> {
                    submitVideoCtrl {
                        val ack = directUdpHost.disconnectPeer()
                        sendSafe(ShellProtocol.S2C_UDP_ACK, ShellProtocol.encodeUdpAck(ack))
                    }
                }

                ShellProtocol.C2S_INPUT_TOUCH -> {
                    inputController.injectTouch(ShellProtocol.decodeTouch(frame.payload), 0)
                }

                ShellProtocol.C2S_INPUT_SCROLL -> {
                    inputController.injectScroll(ShellProtocol.decodeScroll(frame.payload), 0)
                }

                ShellProtocol.C2S_INPUT_KEY -> {
                    inputController.injectKey(ShellProtocol.decodeKey(frame.payload), 0)
                }

                ShellProtocol.C2S_INPUT_TEXT -> {
                    inputController.injectText(ShellProtocol.decodeText(frame.payload), 0)
                }

                ShellProtocol.C2S_INPUT_ACTION -> {
                    inputController.handleAction(ShellProtocol.decodeAction(frame.payload), 0)
                }

                ShellProtocol.C2S_SET_SCREEN_OFF -> {
                    val off = ShellProtocol.decodeSetScreenOff(frame.payload)
                    inputController.applyScreenOff(off, 0)
                }

                ShellProtocol.C2S_CLIPBOARD_GET -> {
                    val text = inputController.getClipboardText() ?: ""
                    sendSafe(
                        ShellProtocol.S2C_CLIPBOARD_DATA,
                        ShellProtocol.encodeClipboardData(ShellProtocol.CLIP_SOURCE_GET_REPLY, text),
                    )
                }

                ShellProtocol.C2S_CLIPBOARD_SET -> {
                    val msg = ShellProtocol.decodeClipboardSet(frame.payload)
                    inputController.setClipboardText(msg.text, msg.paste, 0)
                }

                ShellProtocol.C2S_SHUTDOWN -> {
                    close()
                    onShutdownRequested()
                }

                else -> {
                    sendSafe(
                        ShellProtocol.S2C_ERROR,
                        ShellProtocol.encodeError(
                            ShellProtocol.ERR_PROTOCOL,
                            "Unknown msgType 0x${frame.msgType.toString(16)}",
                        ),
                    )
                }
            }
        }
    }
}
