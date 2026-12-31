package net.siraj.fastcontrol.host

import net.siraj.fastcontrol.bridge.MdConstants
import net.siraj.fastcontrol.host.shell.ShellProtocol
import net.siraj.fastcontrol.session.ScreenCryptoProvider
import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test
import java.io.ByteArrayInputStream
import java.io.ByteArrayOutputStream
import java.io.File
import java.io.IOException
import java.io.OutputStream
import java.nio.file.Files
import java.net.InetAddress
import java.net.ServerSocket
import java.nio.ByteBuffer
import java.util.concurrent.CountDownLatch
import java.util.concurrent.Executor
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicReference

/**
 * Verifies exact byte-for-byte wire compatibility between our app-side ShellIpcWire codec
 * and the UID-2000 daemon's ShellProtocol codec across every frame type.
 */
class ShellIpcWireTest {

    @Test
    fun helloAndHelloAckCrossCodecCompatibility() {
        val secret = ByteArray(32) { (it * 7 + 3).toByte() }
        val encodedHello = ShellIpcWire.encodeHello(secret, probeOnly = true)
        val decodedHello = ShellProtocol.decodeHello(encodedHello)
        assertEquals(ShellProtocol.PROTOCOL_VERSION, decodedHello.clientVersion)
        assertEquals(ShellProtocol.HELLO_FLAG_PROBE_ONLY, decodedHello.flags)
        assertArrayEquals(secret, decodedHello.secret)

        // Daemon encodes S2C_HELLO_ACK -> app decodes it cleanly (including locked byte & UTF-8 model)
        val ackWire = ShellProtocol.encodeHelloAck(
            ShellProtocol.HelloAckMsg(
                daemonVersion = 1,
                apiLevel = 36,
                capabilities = ShellProtocol.CAP_VIDEO_H264 or ShellProtocol.CAP_VIDEO_HEVC or
                    ShellProtocol.CAP_INPUT_INJECT or ShellProtocol.CAP_SCREEN_POWER_OFF,
                displayWidth = 1080,
                displayHeight = 2400,
                rotation = 1,
                screenIsOn = true,
                physicalScreenOff = true,
                locked = true,
                maxRefreshHz = 120,
                deviceName = "SM-A736B",
            ),
        )
        val decodedAck = ShellIpcWire.decodeHelloAck(ackWire)
        assertEquals(1, decodedAck.daemonVer)
        assertEquals(36, decodedAck.apiLevel)
        assertEquals(1080, decodedAck.dispW)
        assertEquals(2400, decodedAck.dispH)
        assertEquals(1, decodedAck.rotation)
        assertTrue(decodedAck.screenIsOn)
        assertTrue(decodedAck.physicalScreenOff)
        assertTrue(decodedAck.locked)
        assertEquals(120, decodedAck.maxRefreshHz)
        assertEquals("SM-A736B", decodedAck.deviceName)
        assertTrue(decodedAck.supportsHevc)
        assertTrue(decodedAck.supportsH264)
        assertTrue(decodedAck.supportsScreenOff)

        // Empty deviceName (exact 24-byte HELLO_ACK) must also decode cleanly.
        val emptyNameAck = ShellProtocol.encodeHelloAck(
            ShellProtocol.HelloAckMsg(1, 35, 0, 1080, 2400, 0, true, false, false, 60, ""),
        )
        assertEquals(24, emptyNameAck.size)
        val decodedEmpty = ShellIpcWire.decodeHelloAck(emptyNameAck)
        assertEquals("", decodedEmpty.deviceName)
        assertFalse(decodedEmpty.locked)
    }

