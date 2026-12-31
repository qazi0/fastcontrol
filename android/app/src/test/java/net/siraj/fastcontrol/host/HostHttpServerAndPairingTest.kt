package net.siraj.fastcontrol.host

import net.siraj.fastcontrol.QrPairingParser
import org.json.JSONObject
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertTrue
import org.junit.Test
import java.io.BufferedInputStream
import java.io.ByteArrayOutputStream
import java.io.InputStream
import java.net.HttpURLConnection
import java.net.InetAddress
import java.net.Socket
import java.net.URL
import java.nio.charset.StandardCharsets
import java.security.MessageDigest
import java.util.Base64

class HostHttpServerAndPairingTest {

    private class FakeDelegate(
        private val token: String = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef",
        private val pin: String = "a".repeat(64),
    ) : HostControlDelegate {
        var autoSyncClipboard = true
        var clipboardText = "initial-clip"
        var lastAction = ""
        var lastActionEnabled: Boolean? = null
        var sessionDeleted = false
        var lastBootstrapDevice = ""
        var revokedKey = ""
        var incomingConnections = 0

        override fun getHostName(): String = "Galaxy A73"
        override fun getBearerToken(): String = token
        override fun getTlsPinHex(): String = pin
        override fun isTlsEnabled(): Boolean = true
        override fun getHttpPort(): Int = 8787
        override fun getUdpPort(): Int = 47910
        override fun getReachableUrls(): List<String> = listOf("https://192.168.1.50:8787", "https://100.80.1.2:8787")
        override fun getUdpEndpoints(): List<HostEndpointInfo> = listOf(
            HostEndpointInfo("192.168.1.50", 47910, "lan"),
            HostEndpointInfo("100.80.1.2", 47910, "tailscale"),
        )

        override fun getControlPanelJson(rev: Long): JSONObject = JSONObject()
            .put("t", "controlPanel")
            .put("rev", rev)
            .put("host", getHostName())
            .put("platform", "android")
            .put("urls", org.json.JSONArray(getReachableUrls()))
            .put("capabilities", HostHttpServer.androidCapabilitiesJson(includeSpeech = true))
            .put("settings", JSONObject().put("autoSyncClipboard", autoSyncClipboard))

        override fun applyControlPanelPatch(patch: JSONObject): JSONObject {
            if (patch.has("autoSyncClipboard")) {
                autoSyncClipboard = patch.optBoolean("autoSyncClipboard", autoSyncClipboard)
            }
            return getControlPanelJson(0L)
        }

        override fun handleScreenBootstrap(body: JSONObject): HostHttpActionResult {
            lastBootstrapDevice = body.optString("deviceName")
            return HostHttpActionResult(
                200,
                JSONObject()
                    .put("available", true)
                    .put("udpPort", 47910)
                    .put("hostName", getHostName())
                    .put("platform", "android")
                    .put("registered", true),
            )
        }

        override fun handleScreenSessionDelete(): JSONObject {
            sessionDeleted = true
            return JSONObject().put("ok", true).put("streaming", false)
        }

        override fun handleScreenDeviceRevoke(clientX25519PkB64: String): HostHttpActionResult {
            revokedKey = clientX25519PkB64
            return HostHttpActionResult(200, JSONObject().put("ok", true).put("revoked", true))
        }

        override fun getDisplayDimensions(): Pair<Int, Int> = 1080 to 2400
        override fun handleGetClipboardText(): String = clipboardText
        override fun handleSetClipboardText(text: String, paste: Boolean): Boolean {
            clipboardText = text
            return true
        }

        override fun handleSetClipboardImage(bytes: ByteArray, mimeType: String, paste: Boolean): Boolean = true

        override fun handleAndroidAction(actionName: String, enabled: Boolean?): HostHttpActionResult {
            if (actionName == "unknown") {
                return HostHttpActionResult(400, JSONObject().put("ok", false))
            }
            lastAction = actionName
            lastActionEnabled = enabled
            return HostHttpActionResult(200, JSONObject().put("ok", true).put("action", actionName))
        }

        override fun onIncomingConnection() {
            incomingConnections++
        }
    }

    private data class Resp(val code: Int, val body: String, val headers: Map<String, List<String>>)

