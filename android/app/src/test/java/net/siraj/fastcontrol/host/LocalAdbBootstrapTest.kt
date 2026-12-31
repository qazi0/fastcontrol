package net.siraj.fastcontrol.host

import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test
import java.io.ByteArrayInputStream
import java.io.DataInputStream
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.util.Base64

class LocalAdbBootstrapTest {

    @Test
    fun spake2ConstantsMatchBoringSslExactly() {
        val mHex = Spake2Ed25519.encodePoint(Spake2Ed25519.POINT_M).toHex()
        val nHex = Spake2Ed25519.encodePoint(Spake2Ed25519.POINT_N).toHex()
        assertEquals("5ada7e4bf6ddd9adb6626d32131c6b5c51a1e347a3478f53cfcf441b88eed12e", mHex)
        assertEquals("10e3df0ae37d8e7a99b5fe74b44672103dbddcbd06af680d71329a11693bc778", nHex)

        // Round-trip encode/decode of M, N, and Ed25519 base point B.
        val mDec = Spake2Ed25519.decodePoint(Spake2Ed25519.encodePoint(Spake2Ed25519.POINT_M))
        val nDec = Spake2Ed25519.decodePoint(Spake2Ed25519.encodePoint(Spake2Ed25519.POINT_N))
        val bDec = Spake2Ed25519.decodePoint(Spake2Ed25519.encodePoint(Spake2Ed25519.BASE_B))
        assertEquals(Spake2Ed25519.POINT_M, mDec)
        assertEquals(Spake2Ed25519.POINT_N, nDec)
        assertEquals(Spake2Ed25519.BASE_B, bDec)
    }

    @Test
    fun spake2AliceBobAgreementAndAeadRoundTrip() {
        val password = ("123456".toByteArray(Charsets.UTF_8)) + ByteArray(64) { (it * 7 + 3).toByte() }
        val alice = Spake2Ed25519(Spake2Ed25519.Role.ALICE)
        val bob = Spake2Ed25519(Spake2Ed25519.Role.BOB)

        val aliceMsg = alice.generateMessage(password)
        val bobMsg = bob.generateMessage(password)
        assertEquals(32, aliceMsg.size)
        assertEquals(32, bobMsg.size)

        val aliceKey = alice.processMessage(bobMsg)
        val bobKey = bob.processMessage(aliceMsg)
        assertNotNull(aliceKey)
        assertNotNull(bobKey)
        assertArrayEquals(aliceKey, bobKey)

        // Simulate AOSP 8192-byte PeerInfo exchange in both directions with sequential LE nonces.
        val peerInfo = ByteArray(8192).also {
            it[0] = 0
            "fastcontrol@android".toByteArray(Charsets.UTF_8).copyInto(it, 1)
        }
        val ct1 = alice.encrypt(peerInfo)
        assertNotNull(ct1)
        assertEquals(8192 + 16, ct1!!.size)
        val pt1 = bob.decrypt(ct1)
        assertArrayEquals(peerInfo, pt1)

        val ct2 = bob.encrypt("server-peer-info".toByteArray(Charsets.UTF_8))
        assertNotNull(ct2)
        val pt2 = alice.decrypt(ct2!!)
        assertEquals("server-peer-info", String(pt2!!, Charsets.UTF_8))

        alice.clear()
        bob.clear()
    }

    @Test
    fun spake2WrongPasswordFailsAeadDecryption() {
        val alice = Spake2Ed25519(Spake2Ed25519.Role.ALICE)
        val bob = Spake2Ed25519(Spake2Ed25519.Role.BOB)

        val aliceMsg = alice.generateMessage("123456".toByteArray(Charsets.UTF_8))
        val bobMsg = bob.generateMessage("654321".toByteArray(Charsets.UTF_8))

        val aliceKey = alice.processMessage(bobMsg)
        val bobKey = bob.processMessage(aliceMsg)
        assertNotNull(aliceKey)
        assertNotNull(bobKey)
        assertFalse(aliceKey!!.contentEquals(bobKey!!))

        val ct = alice.encrypt("secret-peer-info".toByteArray(Charsets.UTF_8))!!
        assertNull(bob.decrypt(ct))
    }