    @Test
    fun displayInfoVideoAudioAndInputCrossCodecCompatibility() {
        val dispWire = ShellProtocol.encodeDisplayInfo(
            ShellProtocol.DisplayInfoMsg(
                displayWidth = 2400,
                displayHeight = 1080,
                rotation = 3,
                screenIsOn = true,
                physicalScreenOff = false,
                locked = true,
                maxRefreshHz = 120,
                densityDpi = 420,
            ),
        )
        val disp = ShellIpcWire.decodeDisplayInfo(dispWire)
        assertEquals(2400, disp.dispW)
        assertEquals(1080, disp.dispH)
        assertEquals(3, disp.rotation)
        assertTrue(disp.screenIsOn)
        assertFalse(disp.physicalScreenOff)
        assertTrue(disp.locked)
        assertEquals(120, disp.maxRefreshHz)
        assertEquals(420, disp.densityDpi)

        // Video frame written by ShellProtocol.FrameWriter -> read by ShellIpcWire
        val baos = ByteArrayOutputStream()
        val writer = ShellProtocol.FrameWriter(baos)
        val sps = byteArrayOf(0, 0, 0, 1, 0x67, 0x42, 0x00, 0x1E)
        val idr = byteArrayOf(0, 0, 0, 1, 0x65, 0x88.toByte(), 0x01)
        writer.writeVideoFrame(
            frameId = 42,
            ptsUs = 123_456_789L,
            width = 1080,
            height = 2400,
            codec = ShellProtocol.CODEC_H264,
            flags = ShellProtocol.VIDEO_FLAG_KEYFRAME or ShellProtocol.VIDEO_FLAG_CONFIG,
            rotation = 0,
            prefix = sps,
            data = idr,
            dataOffset = 0,
            dataLength = idr.size,
        )
        val pcm = ByteArray(960) { (it and 0xFF).toByte() }
        writer.writeAudioFrame(
            seq = 7,
            ptsUs = 987_654L,
            sampleRate = 48_000,
            channels = 2,
            format = ShellProtocol.AUDIO_FMT_PCM16,
            frameSamples = 240,
            pcmData = pcm,
            offset = 0,
            length = pcm.size,
        )

        val inp = ByteArrayInputStream(baos.toByteArray())
        val (t1, p1) = ShellIpcWire.readFrame(inp)
        assertEquals(ShellIpcWire.S2C_VIDEO_FRAME, t1)
        val vf = ShellIpcWire.decodeVideoFrame(p1)
        assertEquals(42, vf.frameId)
        assertEquals(123_456_789L, vf.ptsUs)
        assertEquals(1080, vf.width)
        assertEquals(2400, vf.height)
        assertEquals(ShellProtocol.CODEC_H264, vf.codec)
        assertEquals(3, vf.flags)
        assertArrayEquals(sps + idr, vf.annexB)

        val (t2, p2) = ShellIpcWire.readFrame(inp)
        assertEquals(ShellIpcWire.S2C_AUDIO_FRAME, t2)
        val af = ShellIpcWire.decodeAudioFrame(p2)
        assertEquals(7, af.seq)
        assertEquals(987_654L, af.ptsUs)
        assertEquals(48_000, af.sampleRate)
        assertEquals(2, af.channels)
        assertEquals(1, af.format)
        assertEquals(240, af.frameSamples)
        assertArrayEquals(pcm, af.pcm16)

        // Input / control commands encoded by app -> decoded by daemon ShellProtocol
        // Native (0, 0) + 65 Mbps passes through ShellIpcWire -> ShellProtocol untouched
        val vsNative = ShellProtocol.decodeVideoStart(
            ShellIpcWire.encodeVideoStart(0, 0, 120, 65_000_000, ShellProtocol.CODEC_HEVC, true, false),
        )
        assertEquals(0, vsNative.maxWidth)
        assertEquals(0, vsNative.maxHeight)
        assertEquals(120, vsNative.targetFps)
        assertEquals(65_000_000, vsNative.bitrateBps)

        val vs = ShellProtocol.decodeVideoStart(
            ShellIpcWire.encodeVideoStart(1080, 2400, 120, 24_000_000, ShellProtocol.CODEC_HEVC, true, false),
        )
        assertEquals(1080, vs.maxWidth)
        assertEquals(2400, vs.maxHeight)
        assertEquals(120, vs.targetFps)
        assertEquals(24_000_000, vs.bitrateBps)
        assertEquals(ShellProtocol.CODEC_HEVC, vs.codec)
        assertEquals(ShellProtocol.VIDEO_START_FLAG_LOW_LATENCY, vs.flags)

        val touch = ShellProtocol.decodeTouch(ShellIpcWire.encodeTouch(ShellIpcWire.TOUCH_DOWN, 0, 12345, 54321, 65535))
        assertEquals(ShellProtocol.TOUCH_DOWN, touch.action)
        assertEquals(12345, touch.normX)
        assertEquals(54321, touch.normY)

        val scroll = ShellProtocol.decodeScroll(ShellIpcWire.encodeScroll(32768, 32768, -12, 48, 2))
        assertEquals(-12, scroll.dxPx)
        assertEquals(48, scroll.dyPx)
        assertEquals(2, scroll.phase)

        val key = ShellProtocol.decodeKey(ShellIpcWire.encodeKey(ShellIpcWire.KEY_DOWN, 0, 29, 0x1000))
        assertEquals(29, key.androidKeycode)
        assertEquals(0x1000, key.androidMetastate)

        val act = ShellProtocol.decodeAction(ShellIpcWire.encodeAction(ShellIpcWire.ACTION_SCREEN_OFF, 2))
        assertEquals(ShellProtocol.ACTION_SCREEN_OFF, act.actionId)
        assertEquals(2, act.arg)

        val clip = ShellProtocol.decodeClipboardSet(ShellIpcWire.encodeClipboardSet("hello host", paste = true))
        assertTrue(clip.paste)
        assertEquals("hello host", clip.text)
    }

    @Test(expected = IOException::class)
    fun rejectsBadMagicFrame() {
        val bad = byteArrayOf(0x00, 0x00, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00)
        ShellIpcWire.readFrame(ByteArrayInputStream(bad))
    }