    private fun http(
        port: Int,
        method: String,
        path: String,
        token: String? = null,
        origin: String? = null,
        contentType: String = "application/json",
        body: ByteArray? = null,
    ): Resp {
        val conn = URL("http://127.0.0.1:$port$path").openConnection() as HttpURLConnection
        conn.requestMethod = method
        conn.connectTimeout = 3000
        conn.readTimeout = 3000
        if (token != null) conn.setRequestProperty("Authorization", "Bearer $token")
        if (origin != null) conn.setRequestProperty("Origin", origin)
        if (body != null) {
            conn.doOutput = true
            conn.setRequestProperty("Content-Type", contentType)
            conn.outputStream.use { it.write(body) }
        }
        val code = conn.responseCode
        val stream = if (code >= 400) conn.errorStream else conn.inputStream
        val text = stream?.use { it.readBytes().toString(StandardCharsets.UTF_8) }.orEmpty()
        val hdrs = conn.headerFields
        conn.disconnect()
        return Resp(code, text, hdrs)
    }

    @Test
    fun exercisesAllHttpEndpointsCorsAuthSingleUsePairingAndWebSocket() {
        val delegate = FakeDelegate()
        val token = delegate.getBearerToken()
        val server = HostHttpServer(delegate, bindAddress = InetAddress.getByName("127.0.0.1"))
        server.start(0, sslContext = null)
        try {
            val port = server.boundPort
            assertTrue(port > 0)

            // 1. Auth enforcement
            val badAuth = http(port, "GET", "/auth", token = "wrong")
            assertEquals(401, badAuth.code)
            assertEquals("bad token", badAuth.body)

            assertEquals(204, http(port, "GET", "/auth", token = token).code)
            assertEquals(204, http(port, "GET", "/auth?t=$token").code)

            // 2. CORS preflight (raw socket so JDK HttpURLConnection does not strip Origin)
            Socket("127.0.0.1", port).use { sock ->
                sock.soTimeout = 3000
                val rawReq = "OPTIONS /api/control-panel HTTP/1.1\r\n" +
                    "Host: 127.0.0.1:$port\r\n" +
                    "Origin: https://app.local\r\n\r\n"
                sock.getOutputStream().write(rawReq.toByteArray(StandardCharsets.ISO_8859_1))
                sock.getOutputStream().flush()
                val rawHdr = readHttpHeaders(BufferedInputStream(sock.getInputStream()))
                assertTrue("204 preflight", rawHdr.startsWith("HTTP/1.1 204"))
                assertTrue("CORS origin echoed", rawHdr.contains("Access-Control-Allow-Origin: https://app.local"))
                assertTrue("Private network allowed", rawHdr.contains("Access-Control-Allow-Private-Network: true"))
            }

            // 3. GET /pairing
            val pairing = http(port, "GET", "/pairing", token = token)
            assertEquals(200, pairing.code)
            val pairingJson = JSONObject(pairing.body)
            assertEquals("android", pairingJson.getString("platform"))
            assertEquals(47910, pairingJson.getInt("udpPort"))
            assertFalse(pairingJson.getJSONObject("capabilities").getBoolean("agents"))
            assertTrue(pairingJson.getJSONObject("capabilities").getBoolean("screen"))

            // 4. Single-use 6-digit pairing code + unauthed exchange + replay rejection
            val codeResp = http(port, "POST", "/api/pair/code", token = token, body = ByteArray(0))
            assertEquals(200, codeResp.code)
            val code = JSONObject(codeResp.body).getString("code")
            assertEquals(6, code.length)

            val exchangeBody = JSONObject().put("code", code).toString().toByteArray()
            val ex1 = http(port, "POST", "/api/pair/exchange", body = exchangeBody)
            assertEquals(200, ex1.code)
            val ex1Json = JSONObject(ex1.body)
            assertTrue(ex1Json.getBoolean("ok"))
            assertEquals(token, ex1Json.getString("token"))
            assertEquals("android", ex1Json.getString("platform"))

            val ex2 = http(port, "POST", "/api/pair/exchange", body = exchangeBody)
            assertEquals(401, ex2.code)

            // 5. Control panel + settings patch
            val cp1 = JSONObject(http(port, "GET", "/api/control-panel", token = token).body)
            assertEquals("android", cp1.getString("platform"))
            val cpUrls = cp1.getJSONArray("urls")
            assertEquals(2, cpUrls.length())
            assertEquals("https://192.168.1.50:8787", cpUrls.getString(0))
            assertEquals("https://100.80.1.2:8787", cpUrls.getString(1))
            assertTrue("onIncomingConnection fired for cold wake protection", delegate.incomingConnections > 0)
            val patchResp = http(
                port,
                "POST",
                "/api/control-panel/settings",
                token = token,
                body = JSONObject().put("autoSyncClipboard", false).toString().toByteArray(),
            )
            assertEquals(200, patchResp.code)
            assertFalse(delegate.autoSyncClipboard)
            assertTrue(JSONObject(patchResp.body).getLong("rev") > cp1.getLong("rev"))

            // 6. Screen bootstrap, session delete, revoke, windows, focus
            val bs = http(
                port,
                "POST",
                "/api/screen/bootstrap",
                token = token,
                body = JSONObject().put("deviceName", "MacBook Pro").toString().toByteArray(),
            )
            assertEquals(200, bs.code)
            assertEquals("MacBook Pro", delegate.lastBootstrapDevice)
            assertEquals("android", JSONObject(bs.body).getString("platform"))

            assertEquals(200, http(port, "DELETE", "/api/screen/session", token = token).code)
            assertTrue(delegate.sessionDeleted)

            val rev = http(
                port,
                "POST",
                "/api/screen/devices/revoke",
                token = token,
                body = JSONObject().put("clientX25519Pk", "abc123").toString().toByteArray(),
            )
            assertEquals(200, rev.code)
            assertEquals("abc123", delegate.revokedKey)

            val wins = JSONObject(http(port, "GET", "/api/screen/windows", token = token).body)
            assertEquals(1080, wins.getInt("displayWidth"))
            assertEquals(2400, wins.getInt("displayHeight"))
            assertEquals(0, wins.getJSONArray("windows").length())
            assertEquals(200, http(port, "POST", "/api/screen/focus", token = token, body = ByteArray(0)).code)

            // 7. Clipboard GET/POST
            val clipPost = http(
                port,
                "POST",
                "/api/clipboard?paste=1",
                token = token,
                contentType = "text/plain",
                body = "copied from mac".toByteArray(),
            )
            assertEquals(200, clipPost.code)
            assertTrue(JSONObject(clipPost.body).getBoolean("pasted"))
            val clipGet = http(port, "GET", "/api/clipboard", token = token)
            assertEquals(200, clipGet.code)
            assertEquals("copied from mac", clipGet.body)

            // 8. Android action
            val act = http(
                port,
                "POST",
                "/api/android/action",
                token = token,
                body = JSONObject().put("action", "screen_off").put("enabled", true).toString().toByteArray(),
            )
            assertEquals(200, act.code)
            assertEquals("screen_off", delegate.lastAction)
            assertEquals(true, delegate.lastActionEnabled)

            // 9. RFC 6455 WebSocket upgrade + hello + ping/pong
            verifyWebSocketHandshakeAndPing(port, token)
        } finally {
            server.stop()
        }
    }

