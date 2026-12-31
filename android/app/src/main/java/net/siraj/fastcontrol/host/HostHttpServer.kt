package net.siraj.fastcontrol.host

import android.util.Log
import org.json.JSONArray
import org.json.JSONObject
import java.io.BufferedInputStream
import java.io.ByteArrayOutputStream
import java.io.EOFException
import java.io.IOException
import java.io.InputStream
import java.io.OutputStream
import java.net.Inet4Address
import java.net.InetAddress
import java.net.NetworkInterface
import java.net.ServerSocket
import java.net.Socket
import java.net.SocketException
import java.net.SocketTimeoutException
import java.net.URLDecoder
import java.net.URLEncoder
import java.nio.charset.StandardCharsets
import java.security.MessageDigest
import java.security.SecureRandom
import java.util.Base64
import java.util.concurrent.ConcurrentHashMap
import java.util.concurrent.CopyOnWriteArrayList
import java.util.concurrent.ExecutorService
import java.util.concurrent.RejectedExecutionException
import java.util.concurrent.SynchronousQueue
import java.util.concurrent.ThreadPoolExecutor
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicLong
import javax.net.ssl.SSLContext

internal data class HostEndpointInfo(
    val host: String,
    val port: Int,
    val kind: String, // "lan", "tailscale", "direct"
)

internal data class HostPairingCode(
    val code: String,
    val formatted: String,
    val expiresAtMs: Long,
    val expiresInSec: Int,
)

internal data class HostHttpActionResult(
    val statusCode: Int,
    val body: JSONObject,
)

internal interface HostControlDelegate {
    fun getHostName(): String
    fun getBearerToken(): String
    fun getTlsPinHex(): String
    fun isTlsEnabled(): Boolean
    fun getHttpPort(): Int
    fun getUdpPort(): Int
    fun getReachableUrls(): List<String>
    fun getUdpEndpoints(): List<HostEndpointInfo>
    fun getControlPanelJson(rev: Long): JSONObject
    fun applyControlPanelPatch(patch: JSONObject): JSONObject
    fun handleScreenBootstrap(body: JSONObject): HostHttpActionResult
    fun handleScreenSessionDelete(): JSONObject
    fun handleScreenDeviceRevoke(clientX25519PkB64: String): HostHttpActionResult
    fun getDisplayDimensions(): Pair<Int, Int>
    fun handleGetClipboardText(): String?
    fun handleSetClipboardText(text: String, paste: Boolean): Boolean
    fun handleSetClipboardImage(bytes: ByteArray, mimeType: String, paste: Boolean): Boolean
    fun handleAndroidAction(actionName: String, enabled: Boolean?): HostHttpActionResult
    fun onIncomingConnection() = Unit
}

internal object HostNetworkAddresses {
    data class DiscoveredAddress(
        val ip: String,
        val kind: String,
        val priority: Int,
    )

    fun discoverIpv4Addresses(): List<DiscoveredAddress> {
        val out = ArrayList<DiscoveredAddress>()
        val seen = HashSet<String>()
        val ifaces = runCatching { NetworkInterface.getNetworkInterfaces() }.getOrNull() ?: return out
        while (ifaces.hasMoreElements()) {
            val iface = ifaces.nextElement()
            val up = runCatching { iface.isUp && !iface.isLoopback }.getOrDefault(false)
            if (!up) continue
            val ifaceName = iface.name?.lowercase().orEmpty()
            val addrs = iface.inetAddresses
            while (addrs.hasMoreElements()) {
                val addr = addrs.nextElement()
                if (addr !is Inet4Address || addr.isLoopbackAddress || addr.isLinkLocalAddress) continue
                val ip = addr.hostAddress ?: continue
                if (!seen.add(ip)) continue
                val kind = classifyIpv4(ip, ifaceName)
                val priority = when {
                    kind == "lan" && (ifaceName.startsWith("wlan") || ifaceName.startsWith("eth")) -> 0
                    kind == "lan" -> 1
                    kind == "direct" -> 2
                    kind == "tailscale" -> 3
                    else -> 4
                }
                out += DiscoveredAddress(ip = ip, kind = kind, priority = priority)
            }
        }
        return out.sortedWith(compareBy<DiscoveredAddress> { it.priority }.thenBy { it.ip })
    }

    internal fun classifyIpv4(ip: String, ifaceName: String = ""): String {
        val parts = ip.split('.')
        if (parts.size != 4) return "direct"
        val a = parts[0].toIntOrNull() ?: return "direct"
        val b = parts[1].toIntOrNull() ?: return "direct"
        if (a == 100 && b in 64..127) return "tailscale"
        if (ifaceName.startsWith("tun") || ifaceName.startsWith("tailscale") || ifaceName.startsWith("wg")) {
            return "tailscale"
        }
        if (a == 10 || (a == 172 && b in 16..31) || (a == 192 && b == 168)) return "lan"
        return "direct"
    }

    fun buildUrls(useTls: Boolean, httpPort: Int, addresses: List<DiscoveredAddress> = discoverIpv4Addresses()): List<String> {
        val scheme = if (useTls) "https" else "http"
        val urls = addresses.map { "$scheme://${it.ip}:$httpPort" }
        return if (urls.isNotEmpty()) urls else listOf("$scheme://127.0.0.1:$httpPort")
    }