    @Test
    fun loopbackTcpClientProbeAndOneShotRoundTripWithShellProtocolServer() {
        val secret = ByteArray(32) { (it * 13 + 5).toByte() }
        val ss = ServerSocket(0, 4, InetAddress.getByName("127.0.0.1"))
        val serverThread = Thread {
            try {
                // Handle 2 connections: probe + clipboard read
                for (i in 0 until 2) {
                    ss.accept().use { sock ->
                        val inp = sock.getInputStream()
                        val out = sock.getOutputStream()
                        val helloFrame = ShellProtocol.readFrame(inp) ?: return@use
                        val hello = ShellProtocol.decodeHello(helloFrame.payload)
                        if (!ShellProtocol.constantTimeEquals(hello.secret, secret)) {
                            ShellProtocol.writeFrame(out, ShellProtocol.S2C_ERROR, ShellProtocol.encodeError(ShellProtocol.ERR_AUTH, "bad"))
                            return@use
                        }
                        val ack = ShellProtocol.HelloAckMsg(
                            daemonVersion = 1,
                            apiLevel = 36,
                            capabilities = ShellProtocol.CAP_VIDEO_H264 or ShellProtocol.CAP_INPUT_INJECT,
                            displayWidth = 1080,
                            displayHeight = 2400,
                            rotation = 0,
                            screenIsOn = true,
                            physicalScreenOff = false,
                            locked = false,
                            maxRefreshHz = 120,
                            deviceName = "SM-A736B",
                        )
                        ShellProtocol.writeFrame(out, ShellProtocol.S2C_HELLO_ACK, ShellProtocol.encodeHelloAck(ack))
                        if (i == 1) {
                            val req = ShellProtocol.readFrame(inp) ?: return@use
                            if (req.msgType == ShellProtocol.C2S_CLIPBOARD_GET) {
                                ShellProtocol.writeFrame(
                                    out,
                                    ShellProtocol.S2C_CLIPBOARD_DATA,
                                    ShellProtocol.encodeClipboardData(0, "loopback-ok"),
                                )
                            }
                        }
                    }
                }
            } catch (_: Throwable) {
            }
        }.apply { isDaemon = true; start() }

        try {
            val client = ShellDaemonClient(ipcHost = "127.0.0.1", ipcPort = ss.localPort)
            val ack = client.probe(secret)
            assertEquals("SM-A736B", ack?.deviceName)
            assertEquals(120, ack?.maxRefreshHz)
            assertEquals("loopback-ok", client.readClipboardOneShot(secret))
        } finally {
            runCatching { ss.close() }
            runCatching { serverThread.join(1_000L) }
        }
    }

    @Test
    fun directBufferZeroCopyVideoDeliveryAndStaleDeltaDetection() {
        // Stale delta detection thresholds (150 ms default + JVM 0-clock safety).
        assertFalse(ShellDaemonClient.isStaleDeltaFrame(0L, 1_000_000L))
        assertFalse(ShellDaemonClient.isStaleDeltaFrame(1_080_000L, 1_000_000L))
        assertFalse(ShellDaemonClient.isStaleDeltaFrame(1_150_000L, 1_000_000L))
        assertTrue(ShellDaemonClient.isStaleDeltaFrame(1_150_001L, 1_000_000L))
        assertTrue(ShellDaemonClient.isStaleDeltaFrame(1_300_000L, 1_000_000L))

        // Verify high refresh targets (90 / 240 fps) encode cleanly through ShellIpcWire.
        val vs90 = ShellProtocol.decodeVideoStart(
            ShellIpcWire.encodeVideoStart(0, 0, 90, 24_000_000, ShellProtocol.CODEC_HEVC, true, false),
        )
        assertEquals(90, vs90.targetFps)
        val vs240 = ShellProtocol.decodeVideoStart(
            ShellIpcWire.encodeVideoStart(0, 0, 240, 36_000_000, ShellProtocol.CODEC_HEVC, true, false),
        )
        assertEquals(240, vs240.targetFps)

        val secret = ByteArray(32) { (it * 19 + 1).toByte() }
        val expectedSps = byteArrayOf(0, 0, 0, 1, 0x40, 0x01, 0x0C)
        val expectedIdr = byteArrayOf(0, 0, 0, 1, 0x26, 0x01, 0xAF.toByte(), 0x11)
        val ss = ServerSocket(0, 4, InetAddress.getByName("127.0.0.1"))
        val serverThread = Thread {
            try {
                ss.accept().use { sock ->
                    val inp = sock.getInputStream()
                    val out = sock.getOutputStream()
                    val hello = ShellProtocol.decodeHello(ShellProtocol.readFrame(inp)!!.payload)
                    assertArrayEquals(secret, hello.secret)
                    val ack = ShellProtocol.HelloAckMsg(1, 36, ShellProtocol.CAP_VIDEO_HEVC, 1080, 2400, 0, true, false, false, 60, "SM-A736B")
                    val writer = ShellProtocol.FrameWriter(out)
                    writer.writeFrame(ShellProtocol.S2C_HELLO_ACK, ShellProtocol.encodeHelloAck(ack))
                    writer.writeVideoFrame(
                        frameId = 99,
                        ptsUs = 555_000L,
                        width = 1080,
                        height = 2400,
                        codec = ShellProtocol.CODEC_HEVC,
                        flags = ShellProtocol.VIDEO_FLAG_KEYFRAME or ShellProtocol.VIDEO_FLAG_CONFIG,
                        rotation = 0,
                        prefix = expectedSps,
                        data = expectedIdr,
                        dataOffset = 0,
                        dataLength = expectedIdr.size,
                    )
                    // Hold socket briefly until client reads and disconnects.
                    runCatching { Thread.sleep(250L) }
                }
            } catch (_: Throwable) {
            }
        }.apply { isDaemon = true; start() }

        val gotDirect = CountDownLatch(1)
        val directIsDirect = AtomicReference(false)
        val directOffset = AtomicReference(-1)
        val directBytes = AtomicReference<ByteArray?>(null)
        val directMeta = AtomicReference<Triple<Int, Long, Int>?>(null)

        val client = ShellDaemonClient(ipcHost = "127.0.0.1", ipcPort = ss.localPort)
        try {
            val ack = client.connect(
                secret,
                object : ShellDaemonListener {
                    override fun onVideoFrame(frame: ShellVideoFrame) = Unit
                    override fun onVideoFrameDirect(
                        directBuf: ByteBuffer,
                        offset: Int,
                        length: Int,
                        frameId: Int,
                        ptsUs: Long,
                        width: Int,
                        height: Int,
                        codec: Int,
                        flags: Int,
                        rotation: Int,
                    ) {
                        directIsDirect.set(directBuf.isDirect)
                        directOffset.set(offset)
                        val out = ByteArray(length)
                        val dup = directBuf.duplicate()
                        dup.position(offset)
                        dup.limit(offset + length)
                        dup.get(out)
                        directBytes.set(out)
                        directMeta.set(Triple(frameId, ptsUs, flags))
                        gotDirect.countDown()
                    }
                    override fun onAudioFrame(frame: ShellAudioFrame) = Unit
                    override fun onDisplayInfo(info: ShellDisplayInfo) = Unit
                    override fun onClipboardData(source: Int, text: String) = Unit
                    override fun onError(code: Int, message: String) = Unit
                    override fun onDisconnected() = Unit
                },
            )
            assertEquals("SM-A736B", ack?.deviceName)
            assertTrue("Direct video callback fired", gotDirect.await(2L, TimeUnit.SECONDS))
            assertEquals(true, directIsDirect.get())
            assertEquals(20, directOffset.get())
            assertArrayEquals(expectedSps + expectedIdr, directBytes.get())
            assertEquals(Triple(99, 555_000L, 3), directMeta.get())
        } finally {
            client.disconnect()
            runCatching { ss.close() }
            runCatching { serverThread.join(1_000L) }
        }
    }

