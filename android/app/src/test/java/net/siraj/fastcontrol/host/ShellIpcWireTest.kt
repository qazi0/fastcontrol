package net.siraj.fastcontrol.host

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
import java.nio.file.Files
import java.net.InetAddress
import java.net.ServerSocket
import java.nio.ByteBuffer
import java.util.concurrent.CountDownLatch
import java.util.concurrent.TimeUnit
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
        // Stale delta detection thresholds (including JVM 0-clock safety).
        assertFalse(ShellDaemonClient.isStaleDeltaFrame(0L, 1_000_000L))
        assertFalse(ShellDaemonClient.isStaleDeltaFrame(1_050_000L, 1_000_000L))
        assertFalse(ShellDaemonClient.isStaleDeltaFrame(1_080_000L, 1_000_000L))
        assertTrue(ShellDaemonClient.isStaleDeltaFrame(1_080_001L, 1_000_000L))
        assertTrue(ShellDaemonClient.isStaleDeltaFrame(1_250_000L, 1_000_000L))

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
}