    fun buildUdpEndpoints(udpPort: Int, addresses: List<DiscoveredAddress> = discoverIpv4Addresses()): List<HostEndpointInfo> {
        if (addresses.isEmpty()) {
            return listOf(HostEndpointInfo(host = "127.0.0.1", port = udpPort, kind = "lan"))
        }
        return addresses.map { HostEndpointInfo(host = it.ip, port = udpPort, kind = it.kind) }
    }

    /**
     * Builds the canonical FastControl pairing URI (`<= 2048 B`), placing the primary LAN URL
     * in `url` and remaining URLs (such as Tailscale) in `alts`, with `platform=android`.
     */
    fun buildPairingUri(
        urls: List<String>,
        token: String,
        hostName: String,
        pinHex: String,
    ): String {
        val primary = urls.firstOrNull()?.trim()?.trimEnd('/') ?: return ""
        val cleanName = hostName.trim().ifEmpty { "Android" }.take(64)
        val cleanPin = pinHex.trim().lowercase()

        fun encodeUri(alts: List<String>): String {
            val sb = StringBuilder(256)
            sb.append("fastcontrol://pair?url=").append(pctEncode(primary))
            sb.append("&t=").append(pctEncode(token))
            sb.append("&name=").append(pctEncode(cleanName))
            if (cleanPin.length == 64 && primary.startsWith("https://")) {
                sb.append("&pin=").append(cleanPin)
            }
            if (alts.isNotEmpty()) {
                val arr = JSONArray()
                for (a in alts) arr.put(a)
                sb.append("&alts=").append(pctEncode(arr.toString()))
            }
            sb.append("&platform=android")
            return sb.toString()
        }

        val alts = urls.drop(1).distinct().take(6).toMutableList()
        var uri = encodeUri(alts)
        while (uri.length > 2048 && alts.isNotEmpty()) {
            alts.removeAt(alts.lastIndex)
            uri = encodeUri(alts)
        }
        return uri
    }

    private fun pctEncode(value: String): String =
        URLEncoder.encode(value, StandardCharsets.UTF_8.name()).replace("+", "%20")
}

/**
 * Pure-Kotlin HTTP/HTTPS + RFC 6455 WebSocket server implementing the exact FastControl
 * host contract (#136) for Android Duplex Host Mode.
 */