    @Test
    fun shellSecretRotationAcrossHostIdentityStoreInstancesRefreshesImmediately() {
        val dir = Files.createTempDirectory("fc-host-store-test").toFile()
        val passthroughCrypto = object : ScreenCryptoProvider {
            override fun encrypt(plaintext: ByteArray): ByteArray = plaintext.copyOf()
            override fun decrypt(blob: ByteArray): ByteArray = blob.copyOf()
        }
        try {
            val serviceStore = HostIdentityStore(
                storeDir = dir,
                externalFilesDirProvider = { null },
                crypto = passthroughCrypto,
                udpSeedGenerator = { ByteArray(64) { 1 } },
            )
            val receiverStore = HostIdentityStore(
                storeDir = dir,
                externalFilesDirProvider = { null },
                crypto = passthroughCrypto,
                udpSeedGenerator = { ByteArray(64) { 1 } },
            )

            val secret1Hex = "11".repeat(32)
            val secret2Hex = "22".repeat(32)
            serviceStore.saveShellIpcSecretHex(secret1Hex)
            assertArrayEquals(ByteArray(32) { 0x11 }, serviceStore.loadShellIpcSecretBytes())

            // Simulate HostShellBootstrapReceiver writing rotated secret via a separate instance
            // and calling invalidateShellSecretCache() (same-ms write on release APK with no extFile).
            receiverStore.saveShellIpcSecretHex(secret2Hex)
            serviceStore.invalidateShellSecretCache()
            assertArrayEquals(ByteArray(32) { 0x22 }, serviceStore.loadShellIpcSecretBytes())

            // Also verify mtime-based reload even without explicit invalidate call.
            val secret3Hex = "33".repeat(32)
            receiverStore.saveShellIpcSecretHex(secret3Hex)
            val secFile = File(dir, "host_secrets.enc")
            secFile.setLastModified(secFile.lastModified() + 2_000L)
            assertArrayEquals(ByteArray(32) { 0x33 }, serviceStore.loadShellIpcSecretBytes())
        } finally {
            dir.listFiles()?.forEach { it.delete() }
            dir.delete()
        }
    }

    @Test
    fun writeFrameCombinesHeaderAndPayloadIntoSingleWriteCall() {
        val raw = ByteArrayOutputStream()
        val writeCalls = AtomicInteger(0)
        val countingOut = object : OutputStream() {
            override fun write(b: Int) {
                writeCalls.incrementAndGet()
                raw.write(b)
            }

            override fun write(b: ByteArray, off: Int, len: Int) {
                writeCalls.incrementAndGet()
                raw.write(b, off, len)
            }
        }
        val payload = ShellIpcWire.encodeScroll(32768, 16384, -8, 24, 2)
        ShellIpcWire.writeFrame(countingOut, ShellIpcWire.C2S_INPUT_SCROLL, payload)
        assertEquals("Header + payload must emit in a single write() call", 1, writeCalls.get())

        val frame = ShellProtocol.readFrame(ByteArrayInputStream(raw.toByteArray()))
        assertEquals(ShellProtocol.C2S_INPUT_SCROLL, frame?.msgType)
        val decoded = ShellProtocol.decodeScroll(frame!!.payload)
        assertEquals(32768, decoded.normX)
        assertEquals(16384, decoded.normY)
        assertEquals(-8, decoded.dxPx)
        assertEquals(24, decoded.dyPx)
        assertEquals(2, decoded.phase)
    }