    @Test
    fun localAdbKeyGeneratesValidSelfSignedCertAndAndroidPubKey() {
        val key = LocalAdbKey.generate("fastcontrol@android")
        key.certificate.verify(key.publicKey)
        assertEquals("X.509", key.certificate.type)
        assertEquals("SHA256withRSA", key.certificate.sigAlgName)

        // Verify Android ADB RSAPublicKey wire format: "<base64(524 bytes)> fastcontrol@android\0".
        assertEquals(0.toByte(), key.adbPublicKeyBytes.last())
        val text = String(key.adbPublicKeyBytes, 0, key.adbPublicKeyBytes.size - 1, Charsets.UTF_8)
        val spaceIdx = text.indexOf(' ')
        assertTrue(spaceIdx > 0)
        assertEquals("fastcontrol@android", text.substring(spaceIdx + 1))

        val rawStruct = Base64.getDecoder().decode(text.substring(0, spaceIdx))
        assertEquals(524, rawStruct.size)
        val buf = ByteBuffer.wrap(rawStruct).order(ByteOrder.LITTLE_ENDIAN)
        assertEquals(64, buf.int) // 2048-bit modulus = 64 uint32 words
        val n0inv = buf.int.toLong() and 0xFFFFFFFFL
        val mod0 = buf.int.toLong() and 0xFFFFFFFFL
        // Montgomery invariant: n0inv * mod[0] === -1 (mod 2^32)
        assertEquals(0xFFFFFFFFL, (n0inv * mod0) and 0xFFFFFFFFL)
        buf.position(520)
        assertEquals(65537, buf.int)

        // Reconstruct from encoded PKCS#8 + X.509 keys preserves identical ADB public key bytes.
        val reloaded = LocalAdbKey.fromEncoded(key.privateKey.encoded, key.publicKey.encoded)
        assertArrayEquals(key.adbPublicKeyBytes, reloaded.adbPublicKeyBytes)
    }

    @Test
    fun adbPacketWireRoundTripAndTlsZeroCrc() {
        val pkt = AdbPacket.fromString(AdbProtocol.A_OPEN, 1, 0, "shell:id")
        val wire = pkt.toWire()
        val parsed = AdbPacket.readFrom(DataInputStream(ByteArrayInputStream(wire)))
        assertEquals(AdbProtocol.A_OPEN, parsed.command)
        assertEquals(1, parsed.arg0)
        assertEquals(0, parsed.arg1)
        assertEquals("shell:id\u0000", String(parsed.data!!, Charsets.UTF_8))

        // Zero out CRC field (16..19) as adbd does on TLS v0x01000001; readFrom must still accept it.
        val zeroCrcWire = wire.copyOf()
        zeroCrcWire[16] = 0
        zeroCrcWire[17] = 0
        zeroCrcWire[18] = 0
        zeroCrcWire[19] = 0
        val parsedZeroCrc = AdbPacket.readFrom(DataInputStream(ByteArrayInputStream(zeroCrcWire)))
        assertArrayEquals(pkt.data, parsedZeroCrc.data)
    }

    @Test
    fun parsePairingInputHandlesPlainCodeAndExplicitPort() {
        assertEquals("482913" to 37411, LocalTurboBootstrapper.parsePairingInput("482913", 37411))
        assertEquals("482913" to 37411, LocalTurboBootstrapper.parsePairingInput("482 913", 37411))
        assertEquals("482913" to 41234, LocalTurboBootstrapper.parsePairingInput("482913:41234", 0))
        assertNull(LocalTurboBootstrapper.parsePairingInput("48291", 37411))
        assertNull(LocalTurboBootstrapper.parsePairingInput("482913", 0))
        assertNull(LocalTurboBootstrapper.parsePairingInput("482913:99999", 0))
    }

    @Test
    fun launchShellCommandGrantsPermissionsDisablesPhantomKillerAndLaunchesDaemon() {
        val secret = "a".repeat(64)
        val cmd = LocalTurboBootstrapper.buildLaunchShellCommand("/data/app/base.apk", secret)
        assertTrue(cmd.contains("pm grant 'net.siraj.fastcontrol' android.permission.WRITE_SECURE_SETTINGS"))
        assertTrue(cmd.contains("settings_enable_monitor_phantom_procs false"))
        assertTrue(cmd.contains("max_phantom_processes 2147483647"))
        assertTrue(cmd.contains("net.siraj.fastcontrol.host.shell.ShellHostMain"))
        assertTrue(cmd.contains("--probe"))
        assertTrue(cmd.contains(secret))
    }

    private fun ByteArray.toHex(): String = joinToString("") { "%02x".format(it) }
}