internal class HostHttpServer(
    private val delegate: HostControlDelegate,
    private val bindAddress: InetAddress? = null,
    private val clockMs: () -> Long = { System.currentTimeMillis() },
) {
    private val running = AtomicBoolean(false)
    private val controlPanelRev = AtomicLong(1L)
    private val totalConns = AtomicInteger(0)
    private val perPeerConns = ConcurrentHashMap<String, AtomicInteger>()
    private val wsClients = CopyOnWriteArrayList<WsClient>()
    private val rng = SecureRandom()

    private val pairLock = Any()
    private var activeCode: String? = null
    private var activeCodeExpiresAtMs: Long = 0L
    private var activeCodeFailedAttempts: Int = 0

    @Volatile private var serverSocket: ServerSocket? = null
    @Volatile private var acceptThread: Thread? = null
    @Volatile private var workerPool: ExecutorService? = null
    @Volatile var boundPort: Int = 0
        private set

    val isRunning: Boolean get() = running.get()

    @Throws(IOException::class)
    fun start(port: Int, sslContext: SSLContext?) {
        stop()
        val ss = if (sslContext != null) {
            sslContext.serverSocketFactory.createServerSocket(port, 32, bindAddress)
        } else {
            ServerSocket(port, 32, bindAddress)
        }
        ss.reuseAddress = true
        serverSocket = ss
        boundPort = ss.localPort
        running.set(true)

        // On-demand bounded pool matching MAX_TOTAL_CONNS (0 idle threads -> 0% idle CPU;
        // open /ws connections cannot starve HTTP routes up to the 64-connection ceiling).
        val pool = ThreadPoolExecutor(
            0,
            MAX_TOTAL_CONNS,
            30L,
            TimeUnit.SECONDS,
            SynchronousQueue(),
        ) { r ->
            Thread(r, "fc-host-http").apply { isDaemon = true }
        }
        workerPool = pool

        val acceptor = Thread({ acceptLoop(ss, pool) }, "fc-host-accept").apply {
            isDaemon = true
            start()
        }
        acceptThread = acceptor
        Log.i(TAG, "Host HTTP server listening on port=$boundPort tls=${sslContext != null}")
    }

    fun stop() {
        running.set(false)
        val ss = serverSocket
        serverSocket = null
        boundPort = 0
        runCatching { ss?.close() }
        for (client in wsClients) {
            client.close()
        }
        wsClients.clear()
        val pool = workerPool
        workerPool = null
        pool?.shutdownNow()
        val t = acceptThread
        acceptThread = null
        if (t != null && t !== Thread.currentThread()) {
            runCatching { t.join(500L) }
        }
        totalConns.set(0)
        perPeerConns.clear()
    }

    fun generatePairingCode(): HostPairingCode = synchronized(pairLock) {
        val code = String.format("%06d", rng.nextInt(1_000_000))
        val formatted = "${code.substring(0, 3)} ${code.substring(3, 6)}"
        val now = clockMs()
        val exp = now + PAIR_CODE_TTL_MS
        activeCode = code
        activeCodeExpiresAtMs = exp
        activeCodeFailedAttempts = 0
        HostPairingCode(
            code = code,
            formatted = formatted,
            expiresAtMs = exp,
            expiresInSec = (PAIR_CODE_TTL_MS / 1000L).toInt(),
        )
    }

    fun currentPairingCode(): HostPairingCode? = synchronized(pairLock) {
        val code = activeCode ?: return null
        val remMs = activeCodeExpiresAtMs - clockMs()
        if (remMs <= 0L) {
            activeCode = null
            activeCodeExpiresAtMs = 0L
            return null
        }
        HostPairingCode(
            code = code,
            formatted = "${code.substring(0, 3)} ${code.substring(3, 6)}",
            expiresAtMs = activeCodeExpiresAtMs,
            expiresInSec = ((remMs + 999L) / 1000L).toInt(),
        )
    }

    fun clearPairingCode() = synchronized(pairLock) {
        activeCode = null
        activeCodeExpiresAtMs = 0L
        activeCodeFailedAttempts = 0
    }

    fun bumpAndBroadcastControlPanel(): JSONObject {
        val rev = controlPanelRev.incrementAndGet()
        val payload = delegate.getControlPanelJson(rev)
        broadcastWs(payload)
        return payload
    }

    fun broadcastWs(payload: JSONObject) {
        val text = payload.toString()
        for (client in wsClients) {
            if (!client.sendText(text)) {
                wsClients.remove(client)
                client.close()
            }
        }
    }

    private fun consumePairingCode(rawCode: String): Boolean = synchronized(pairLock) {
        val expected = activeCode ?: return false
        if (clockMs() > activeCodeExpiresAtMs) {
            activeCode = null
            activeCodeExpiresAtMs = 0L
            activeCodeFailedAttempts = 0
            return false
        }
        val clean = rawCode.filter { it.isDigit() }
        val ok = clean.length == expected.length &&
            MessageDigest.isEqual(
                clean.toByteArray(StandardCharsets.UTF_8),
                expected.toByteArray(StandardCharsets.UTF_8),
            )
        if (ok) {
            activeCode = null
            activeCodeExpiresAtMs = 0L
            activeCodeFailedAttempts = 0
            return true
        }
        activeCodeFailedAttempts++
        if (activeCodeFailedAttempts >= MAX_PAIR_CODE_ATTEMPTS) {
            activeCode = null
            activeCodeExpiresAtMs = 0L
            activeCodeFailedAttempts = 0
        }
        false
    }

    private fun acceptLoop(ss: ServerSocket, pool: ExecutorService) {
        while (running.get() && !ss.isClosed) {
            val sock = try {
                ss.accept()
            } catch (_: SocketException) {
                break
            } catch (_: IOException) {
                if (!running.get()) break
                continue
            }

            val peerKey = sock.inetAddress?.hostAddress ?: "unknown"
            if (!tryAcquireConnSlot(peerKey)) {
                runCatching { sock.close() }
                continue
            }
            try {
                pool.execute {
                    try {
                        handleSocket(sock)
                    } finally {
                        releaseConnSlot(peerKey)
                        runCatching { sock.close() }
                    }
                }
            } catch (_: RejectedExecutionException) {
                releaseConnSlot(peerKey)
                runCatching { sock.close() }
            }
        }
    }

    private fun tryAcquireConnSlot(peerKey: String): Boolean {
        val total = totalConns.incrementAndGet()
        if (total > MAX_TOTAL_CONNS) {
            totalConns.decrementAndGet()
            return false
        }
        val counter = perPeerConns.computeIfAbsent(peerKey) { AtomicInteger(0) }
        val perPeer = counter.incrementAndGet()
        if (perPeer > MAX_PER_PEER_CONNS) {
            counter.decrementAndGet()
            totalConns.decrementAndGet()
            return false
        }
        return true
    }

    private fun releaseConnSlot(peerKey: String) {
        totalConns.decrementAndGet()
        val counter = perPeerConns[peerKey] ?: return
        if (counter.decrementAndGet() <= 0) {
            perPeerConns.remove(peerKey, counter)
        }
    }

    private data class HttpRequest(
        val method: String,
        val path: String,
        val query: Map<String, String>,
        val headers: Map<String, String>,
        val body: ByteArray,
    )

    private fun handleSocket(sock: Socket) {
        delegate.onIncomingConnection()
        sock.soTimeout = HTTP_READ_TIMEOUT_MS
        sock.tcpNoDelay = true
        val inp = BufferedInputStream(sock.getInputStream(), 8192)
        val out = sock.getOutputStream()

        val req = try {
            readHttpRequest(inp, out) ?: return
        } catch (_: SocketTimeoutException) {
            return
        } catch (_: EOFException) {
            return
        } catch (_: IOException) {
            return
        }

        val origin = req.headers["origin"]

        if (req.method == "OPTIONS") {
            writeResponse(
                out = out,
                status = 204,
                contentType = null,
                body = EMPTY_BYTES,
                origin = origin,
                extraHeaders = CORS_PREFLIGHT_HEADERS,
            )
            return
        }

        // Unauthenticated exception: strictly POST /api/pair/exchange.
        if (req.method == "POST" && req.path == "/api/pair/exchange") {
            handlePairExchange(req, out, origin)
            return
        }

        if (!isAuthorized(req)) {
            writeTextResponse(out, 401, "bad token", origin)
            return
        }

        // RFC 6455 WebSocket upgrade on GET /ws.
        if (req.method == "GET" && req.path == "/ws") {
            handleWebSocket(sock, inp, out, req, origin)
            return
        }

        routeAuthenticatedHttp(req, out, origin)
    }

    private fun readHttpRequest(inp: BufferedInputStream, out: OutputStream): HttpRequest? {
        val requestLine = readAsciiLine(inp, MAX_REQUEST_LINE_BYTES) ?: return null
        if (requestLine.isEmpty()) return null
        val parts = requestLine.split(' ')
        if (parts.size < 3) {
            writeTextResponse(out, 400, "bad request", null)
            return null
        }
        val method = parts[0].uppercase()
        val rawTarget = parts[1]
        val qIdx = rawTarget.indexOf('?')
        val path = if (qIdx >= 0) rawTarget.substring(0, qIdx) else rawTarget
        val query = if (qIdx >= 0) parseQuery(rawTarget.substring(qIdx + 1)) else emptyMap()

        val headers = LinkedHashMap<String, String>()
        var headerBytes = 0
        var headerCount = 0
        while (true) {
            val line = readAsciiLine(inp, MAX_HEADER_LINE_BYTES) ?: return null
            if (line.isEmpty()) break
            headerBytes += line.length + 2
            headerCount++
            if (headerBytes > MAX_HEADERS_BYTES || headerCount > MAX_HEADERS_COUNT) {
                writeTextResponse(out, 431, "headers too large", null)
                return null
            }
            val colon = line.indexOf(':')
            if (colon <= 0) continue
            val name = line.substring(0, colon).trim().lowercase()
            val value = line.substring(colon + 1).trim()
            if (!headers.containsKey(name)) {
                headers[name] = value
            }
        }

        if (headers["transfer-encoding"]?.contains("chunked", ignoreCase = true) == true) {
            writeTextResponse(out, 400, "chunked unsupported", headers["origin"])
            return null
        }

        val contentLenRaw = headers["content-length"]
        val contentLen = if (contentLenRaw != null) {
            val parsed = contentLenRaw.toIntOrNull()
            if (parsed == null || parsed < 0) {
                writeTextResponse(out, 400, "invalid content-length", headers["origin"])
                return null
            }
            parsed
        } else {
            0
        }

        val maxBody = maxBodyBytesForRoute(method, path)
        if (contentLen > maxBody) {
            writeTextResponse(out, 413, "payload too large", headers["origin"])
            return null
        }

        val body = if (contentLen > 0) {
            ByteArray(contentLen).also { readFully(inp, it, 0, contentLen) }
        } else {
            EMPTY_BYTES
        }
        return HttpRequest(method, path, query, headers, body)
    }

    private fun maxBodyBytesForRoute(method: String, path: String): Int = when {
        method == "POST" && path == "/api/pair/exchange" -> 1024
        method == "POST" && path == "/api/clipboard" -> MAX_CLIPBOARD_IMAGE_BYTES
        else -> 16_384
    }

    private fun isAuthorized(req: HttpRequest): Boolean {
        val expected = delegate.getBearerToken()
        if (expected.isEmpty()) return false
        val authHeader = req.headers["authorization"]
        val provided = when {
            authHeader != null && authHeader.startsWith("Bearer ", ignoreCase = true) ->
                authHeader.substring(7).trim()
            else -> req.query["t"]?.trim().orEmpty()
        }
        if (provided.isEmpty()) return false
        return constantTimeEquals(provided, expected)
    }

    private fun handlePairExchange(req: HttpRequest, out: OutputStream, origin: String?) {
        val obj = parseJsonObject(req.body)
        if (obj == null) {
            writeJsonResponse(out, 400, JSONObject().put("ok", false).put("error", "invalid json"), origin)
            return
        }
        val code = obj.optString("code", "").trim()
        if (!consumePairingCode(code)) {
            writeJsonResponse(out, 401, JSONObject().put("ok", false).put("error", "invalid or expired code"), origin)
            return
        }
        val resp = JSONObject()
            .put("ok", true)
            .put("token", delegate.getBearerToken())
            .put("name", delegate.getHostName())
            .put("platform", "android")
            .put("pin", delegate.getTlsPinHex())
            .put("urls", JSONArray(delegate.getReachableUrls()))
        writeJsonResponse(out, 200, resp, origin, mapOf("Cache-Control" to "no-store"))
    }

    private fun routeAuthenticatedHttp(req: HttpRequest, out: OutputStream, origin: String?) {
        when {
            req.method == "GET" && req.path == "/auth" -> {
                writeResponse(out, 204, null, EMPTY_BYTES, origin)
            }
            req.method == "GET" && req.path == "/pairing" -> {
                val resp = JSONObject()
                    .put("host", delegate.getHostName())
                    .put("platform", "android")
                    .put("urls", JSONArray(delegate.getReachableUrls()))
                    .put("pin", delegate.getTlsPinHex())
                    .put("udpPort", delegate.getUdpPort())
                    .put("capabilities", androidCapabilitiesJson(includeSpeech = false))
                writeJsonResponse(out, 200, resp, origin, mapOf("Cache-Control" to "no-store"))
            }
            req.method == "POST" && req.path == "/api/pair/code" -> {
                val offer = generatePairingCode()
                val resp = JSONObject()
                    .put("ok", true)
                    .put("code", offer.code)
                    .put("formatted", offer.formatted)
                    .put("expiresInSec", offer.expiresInSec)
                    .put("host", delegate.getHostName())
                writeJsonResponse(out, 200, resp, origin, mapOf("Cache-Control" to "no-store"))
            }
            req.method == "GET" && req.path == "/api/control-panel" -> {
                val resp = delegate.getControlPanelJson(controlPanelRev.get())
                writeJsonResponse(out, 200, resp, origin, mapOf("Cache-Control" to "no-store"))
            }
            req.method == "POST" && req.path == "/api/control-panel/settings" -> {
                val patch = parseJsonObject(req.body)
                if (patch == null) {
                    writeJsonResponse(out, 400, JSONObject().put("ok", false).put("error", "invalid json"), origin)
                    return
                }
                delegate.applyControlPanelPatch(patch)
                val updated = bumpAndBroadcastControlPanel()
                writeJsonResponse(out, 200, updated, origin)
            }
            req.method == "POST" && req.path == "/api/screen/bootstrap" -> {
                val body = parseJsonObject(req.body)
                if (body == null) {
                    writeJsonResponse(out, 400, JSONObject().put("ok", false).put("error", "invalid json"), origin)
                    return
                }
                val result = delegate.handleScreenBootstrap(body)
                writeJsonResponse(out, result.statusCode, result.body, origin, mapOf("Cache-Control" to "no-store"))
            }
            req.method == "DELETE" && req.path == "/api/screen/session" -> {
                val resp = delegate.handleScreenSessionDelete()
                writeJsonResponse(out, 200, resp, origin)
            }
            req.method == "POST" && req.path == "/api/screen/devices/revoke" -> {
                val body = parseJsonObject(req.body)
                val pk = body?.optString("clientX25519Pk", "").orEmpty().trim()
                if (pk.isEmpty()) {
                    writeJsonResponse(out, 400, JSONObject().put("ok", false).put("error", "missing clientX25519Pk"), origin)
                    return
                }
                val result = delegate.handleScreenDeviceRevoke(pk)
                writeJsonResponse(out, result.statusCode, result.body, origin)
            }
            req.method == "GET" && req.path == "/api/screen/windows" -> {
                val (w, h) = delegate.getDisplayDimensions()
                val resp = JSONObject()
                    .put("displayWidth", w)
                    .put("displayHeight", h)
                    .put("activeWindowId", 0)
                    .put("windows", JSONArray())
                writeJsonResponse(out, 200, resp, origin)
            }
            req.method == "POST" && req.path == "/api/screen/focus" -> {
                writeJsonResponse(out, 200, JSONObject().put("ok", true), origin)
            }
            req.method == "GET" && req.path == "/api/clipboard" -> {
                val text = delegate.handleGetClipboardText().orEmpty()
                writeResponse(
                    out = out,
                    status = 200,
                    contentType = "text/plain; charset=utf-8",
                    body = text.toByteArray(StandardCharsets.UTF_8),
                    origin = origin,
                    extraHeaders = mapOf("Cache-Control" to "no-store"),
                )
            }
            req.method == "POST" && req.path == "/api/clipboard" -> {
                handleClipboardPost(req, out, origin)
            }
            req.method == "POST" && req.path == "/api/android/action" -> {
                val body = parseJsonObject(req.body)
                val action = body?.optString("action", "").orEmpty().trim()
                if (action.isEmpty()) {
                    writeJsonResponse(out, 400, JSONObject().put("ok", false).put("error", "missing action"), origin)
                    return
                }
                val enabled = if (body != null && body.has("enabled") && !body.isNull("enabled")) {
                    body.optBoolean("enabled")
                } else {
                    null
                }
                val result = delegate.handleAndroidAction(action, enabled)
                writeJsonResponse(out, result.statusCode, result.body, origin)
            }
            else -> {
                writeTextResponse(out, 404, "not found", origin)
            }
        }
    }

    private fun handleClipboardPost(req: HttpRequest, out: OutputStream, origin: String?) {
        val paste = req.query["paste"] == "1" || req.query["paste"].equals("true", ignoreCase = true)
        val rawContentType = req.headers["content-type"].orEmpty().substringBefore(';').trim().lowercase()
        when (rawContentType) {
            "image/png", "image/jpeg" -> {
                if (req.body.size < 8 || req.body.size > MAX_CLIPBOARD_IMAGE_BYTES) {
                    writeJsonResponse(out, 400, JSONObject().put("ok", false).put("error", "invalid image size"), origin)
                    return
                }
                val ok = delegate.handleSetClipboardImage(req.body, rawContentType, paste)
                writeJsonResponse(out, if (ok) 200 else 500, JSONObject().put("ok", ok).put("pasted", ok && paste), origin)
            }
            "", "text/plain" -> {
                if (req.body.isEmpty() || req.body.size > MAX_CLIPBOARD_TEXT_BYTES) {
                    writeJsonResponse(out, 400, JSONObject().put("ok", false).put("error", "invalid text size"), origin)
                    return
                }
                val text = String(req.body, StandardCharsets.UTF_8)
                val ok = delegate.handleSetClipboardText(text, paste)
                writeJsonResponse(out, if (ok) 200 else 500, JSONObject().put("ok", ok).put("pasted", ok && paste), origin)
            }
            else -> {
                writeJsonResponse(out, 415, JSONObject().put("ok", false).put("error", "unsupported content type"), origin)
            }
        }
    }

    private fun handleWebSocket(
        sock: Socket,
        inp: BufferedInputStream,
        out: OutputStream,
        req: HttpRequest,
        origin: String?,
    ) {
        val wsKey = req.headers["sec-websocket-key"]?.trim().orEmpty()
        val upgrade = req.headers["upgrade"]?.trim().orEmpty()
        if (wsKey.isEmpty() || !upgrade.equals("websocket", ignoreCase = true)) {
            writeTextResponse(out, 400, "websocket upgrade required", origin)
            return
        }
        val accept = computeWsAccept(wsKey)
        val hs = StringBuilder(256)
        hs.append("HTTP/1.1 101 Switching Protocols\r\n")
        hs.append("Upgrade: websocket\r\n")
        hs.append("Connection: Upgrade\r\n")
        hs.append("Sec-WebSocket-Accept: ").append(accept).append("\r\n")
        if (!origin.isNullOrBlank()) {
            hs.append("Access-Control-Allow-Origin: ").append(sanitizeHeaderValue(origin)).append("\r\n")
            hs.append("Vary: Origin\r\n")
        }
        hs.append("\r\n")
        out.write(hs.toString().toByteArray(StandardCharsets.ISO_8859_1))
        out.flush()

        sock.soTimeout = WS_READ_TIMEOUT_MS
        val client = WsClient(sock, out)
        wsClients.add(client)
        try {
            // Immediate hello message matching #136 contract.
            client.sendText(buildWsHelloJson().toString())
            while (running.get() && !sock.isClosed) {
                val frame = try {
                    readWsFrame(inp)
                } catch (_: SocketTimeoutException) {
                    if (!client.sendPing()) break
                    continue
                } catch (_: EOFException) {
                    break
                } catch (_: IOException) {
                    break
                } ?: break

                when (frame.opcode) {
                    WS_OP_TEXT -> handleWsTextMessage(client, String(frame.payload, StandardCharsets.UTF_8))
                    WS_OP_PING -> client.sendPong(frame.payload)
                    WS_OP_PONG -> Unit
                    WS_OP_CLOSE -> {
                        client.sendClose()
                        break
                    }
                }
            }
        } finally {
            wsClients.remove(client)
            client.close()
        }
    }

    private fun handleWsTextMessage(client: WsClient, text: String) {
        val msg = runCatching { JSONObject(text) }.getOrNull() ?: return
        when (msg.optString("op").trim()) {
            "ping" -> {
                client.sendText(JSONObject().put("t", "pong").toString())
            }
            "controlPanelSet" -> {
                delegate.applyControlPanelPatch(msg)
                val ack = JSONObject()
                    .put("t", "ack")
                    .put("op", "controlPanelSet")
                    .put("ok", true)
                if (msg.has("id")) ack.put("id", msg.opt("id"))
                if (msg.has("nonce")) ack.put("nonce", msg.opt("nonce"))
                client.sendText(ack.toString())
                bumpAndBroadcastControlPanel()
            }
            "screenBootstrap" -> {
                val result = delegate.handleScreenBootstrap(msg)
                val reply = JSONObject(result.body.toString())
                    .put("t", "screenBootstrap")
                if (msg.has("nonce")) reply.put("nonce", msg.opt("nonce"))
                client.sendText(reply.toString())
            }
        }
    }

    private fun buildWsHelloJson(): JSONObject = JSONObject()
        .put("t", "hello")
        .put("host", delegate.getHostName())
        .put("desktop", true)
        .put("running", 0)
        .put("v", 3)
        .put("udpPort", delegate.getUdpPort())
        .put("addrs", JSONArray(delegate.getReachableUrls()))
        .put("heartbeat", true)
        .put("platform", "android")
        .put("capabilities", androidCapabilitiesJson(includeSpeech = true))
        .put("recoveryPeers", JSONArray())
        .put(
            "providers",
            JSONObject()
                .put("codex", false)
                .put("claude", false)
                .put("antigravity", false)
                .put("grok", false),
        )

    private data class WsFrame(val opcode: Int, val payload: ByteArray)

    private fun readWsFrame(inp: InputStream): WsFrame? {
        val b0 = inp.read()
        if (b0 < 0) return null
        val b1 = inp.read()
        if (b1 < 0) return null
        val opcode = b0 and 0x0F
        val masked = (b1 and 0x80) != 0
        var len = (b1 and 0x7F).toLong()
        if (len == 126L) {
            val hi = inp.read()
            val lo = inp.read()
            if (hi < 0 || lo < 0) throw EOFException()
            len = ((hi shl 8) or lo).toLong()
        } else if (len == 127L) {
            val buf = ByteArray(8)
            readFully(inp, buf, 0, 8)
            var acc = 0L
            for (i in 0 until 8) acc = (acc shl 8) or (buf[i].toLong() and 0xFFL)
            len = acc
        }
        if (len < 0L || len > MAX_WS_PAYLOAD_BYTES) {
            throw IOException("WS frame too large: $len")
        }
        val mask = if (masked) ByteArray(4).also { readFully(inp, it, 0, 4) } else null
        val payload = ByteArray(len.toInt())
        if (payload.isNotEmpty()) {
            readFully(inp, payload, 0, payload.size)
            if (mask != null) {
                for (i in payload.indices) {
                    payload[i] = (payload[i].toInt() xor mask[i and 3].toInt()).toByte()
                }
            }
        }
        return WsFrame(opcode, payload)
    }

    private class WsClient(
        private val sock: Socket,
        private val out: OutputStream,
    ) {
        private val writeLock = Any()
        private val closed = AtomicBoolean(false)

        fun sendText(text: String): Boolean =
            sendFrame(WS_OP_TEXT, text.toByteArray(StandardCharsets.UTF_8))

        fun sendPing(): Boolean = sendFrame(WS_OP_PING, EMPTY_BYTES)

        fun sendPong(payload: ByteArray): Boolean = sendFrame(WS_OP_PONG, payload)

        fun sendClose(): Boolean = sendFrame(WS_OP_CLOSE, EMPTY_BYTES)

        private fun sendFrame(opcode: Int, payload: ByteArray): Boolean {
            if (closed.get()) return false
            synchronized(writeLock) {
                if (closed.get()) return false
                return try {
                    val len = payload.size
                    val hdr = ByteArrayOutputStream(10)
                    hdr.write(0x80 or (opcode and 0x0F))
                    when {
                        len <= 125 -> hdr.write(len)
                        len <= 65_535 -> {
                            hdr.write(126)
                            hdr.write((len ushr 8) and 0xFF)
                            hdr.write(len and 0xFF)
                        }
                        else -> {
                            hdr.write(127)
                            val l = len.toLong()
                            for (shift in 56 downTo 0 step 8) {
                                hdr.write(((l ushr shift) and 0xFFL).toInt())
                            }
                        }
                    }
                    out.write(hdr.toByteArray())
                    if (len > 0) out.write(payload)
                    out.flush()
                    true
                } catch (_: IOException) {
                    false
                }
            }
        }

        fun close() {
            if (closed.compareAndSet(false, true)) {
                runCatching { sock.close() }
            }
        }
    }

    private fun writeJsonResponse(
        out: OutputStream,
        status: Int,
        json: JSONObject,
        origin: String?,
        extraHeaders: Map<String, String> = emptyMap(),
    ) {
        writeResponse(
            out = out,
            status = status,
            contentType = "application/json; charset=utf-8",
            body = json.toString().toByteArray(StandardCharsets.UTF_8),
            origin = origin,
            extraHeaders = extraHeaders,
        )
    }

    private fun writeTextResponse(
        out: OutputStream,
        status: Int,
        text: String,
        origin: String?,
    ) {
        writeResponse(
            out = out,
            status = status,
            contentType = "text/plain; charset=utf-8",
            body = text.toByteArray(StandardCharsets.UTF_8),
            origin = origin,
        )
    }

    private fun writeResponse(
        out: OutputStream,
        status: Int,
        contentType: String?,
        body: ByteArray,
        origin: String?,
        extraHeaders: Map<String, String> = emptyMap(),
    ) {
        val sb = StringBuilder(256)
        sb.append("HTTP/1.1 ").append(status).append(' ').append(reasonPhrase(status)).append("\r\n")
        if (contentType != null) {
            sb.append("Content-Type: ").append(contentType).append("\r\n")
        }
        sb.append("Content-Length: ").append(body.size).append("\r\n")
        sb.append("Connection: close\r\n")
        if (!origin.isNullOrBlank()) {
            sb.append("Access-Control-Allow-Origin: ").append(sanitizeHeaderValue(origin)).append("\r\n")
            sb.append("Vary: Origin\r\n")
        }
        for ((k, v) in extraHeaders) {
            sb.append(k).append(": ").append(v).append("\r\n")
        }
        sb.append("\r\n")
        out.write(sb.toString().toByteArray(StandardCharsets.ISO_8859_1))
        if (body.isNotEmpty()) {
            out.write(body)
        }
        out.flush()
    }

    companion object {
        private const val TAG = "FastControlHostHttp"
        private const val MAX_TOTAL_CONNS = 64
        private const val MAX_PER_PEER_CONNS = 16
        private const val HTTP_READ_TIMEOUT_MS = 15_000
        private const val WS_READ_TIMEOUT_MS = 45_000
        private const val MAX_REQUEST_LINE_BYTES = 8192
        private const val MAX_HEADER_LINE_BYTES = 4096
        private const val MAX_HEADERS_BYTES = 16_384
        private const val MAX_HEADERS_COUNT = 64
        private const val MAX_WS_PAYLOAD_BYTES = 65_536L
        private const val MAX_CLIPBOARD_TEXT_BYTES = 262_144
        private const val MAX_CLIPBOARD_IMAGE_BYTES = 1_887_436
        private const val PAIR_CODE_TTL_MS = 300_000L
        private const val MAX_PAIR_CODE_ATTEMPTS = 5

        private const val WS_OP_TEXT = 0x1
        private const val WS_OP_CLOSE = 0x8
        private const val WS_OP_PING = 0x9
        private const val WS_OP_PONG = 0xA
        private const val WS_GUID = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"

        private val EMPTY_BYTES = ByteArray(0)
        private val CORS_PREFLIGHT_HEADERS = linkedMapOf(
            "Access-Control-Allow-Methods" to "GET, HEAD, POST, DELETE, OPTIONS",
            "Access-Control-Allow-Headers" to "Authorization, Content-Type, X-File-Name, Range, If-Range, If-None-Match",
            "Access-Control-Allow-Private-Network" to "true",
            "Access-Control-Max-Age" to "600",
        )

        internal fun androidCapabilitiesJson(includeSpeech: Boolean): JSONObject = JSONObject()
            .put("agents", false)
            .put("screen", true)
            .put("gui", false)
            .put("voice", false)
            .put("clipboard", true)
            .put("freefall", false)
            .apply {
                if (includeSpeech) put("speech", JSONArray())
            }

        private fun computeWsAccept(key: String): String {
            val digest = MessageDigest.getInstance("SHA-1")
                .digest((key + WS_GUID).toByteArray(StandardCharsets.ISO_8859_1))
            return Base64.getEncoder().encodeToString(digest)
        }

        private fun constantTimeEquals(a: String, b: String): Boolean =
            MessageDigest.isEqual(
                a.toByteArray(StandardCharsets.UTF_8),
                b.toByteArray(StandardCharsets.UTF_8),
            )

        private fun parseJsonObject(bytes: ByteArray): JSONObject? {
            if (bytes.isEmpty()) return JSONObject()
            return runCatching { JSONObject(String(bytes, StandardCharsets.UTF_8)) }.getOrNull()
        }

        private fun parseQuery(raw: String): Map<String, String> {
            if (raw.isEmpty()) return emptyMap()
            val map = LinkedHashMap<String, String>()
            for (part in raw.split('&')) {
                if (part.isEmpty()) continue
                val eq = part.indexOf('=')
                val rk = if (eq >= 0) part.substring(0, eq) else part
                val rv = if (eq >= 0) part.substring(eq + 1) else ""
                val k = runCatching { URLDecoder.decode(rk, StandardCharsets.UTF_8.name()) }.getOrDefault(rk)
                val v = runCatching { URLDecoder.decode(rv, StandardCharsets.UTF_8.name()) }.getOrDefault(rv)
                if (k.isNotEmpty() && !map.containsKey(k)) map[k] = v
            }
            return map
        }

        private fun readAsciiLine(inp: InputStream, maxLen: Int): String? {
            val out = ByteArrayOutputStream(128)
            var seenAny = false
            while (true) {
                val b = inp.read()
                if (b < 0) return if (seenAny) out.toString(StandardCharsets.ISO_8859_1.name()) else null
                seenAny = true
                if (b == '\n'.code) break
                if (b != '\r'.code) {
                    if (out.size() >= maxLen) throw IOException("Line exceeds $maxLen bytes")
                    out.write(b)
                }
            }
            return out.toString(StandardCharsets.ISO_8859_1.name())
        }

        private fun readFully(inp: InputStream, dst: ByteArray, offset: Int, len: Int) {
            var pos = offset
            var rem = len
            while (rem > 0) {
                val n = inp.read(dst, pos, rem)
                if (n < 0) throw EOFException("Unexpected EOF")
                pos += n
                rem -= n
            }
        }

        private fun sanitizeHeaderValue(value: String): String =
            value.replace("\r", "").replace("\n", "").trim()

        private fun reasonPhrase(status: Int): String = when (status) {
            200 -> "OK"
            204 -> "No Content"
            400 -> "Bad Request"
            401 -> "Unauthorized"
            404 -> "Not Found"
            409 -> "Conflict"
            413 -> "Payload Too Large"
            415 -> "Unsupported Media Type"
            431 -> "Request Header Fields Too Large"
            500 -> "Internal Server Error"
            503 -> "Service Unavailable"
            else -> "OK"
        }
    }
}