    @Test
    fun hostInputCoalescerCoalescesMovesAndScrollsWhilePreservingDiscreteOrder() {
        val pendingRuns = ArrayList<Runnable>()
        val manualExecutor = Executor { r -> pendingRuns.add(r) }
        val events = ArrayList<String>()

        val coalescer = HostInputCoalescer(
            executor = manualExecutor,
            onMouse = { action, button, x, y -> events.add("M:$action:$button:$x,$y") },
            onScroll = { dx, dy, phase -> events.add("S:$dx,$dy:$phase") },
        )

        coalescer.enqueueMouse(MdConstants.MOUSE_DOWN, MdConstants.BTN_LEFT, 100, 200)
        coalescer.enqueueMouse(MdConstants.MOUSE_MOVE_ABS, MdConstants.BTN_LEFT, 110, 210)
        coalescer.enqueueMouse(MdConstants.MOUSE_MOVE_ABS, MdConstants.BTN_LEFT, 120, 220)
        coalescer.enqueueMouse(MdConstants.MOUSE_MOVE_ABS, MdConstants.BTN_LEFT, 150, 260)
        coalescer.enqueueMouse(MdConstants.MOUSE_UP, MdConstants.BTN_LEFT, 150, 260)
        coalescer.enqueueScroll(0, 10, MdConstants.SCROLL_PHASE_BEGAN)
        coalescer.enqueueScroll(1, 12, MdConstants.SCROLL_PHASE_CHANGED)
        coalescer.enqueueScroll(-2, 18, MdConstants.SCROLL_PHASE_CHANGED)
        coalescer.enqueueScroll(3, 5, MdConstants.SCROLL_PHASE_CHANGED)
        coalescer.enqueueScroll(0, 0, MdConstants.SCROLL_PHASE_ENDED)
        coalescer.enqueueMouse(MdConstants.MOUSE_MOVE_REL, MdConstants.BTN_NONE, 4, -3)
        coalescer.enqueueMouse(MdConstants.MOUSE_MOVE_REL, MdConstants.BTN_NONE, 6, -7)
        coalescer.enqueueTask(priority = true) { events.add("IDR") }

        assertEquals("Single drain task scheduled for entire burst", 1, pendingRuns.size)
        pendingRuns.removeAt(0).run()

        assertEquals(
            listOf(
                "IDR",
                "M:${MdConstants.MOUSE_DOWN}:${MdConstants.BTN_LEFT}:100,200",
                "M:${MdConstants.MOUSE_MOVE_ABS}:${MdConstants.BTN_LEFT}:150,260",
                "M:${MdConstants.MOUSE_UP}:${MdConstants.BTN_LEFT}:150,260",
                "S:0,10:${MdConstants.SCROLL_PHASE_BEGAN}",
                "S:2,35:${MdConstants.SCROLL_PHASE_CHANGED}",
                "S:0,0:${MdConstants.SCROLL_PHASE_ENDED}",
                "M:${MdConstants.MOUSE_MOVE_REL}:${MdConstants.BTN_NONE}:10,-10",
            ),
            events,
        )
    }

    @Test
    fun abrBitrateClampPreservesLanQualityFloorAndAllowsSevereLossDrop() {
        assertEquals(24_000, AndroidHostService.clampAbrBitrateKbps(24_000))
        assertEquals(36_000, AndroidHostService.clampAbrBitrateKbps(48_000))
        assertEquals(10_000, AndroidHostService.clampAbrBitrateKbps(7_500))
        assertEquals(10_000, AndroidHostService.clampAbrBitrateKbps(4_001))
        assertEquals(4_000, AndroidHostService.clampAbrBitrateKbps(4_000))
        assertEquals(2_500, AndroidHostService.clampAbrBitrateKbps(2_500))
        assertEquals(500, AndroidHostService.clampAbrBitrateKbps(100))

        // Proportional LAN floor on 2.4 GHz (max=14_000 -> floor=8_400; max=10_000 -> floor=6_000)
        assertEquals(8_400, AndroidHostService.clampAbrBitrateKbps(7_000, lanFloorKbps = 8_400, maxKbps = 14_000))
        assertEquals(14_000, AndroidHostService.clampAbrBitrateKbps(24_000, lanFloorKbps = 8_400, maxKbps = 14_000))
        assertEquals(3_500, AndroidHostService.clampAbrBitrateKbps(3_500, lanFloorKbps = 8_400, maxKbps = 14_000))
        assertEquals(6_000, AndroidHostService.clampAbrBitrateKbps(5_000, lanFloorKbps = 6_000, maxKbps = 10_000))
    }