    private fun verifyWebSocketHandshakeAndPing(port: Int, token: String) {
        Socket("127.0.0.1", port).use { sock ->
            sock.soTimeout = 3000
            val wsKey = Base64.getEncoder().encodeToString("0123456789abcdef".toByteArray())
            val req = "GET /ws?t=$token HTTP/1.1\r\n" +
                "Host: 127.0.0.1:$port\r\n" +
                "Upgrade: websocket\r\n" +
                "Connection: Upgrade\r\n" +
                "Sec-WebSocket-Key: $wsKey\r\n" +
                "Sec-WebSocket-Version: 13\r\n\r\n"
            val out = sock.getOutputStream()
            out.write(req.toByteArray(StandardCharsets.ISO_8859_1))
            out.flush()

            val inp = BufferedInputStream(sock.getInputStream())
            val headerBlock = readHttpHeaders(inp)
            assertTrue("101 upgrade", headerBlock.startsWith("HTTP/1.1 101"))
            val expectedAccept = Base64.getEncoder().encodeToString(
                MessageDigest.getInstance("SHA-1")
                    .digest((wsKey + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11").toByteArray(StandardCharsets.ISO_8859_1)),
            )
            assertTrue("Sec-WebSocket-Accept matches", headerBlock.contains(expectedAccept))

            // Read server's immediate hello text frame
            val helloJson = JSONObject(readUnmaskedServerTextFrame(inp))
            assertEquals("hello", helloJson.getString("t"))
            assertEquals("android", helloJson.getString("platform"))
            assertTrue(helloJson.getBoolean("desktop"))
            assertFalse(helloJson.getJSONObject("capabilities").getBoolean("agents"))
            assertTrue(helloJson.getJSONObject("capabilities").getBoolean("screen"))

            // Send masked client ping JSON and expect pong
            sendMaskedClientTextFrame(out, """{"op":"ping"}""")
            val pongJson = JSONObject(readUnmaskedServerTextFrame(inp))
            assertEquals("pong", pongJson.getString("t"))
        }
    }

    private fun readHttpHeaders(inp: InputStream): String {
        val out = ByteArrayOutputStream()
        var state = 0
        while (true) {
            val b = inp.read()
            if (b < 0) break
            out.write(b)
            state = when {
                state == 0 && b == '\r'.code -> 1
                state == 1 && b == '\n'.code -> 2
                state == 2 && b == '\r'.code -> 3
                state == 3 && b == '\n'.code -> break
                else -> 0
            }
        }
        return out.toString(StandardCharsets.ISO_8859_1.name())
    }

    private fun readUnmaskedServerTextFrame(inp: InputStream): String {
        val b0 = inp.read()
        val b1 = inp.read()
        assertEquals(0x81, b0)
        var len = b1 and 0x7F
        if (len == 126) {
            len = (inp.read() shl 8) or inp.read()
        }
        val buf = ByteArray(len)
        var off = 0
        while (off < len) {
            val n = inp.read(buf, off, len - off)
            assertTrue(n > 0)
            off += n
        }
        return String(buf, StandardCharsets.UTF_8)
    }

    private fun sendMaskedClientTextFrame(out: java.io.OutputStream, text: String) {
        val payload = text.toByteArray(StandardCharsets.UTF_8)
        val mask = byteArrayOf(0x11, 0x22, 0x33, 0x44)
        out.write(0x81)
        out.write(0x80 or payload.size)
        out.write(mask)
        for (i in payload.indices) {
            out.write((payload[i].toInt() xor mask[i and 3].toInt()) and 0xFF)
        }
        out.flush()
    }

    @Test
    fun pairingUriRoundTripsThroughQrPairingParserAndIncludesAndroidMetadata() {
        val pin = "0123456789abcdef".repeat(4)
        val uri = HostNetworkAddresses.buildPairingUri(
            urls = listOf("https://192.168.1.42:8787", "https://100.80.12.34:8787"),
            token = "tok_secret_value_123456",
            hostName = "Galaxy A73",
            pinHex = pin,
        )
        assertTrue(uri.length <= 2048)
        assertTrue(uri.contains("platform=android"))

        val parsed = QrPairingParser.parsePairingQr(uri)
        assertNotNull(parsed)
        assertEquals("https://192.168.1.42:8787", parsed!!.url)
        assertEquals("tok_secret_value_123456", parsed.token)
        assertEquals("Galaxy A73", parsed.name)
        assertEquals(pin, parsed.pin)
        assertEquals(listOf("https://100.80.12.34:8787"), parsed.alts)
    }

    @Test
    fun nsdTxtAttributesAndTier2AspectFitMatchContract() {
        val txt = HostNsdAdvertiser.buildTxtAttributes(
            HostNsdAdvertiser.AdvertiseConfig(
                hostName = "Galaxy A73",
                httpPort = 8787,
                udpPort = 47910,
                useTls = true,
                token = "sample-token",
            ),
        )
        assertEquals("android", txt["platform"])
        assertEquals("0", txt["agents"])
        assertEquals("1", txt["screen"])
        assertEquals("0", txt["voice"])
        assertEquals("47910", txt["udp_port"])
        assertEquals("3", txt["v"])
        assertEquals("1", txt["tls"])
        assertEquals(12, txt["fp"]?.length)
        assertFalse(txt.containsKey("ts"))

        val txtWithTs = HostNsdAdvertiser.buildTxtAttributes(
            HostNsdAdvertiser.AdvertiseConfig(
                hostName = "Galaxy A73",
                httpPort = 8787,
                udpPort = 47910,
                useTls = true,
                token = "sample-token",
                tailscaleIp = "100.92.137.5",
            ),
        )
        assertEquals("100.92.137.5", txtWithTs["ts"])

        val txtWithLanRejected = HostNsdAdvertiser.buildTxtAttributes(
            HostNsdAdvertiser.AdvertiseConfig(
                hostName = "Galaxy A73",
                httpPort = 8787,
                udpPort = 47910,
                useTls = true,
                token = "sample-token",
                tailscaleIp = "192.168.1.16",
            ),
        )
        assertFalse(txtWithLanRejected.containsKey("ts"))

        // Native (0, 0) preserves full physical display pixels without arbitrary 2560 cap
        assertEquals(1080 to 2400, Tier2MediaProjectionBackend.fitAspectBoundingBox(1080, 2400, 0, 0))
        assertEquals(1440 to 3120, Tier2MediaProjectionBackend.fitAspectBoundingBox(1440, 3120, 0, 0))
        assertEquals(3840 to 2160, Tier2MediaProjectionBackend.fitAspectBoundingBox(3840, 2160, 0, 0))
        assertEquals(5120 to 2880, Tier2MediaProjectionBackend.fitAspectBoundingBox(5120, 2880, 0, 0))

        // Hardware VideoCapabilities ceiling clamps Native only when physical exceeds hardware cap
        assertEquals(
            3840 to 2160,
            Tier2MediaProjectionBackend.fitAspectBoundingBox(5120, 2880, 0, 0, hwMaxW = 3840, hwMaxH = 2160),
        )

        // Orientation-aware landscape viewer presets (1080p / 1600p) must NOT crush portrait phones
        assertEquals(864 to 1920, Tier2MediaProjectionBackend.fitAspectBoundingBox(1080, 2400, 1920, 1080))
        assertEquals(1080 to 2400, Tier2MediaProjectionBackend.fitAspectBoundingBox(1080, 2400, 2560, 1600))
        assertEquals(1920 to 864, Tier2MediaProjectionBackend.fitAspectBoundingBox(2400, 1080, 1920, 1080))

        // Portrait 1080x2400 capped to 1200x1200 -> preserves aspect ratio cleanly
        val (pw, ph) = Tier2MediaProjectionBackend.fitAspectBoundingBox(1080, 2400, 1200, 1200)
        assertEquals(540, pw)
        assertEquals(1200, ph)

        // Landscape 2400x1080 capped to 2400x2400 -> exact native dimensions preserved
        val (lw, lh) = Tier2MediaProjectionBackend.fitAspectBoundingBox(2400, 1080, 2400, 2400)
        assertEquals(2400, lw)
        assertEquals(1080, lh)
    }

    @Test
    fun openWebSocketsDoNotStarveHttpEndpoints() {
        val delegate = FakeDelegate()
        val token = delegate.getBearerToken()
        val server = HostHttpServer(delegate, bindAddress = InetAddress.getByName("127.0.0.1"))
        server.start(0, sslContext = null)
        val openSockets = ArrayList<Socket>()
        try {
            val port = server.boundPort
            // Open 15 concurrent WebSockets (leaving room under MAX_PER_PEER_CONNS=16 for HTTP)
            for (i in 0 until 15) {
                val sock = Socket("127.0.0.1", port)
                sock.soTimeout = 3000
                openSockets.add(sock)
                val wsKey = Base64.getEncoder().encodeToString(("0123456789abcd" + "%02d".format(i)).toByteArray())
                val req = "GET /ws?t=$token HTTP/1.1\r\n" +
                    "Host: 127.0.0.1:$port\r\n" +
                    "Upgrade: websocket\r\n" +
                    "Connection: Upgrade\r\n" +
                    "Sec-WebSocket-Key: $wsKey\r\n" +
                    "Sec-WebSocket-Version: 13\r\n\r\n"
                sock.getOutputStream().write(req.toByteArray(StandardCharsets.ISO_8859_1))
                sock.getOutputStream().flush()
                val inp = BufferedInputStream(sock.getInputStream())
                val hdr = readHttpHeaders(inp)
                assertTrue("WS #$i upgraded", hdr.startsWith("HTTP/1.1 101"))
                assertEquals("hello", JSONObject(readUnmaskedServerTextFrame(inp)).getString("t"))
            }
            // HTTP requests must still respond promptly while all 15 WebSockets remain open.
            assertEquals(204, http(port, "GET", "/auth", token = token).code)
            assertEquals(200, http(port, "GET", "/api/control-panel", token = token).code)
        } finally {
            openSockets.forEach { runCatching { it.close() } }
            server.stop()
        }
    }
}