    @Test
    fun wifiLinkBudgetAdaptsToBandAndPhySpeed() {
        // 2.4 GHz 58 Mbps (Galaxy A73 active 2.4G link) -> 12 Mbps start, 14 Mbps cap, 8.4 Mbps floor
        val b24Good = AndroidHostService.computeWifiLinkBudget(frequencyMhz = 2437, linkSpeedMbps = 58, isWifi = true)
        assertEquals(12_000, b24Good.defaultBitrateKbps)
        assertEquals(14_000, b24Good.maxBitrateKbps)
        assertEquals(8_400, b24Good.lanFloorKbps)
        assertEquals(12_000, AndroidHostService.resolveInitialBitrateKbps(24_000, b24Good))
        assertEquals(9_000, AndroidHostService.resolveInitialBitrateKbps(9_000, b24Good))

        // 2.4 GHz 39 Mbps (weak PHY <= 45 Mbps) -> 8 Mbps start, 10 Mbps cap, 6 Mbps floor
        val b24Weak = AndroidHostService.computeWifiLinkBudget(frequencyMhz = 2437, linkSpeedMbps = 39, isWifi = true)
        assertEquals(8_000, b24Weak.defaultBitrateKbps)
        assertEquals(10_000, b24Weak.maxBitrateKbps)
        assertEquals(6_000, b24Weak.lanFloorKbps)
        assertEquals(8_000, AndroidHostService.resolveInitialBitrateKbps(24_000, b24Weak))

        // 5 GHz 150 Mbps (moderate PHY 91..250 Mbps) -> 18 Mbps start, 24 Mbps cap, 10 Mbps floor
        val b5Mod = AndroidHostService.computeWifiLinkBudget(frequencyMhz = 5180, linkSpeedMbps = 150, isWifi = true)
        assertEquals(18_000, b5Mod.defaultBitrateKbps)
        assertEquals(24_000, b5Mod.maxBitrateKbps)
        assertEquals(10_000, b5Mod.lanFloorKbps)
        assertEquals(18_000, AndroidHostService.resolveInitialBitrateKbps(24_000, b5Mod))

        // 5 GHz 866 Mbps (strong PHY > 250 Mbps) -> full 24 Mbps start, 36 Mbps cap, 10 Mbps floor
        val b5Strong = AndroidHostService.computeWifiLinkBudget(frequencyMhz = 5180, linkSpeedMbps = 866, isWifi = true)
        assertEquals(24_000, b5Strong.defaultBitrateKbps)
        assertEquals(36_000, b5Strong.maxBitrateKbps)
        assertEquals(10_000, b5Strong.lanFloorKbps)
        assertEquals(24_000, AndroidHostService.resolveInitialBitrateKbps(24_000, b5Strong))
        assertEquals(32_000, AndroidHostService.resolveInitialBitrateKbps(32_000, b5Strong))

        // Null / unknown / Ethernet -> full 24 Mbps start, 36 Mbps cap, 10 Mbps floor
        val bUnknown = AndroidHostService.computeWifiLinkBudget(frequencyMhz = 0, linkSpeedMbps = 0, isWifi = false)
        assertEquals(24_000, bUnknown.defaultBitrateKbps)
        assertEquals(36_000, bUnknown.maxBitrateKbps)
        assertEquals(10_000, bUnknown.lanFloorKbps)
        val bWifiUnknown = AndroidHostService.computeWifiLinkBudget(frequencyMhz = 0, linkSpeedMbps = 0, isWifi = true)
        assertEquals(24_000, bWifiUnknown.defaultBitrateKbps)
        assertEquals(36_000, bWifiUnknown.maxBitrateKbps)
    }

    @Test
    fun shutdownDaemonSendsHelloAndC2sShutdown() {
        val secret = ByteArray(32) { (it * 3 + 9).toByte() }
        val ss = ServerSocket(0, 4, InetAddress.getByName("127.0.0.1"))
        val sawShutdown = AtomicBoolean(false)
        val sawProbeFlag = AtomicBoolean(true)
        val serverThread = Thread {
            try {
                ss.accept().use { sock ->
                    val inp = sock.getInputStream()
                    val out = sock.getOutputStream()
                    val hello = ShellProtocol.decodeHello(ShellProtocol.readFrame(inp)!!.payload)
                    assertArrayEquals(secret, hello.secret)
                    sawProbeFlag.set((hello.flags and ShellProtocol.HELLO_FLAG_PROBE_ONLY) != 0)
                    val ack = ShellProtocol.HelloAckMsg(1, 36, 0, 1080, 2400, 0, true, false, false, 120, "SM-A736B")
                    ShellProtocol.writeFrame(out, ShellProtocol.S2C_HELLO_ACK, ShellProtocol.encodeHelloAck(ack))
                    val cmd = ShellProtocol.readFrame(inp)
                    if (cmd?.msgType == ShellProtocol.C2S_SHUTDOWN) {
                        sawShutdown.set(true)
                    }
                }
            } catch (_: Throwable) {
            }
        }.apply { isDaemon = true; start() }

        try {
            val client = ShellDaemonClient(ipcHost = "127.0.0.1", ipcPort = ss.localPort)
            assertTrue(client.shutdownDaemon(secret))
            serverThread.join(1_000L)
            assertFalse("C2S_SHUTDOWN must use full session hello (not probeOnly)", sawProbeFlag.get())
            assertTrue("Server received C2S_SHUTDOWN", sawShutdown.get())
        } finally {
            runCatching { ss.close() }
        }
    }

    @Test
    fun directUdpWireCodecsAndBlockingRpcRoundTrip() {
        val secret = ByteArray(32) { (it * 11 + 7).toByte() }
        val seed64 = ByteArray(64) { (it + 1).toByte() }
        val xpk = ByteArray(32) { (it + 33).toByte() }
        val epk = ByteArray(32) { (it + 65).toByte() }

        // Verify exact 0x40..0x45 & 0xA0..0xA1 LE binary layouts matching #366/#367 contract.
        val startBytes = ShellIpcWire.encodeUdpStart(
            port = 47910,
            maxBitrateKbps = 14_000,
            defaultBitrateKbps = 12_000,
            lanFloorKbps = 8_400,
            seed64 = seed64,
            hostName = "SM-A736B",
            clients = listOf(ShellUdpClientEntry(xpk, epk, "Work Mac")),
        )
        val bb = ByteBuffer.wrap(startBytes).order(java.nio.ByteOrder.LITTLE_ENDIAN)
        assertEquals(47910, bb.short.toInt() and 0xFFFF)
        assertEquals(14_000, bb.int)
        assertEquals(12_000, bb.int)
        assertEquals(8_400, bb.int)
        val gotSeed = ByteArray(64).also { bb.get(it) }
        assertArrayEquals(seed64, gotSeed)
        val hnLen = bb.short.toInt() and 0xFFFF
        val hn = ByteArray(hnLen).also { bb.get(it) }.toString(Charsets.UTF_8)
        assertEquals("SM-A736B", hn)
        assertEquals(1, bb.short.toInt() and 0xFFFF)
        val gotX = ByteArray(32).also { bb.get(it) }
        val gotE = ByteArray(32).also { bb.get(it) }
        assertArrayEquals(xpk, gotX)
        assertArrayEquals(epk, gotE)
        val cnLen = bb.short.toInt() and 0xFFFF
        assertEquals("Work Mac", ByteArray(cnLen).also { bb.get(it) }.toString(Charsets.UTF_8))
        assertEquals(0, bb.remaining())

        // Verify S2C_UDP_ACK (0xA0) and S2C_UDP_STATE (0xA1) decode cleanly.
        val errBytes = "ok".toByteArray(Charsets.UTF_8)
        val ackRaw = ByteBuffer.allocate(12 + errBytes.size).order(java.nio.ByteOrder.LITTLE_ENDIAN)
            .put(ShellIpcWire.C2S_UDP_UPSERT_CLIENT.toByte())
            .put(1.toByte())
            .putLong(42L)
            .putShort(errBytes.size.toShort())
            .put(errBytes)
            .array()
        val decodedAck = ShellIpcWire.decodeUdpAck(ackRaw)
        assertEquals(ShellIpcWire.C2S_UDP_UPSERT_CLIENT, decodedAck.reqOp)
        assertTrue(decodedAck.ok)
        assertEquals(42L, decodedAck.value)
        assertEquals("ok", decodedAck.error)

        val ipB = "192.168.1.101".toByteArray(Charsets.UTF_8)
        val nmB = "M5-MacBook-Pro".toByteArray(Charsets.UTF_8)
        val stateRaw = ByteBuffer.allocate(22 + ipB.size + nmB.size).order(java.nio.ByteOrder.LITTLE_ENDIAN)
            .put(MdConstants.STATE_CONNECTED.toByte())
            .put(1.toByte())
            .put(MdConstants.CODEC_HEVC.toByte())
            .put(0.toByte())
            .putShort(1080.toShort())
            .putShort(2400.toShort())
            .putShort(895.toShort())
            .putInt(12_000)
            .putInt(5_400)
            .putShort(ipB.size.toShort()).put(ipB)
            .putShort(nmB.size.toShort()).put(nmB)
            .array()
        val decodedState = ShellIpcWire.decodeUdpState(stateRaw)
        assertEquals(MdConstants.STATE_CONNECTED, decodedState.state)
        assertTrue(decodedState.streaming)
        assertEquals(MdConstants.CODEC_HEVC, decodedState.codec)
        assertEquals(1080, decodedState.width)
        assertEquals(2400, decodedState.height)
        assertEquals(895, decodedState.fpsX10)
        assertEquals(12_000, decodedState.bitrateKbps)
        assertEquals(5_400, decodedState.rttUs)
        assertEquals("192.168.1.101", decodedState.peerIp)
        assertEquals("M5-MacBook-Pro", decodedState.peerName)

        // End-to-end loopback RPC test for START -> UPSERT -> BUDGET -> STATE -> CLIP_IMG -> STOP.
        val ss = ServerSocket(0, 4, InetAddress.getByName("127.0.0.1"))
        val stateLatch = CountDownLatch(1)
        val imgLatch = CountDownLatch(1)
        val gotState = AtomicReference<ShellUdpState?>(null)
        val gotImgPaste = AtomicBoolean(false)

        val serverThread = Thread {
            try {
                ss.accept().use { sock ->
                    val inp = sock.getInputStream()
                    val out = sock.getOutputStream()
                    val hello = ShellProtocol.decodeHello(ShellProtocol.readFrame(inp)!!.payload)
                    assertArrayEquals(secret, hello.secret)
                    val ack = ShellProtocol.HelloAckMsg(
                        1, 36, ShellIpcWire.CAP_INPROCESS_UDP or ShellProtocol.CAP_VIDEO_HEVC,
                        1080, 2400, 0, true, false, false, 120, "SM-A736B",
                    )
                    ShellProtocol.writeFrame(out, ShellProtocol.S2C_HELLO_ACK, ShellProtocol.encodeHelloAck(ack))

                    fun sendAck(op: Int, ok: Boolean, value: Long) {
                        val p = ByteBuffer.allocate(12).order(java.nio.ByteOrder.LITTLE_ENDIAN)
                            .put(op.toByte()).put((if (ok) 1 else 0).toByte()).putLong(value).putShort(0).array()
                        ShellProtocol.writeFrame(out, ShellIpcWire.S2C_UDP_ACK, p)
                    }

                    while (true) {
                        val frame = ShellProtocol.readFrame(inp) ?: break
                        when (frame.msgType) {
                            ShellIpcWire.C2S_UDP_START -> {
                                sendAck(ShellIpcWire.C2S_UDP_START, true, 47910L)
                                ShellProtocol.writeFrame(out, ShellIpcWire.S2C_UDP_STATE, stateRaw)
                                ShellProtocol.writeFrame(out, ShellIpcWire.S2C_UDP_CLIPBOARD_IMAGE, byteArrayOf(1, 0x89.toByte(), 0x50, 0x4E, 0x47))
                            }
                            ShellIpcWire.C2S_UDP_UPSERT_CLIENT -> sendAck(ShellIpcWire.C2S_UDP_UPSERT_CLIENT, true, 77L)
                            ShellIpcWire.C2S_UDP_SET_LINK_BUDGET -> sendAck(ShellIpcWire.C2S_UDP_SET_LINK_BUDGET, true, 0L)
                            ShellIpcWire.C2S_UDP_REMOVE_CLIENT -> sendAck(ShellIpcWire.C2S_UDP_REMOVE_CLIENT, true, 0L)
                            ShellIpcWire.C2S_UDP_DISCONNECT_PEER -> sendAck(ShellIpcWire.C2S_UDP_DISCONNECT_PEER, true, 0L)
                            ShellIpcWire.C2S_UDP_STOP -> {
                                sendAck(ShellIpcWire.C2S_UDP_STOP, true, 0L)
                                break
                            }
                        }
                    }
                }
            } catch (_: Throwable) {
            }
        }.apply { isDaemon = true; start() }

        val client = ShellDaemonClient(ipcHost = "127.0.0.1", ipcPort = ss.localPort)
        try {
            val helloAck = client.connect(
                secret,
                object : ShellDaemonListener {
                    override fun onVideoFrame(frame: ShellVideoFrame) = Unit
                    override fun onAudioFrame(frame: ShellAudioFrame) = Unit
                    override fun onDisplayInfo(info: ShellDisplayInfo) = Unit
                    override fun onClipboardData(source: Int, text: String) = Unit
                    override fun onDirectUdpState(state: ShellUdpState) {
                        gotState.set(state)
                        stateLatch.countDown()
                    }
                    override fun onDirectUdpClipboardImage(imageBytes: ByteArray, paste: Boolean) {
                        gotImgPaste.set(paste && imageBytes.size == 4)
                        imgLatch.countDown()
                    }
                    override fun onError(code: Int, message: String) = Unit
                    override fun onDisconnected() = Unit
                },
            )
            assertTrue(helloAck?.supportsInprocessUdp == true)

            val rStart = client.startDirectUdp(47910, 14_000, 12_000, 8_400, seed64, "SM-A736B", listOf(ShellUdpClientEntry(xpk, epk, "Work Mac")))
            assertTrue(rStart?.ok == true)
            assertEquals(47910L, rStart?.value)

            assertTrue(stateLatch.await(2L, TimeUnit.SECONDS))
            assertEquals("M5-MacBook-Pro", gotState.get()?.peerName)
            assertTrue(imgLatch.await(2L, TimeUnit.SECONDS))
            assertTrue(gotImgPaste.get())

            val rUpsert = client.upsertDirectUdpClient(xpk, epk, "Dev Mac")
            assertTrue(rUpsert?.ok == true)
            assertEquals(77L, rUpsert?.value)

            assertTrue(client.setDirectUdpLinkBudget(8_000, 10_000, 6_000)?.ok == true)
            assertTrue(client.removeDirectUdpClient(xpk)?.ok == true)
            assertTrue(client.disconnectDirectUdpPeer()?.ok == true)
            assertTrue(client.stopDirectUdp()?.ok == true)
        } finally {
            client.disconnect()
            runCatching { ss.close() }
            runCatching { serverThread.join(1_000L) }
        }
    }
}
