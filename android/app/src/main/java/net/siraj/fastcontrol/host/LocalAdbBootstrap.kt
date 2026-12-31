package net.siraj.fastcontrol.host

import android.Manifest
import android.content.Context
import android.content.pm.PackageManager
import android.net.nsd.NsdManager
import android.net.nsd.NsdServiceInfo
import android.net.ssl.SSLSockets
import android.os.Build
import android.provider.Settings
import android.security.keystore.KeyGenParameterSpec
import android.security.keystore.KeyProperties
import android.util.Log
import java.io.ByteArrayInputStream
import java.io.ByteArrayOutputStream
import java.io.Closeable
import java.io.DataInputStream
import java.io.DataOutputStream
import java.io.File
import java.math.BigInteger
import java.net.Inet4Address
import java.net.InetAddress
import java.net.InetSocketAddress
import java.net.NetworkInterface
import java.net.Socket
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.security.KeyFactory
import java.security.KeyPairGenerator
import java.security.KeyStore
import java.security.Principal
import java.security.PrivateKey
import java.security.SecureRandom
import java.security.Signature
import java.security.cert.CertificateFactory
import java.security.cert.X509Certificate
import java.security.interfaces.RSAPrivateKey
import java.security.interfaces.RSAPublicKey
import java.security.spec.PKCS8EncodedKeySpec
import java.security.spec.RSAKeyGenParameterSpec
import java.security.spec.X509EncodedKeySpec
import java.text.SimpleDateFormat
import java.util.Base64
import java.util.Date
import java.util.Locale
import java.util.TimeZone
import java.util.concurrent.CountDownLatch
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicReference
import javax.crypto.Cipher
import javax.crypto.KeyGenerator
import javax.crypto.SecretKey
import javax.crypto.spec.GCMParameterSpec
import javax.net.ssl.SSLContext
import javax.net.ssl.SSLEngine
import javax.net.ssl.SSLSocket
import javax.net.ssl.X509ExtendedKeyManager
import javax.net.ssl.X509ExtendedTrustManager
import org.json.JSONObject

/**
 * Pure-Kotlin Android 11-16 on-device Wireless Debugging (127.0.0.1 loopback TLS ADB) client
 * and zero-USB Turbo Mode bootstrapper.
 *
 * Used ONLY for a 1-second local shell invocation to start UID-2000 ShellHostMain.
 * All screen streaming, audio, and input remain on our bare-metal C17 UDP engine (never ADB).
 */
internal object AdbProtocol {
    const val A_CNXN = 0x4e584e43
    const val A_AUTH = 0x48545541
    const val A_OPEN = 0x4e45504f
    const val A_OKAY = 0x59414b4f
    const val A_CLSE = 0x45534c43
    const val A_WRTE = 0x45545257
    const val A_STLS = 0x534c5453

    const val A_VERSION = 0x01000000
    const val A_MAXDATA = 256 * 1024
    const val A_STLS_VERSION = 0x01000000
    const val HEADER_LENGTH = 24

    const val SERVICE_TYPE_PAIRING = "_adb-tls-pairing._tcp."
    const val SERVICE_TYPE_CONNECT = "_adb-tls-connect._tcp."
}

internal data class AdbPacket(
    val command: Int,
    val arg0: Int,
    val arg1: Int,
    val data: ByteArray?,
) {
    fun toWire(): ByteArray {
        val len = data?.size ?: 0
        val crc = checksum(data)
        val magic = command xor -1
        return ByteBuffer.allocate(AdbProtocol.HEADER_LENGTH + len)
            .order(ByteOrder.LITTLE_ENDIAN)
            .putInt(command)
            .putInt(arg0)
            .putInt(arg1)
            .putInt(len)
            .putInt(crc)
            .putInt(magic)
            .apply { if (data != null) put(data) }
            .array()
    }

    companion object {
        fun fromString(command: Int, arg0: Int, arg1: Int, text: String): AdbPacket =
            AdbPacket(command, arg0, arg1, "$text\u0000".toByteArray(Charsets.UTF_8))

        fun checksum(data: ByteArray?): Int {
            if (data == null) return 0
            var sum = 0
            for (b in data) sum += b.toInt() and 0xFF
            return sum
        }

        fun readFrom(input: DataInputStream): AdbPacket {
            val hdr = ByteArray(AdbProtocol.HEADER_LENGTH)
            input.readFully(hdr)
            val buf = ByteBuffer.wrap(hdr).order(ByteOrder.LITTLE_ENDIAN)
            val cmd = buf.int
            val arg0 = buf.int
            val arg1 = buf.int
            val len = buf.int
            val crc = buf.int
            val magic = buf.int
            require(cmd == (magic xor -1)) { "Invalid ADB packet magic" }
            require(len in 0..(4 * 1024 * 1024)) { "Invalid ADB packet length: $len" }
            val payload = if (len > 0) ByteArray(len).also { input.readFully(it) } else null
            // Under TLS (ADB protocol v0x01000001), adbd may omit CRC (crc == 0); check when non-zero.
            if (payload != null && crc != 0 && checksum(payload) != crc) {
                throw IllegalArgumentException("ADB packet checksum mismatch")
            }
            return AdbPacket(cmd, arg0, arg1, payload)
        }
    }
}

internal class LocalAdbKey(
    val privateKey: RSAPrivateKey,
    val publicKey: RSAPublicKey,
    val certificate: X509Certificate,
    val adbPublicKeyBytes: ByteArray,
) {
    fun buildTls13SslContext(): SSLContext {
        val km = object : X509ExtendedKeyManager() {
            private val alias = "fc_adb_rsa"
            override fun chooseClientAlias(
                keyTypes: Array<out String>?,
                issuers: Array<out Principal>?,
                socket: Socket?,
            ): String? = if (keyTypes?.any { it.equals("RSA", ignoreCase = true) } == true) alias else null

            override fun getCertificateChain(a: String?): Array<X509Certificate>? =
                if (a == alias) arrayOf(certificate) else null

            override fun getPrivateKey(a: String?): PrivateKey? =
                if (a == alias) privateKey else null

            override fun getClientAliases(keyType: String?, issuers: Array<out Principal>?): Array<String>? = null
            override fun getServerAliases(keyType: String?, issuers: Array<out Principal>?): Array<String>? = null
            override fun chooseServerAlias(
                keyType: String?,
                issuers: Array<out Principal>?,
                socket: Socket?,
            ): String? = null
        }

        // Loopback 127.0.0.1 adbd uses an ephemeral self-signed cert; pairing binds via SPAKE2
        // and connect authenticates via mutual TLS client RSA cert against /data/misc/adb/adb_keys.
        val tm = object : X509ExtendedTrustManager() {
            override fun checkClientTrusted(chain: Array<out X509Certificate>?, authType: String?, socket: Socket?) {}
            override fun checkClientTrusted(chain: Array<out X509Certificate>?, authType: String?, engine: SSLEngine?) {}
            override fun checkClientTrusted(chain: Array<out X509Certificate>?, authType: String?) {}
            override fun checkServerTrusted(chain: Array<out X509Certificate>?, authType: String?, socket: Socket?) {}
            override fun checkServerTrusted(chain: Array<out X509Certificate>?, authType: String?, engine: SSLEngine?) {}
            override fun checkServerTrusted(chain: Array<out X509Certificate>?, authType: String?) {}
            override fun getAcceptedIssuers(): Array<X509Certificate> = emptyArray()
        }

        return SSLContext.getInstance("TLSv1.3").apply {
            init(arrayOf(km), arrayOf(tm), SecureRandom())
        }
    }

    companion object {
        private const val MODULUS_BYTES = 2048 / 8
        private const val MODULUS_WORDS = MODULUS_BYTES / 4
        private const val ADB_RSA_PUBKEY_STRUCT_BYTES = 524

        fun generate(name: String = "fastcontrol@android"): LocalAdbKey {
            val kpg = KeyPairGenerator.getInstance("RSA")
            kpg.initialize(RSAKeyGenParameterSpec(2048, RSAKeyGenParameterSpec.F4), SecureRandom())
            val kp = kpg.generateKeyPair()
            return fromKeys(kp.private as RSAPrivateKey, kp.public as RSAPublicKey, name)
        }

        fun fromEncoded(
            privatePkcs8: ByteArray,
            publicX509: ByteArray,
            name: String = "fastcontrol@android",
        ): LocalAdbKey {
            val kf = KeyFactory.getInstance("RSA")
            val priv = kf.generatePrivate(PKCS8EncodedKeySpec(privatePkcs8)) as RSAPrivateKey
            val pub = kf.generatePublic(X509EncodedKeySpec(publicX509)) as RSAPublicKey
            return fromKeys(priv, pub, name)
        }

        private fun fromKeys(priv: RSAPrivateKey, pub: RSAPublicKey, name: String): LocalAdbKey {
            val cert = generateSelfSignedRsaCert(priv, pub)
            val adbPub = encodeAdbRsaPublicKey(pub, name)
            return LocalAdbKey(priv, pub, cert, adbPub)
        }

        internal fun encodeAdbRsaPublicKey(pub: RSAPublicKey, name: String): ByteArray {
            val r32 = BigInteger.ONE.shiftLeft(32)
            val n0inv = pub.modulus.remainder(r32).modInverse(r32).negate()
            val r = BigInteger.ONE.shiftLeft(MODULUS_BYTES * 8)
            val rr = r.modPow(BigInteger.valueOf(2), pub.modulus)

            val buf = ByteBuffer.allocate(ADB_RSA_PUBKEY_STRUCT_BYTES).order(ByteOrder.LITTLE_ENDIAN)
            buf.putInt(MODULUS_WORDS)
            buf.putInt(n0inv.toInt())
            writeLeWords(buf, pub.modulus, MODULUS_WORDS)
            writeLeWords(buf, rr, MODULUS_WORDS)
            buf.putInt(pub.publicExponent.toInt())

            val b64 = Base64.getEncoder().encode(buf.array())
            val suffix = " $name\u0000".toByteArray(Charsets.UTF_8)
            return ByteArray(b64.size + suffix.size).also { out ->
                System.arraycopy(b64, 0, out, 0, b64.size)
                System.arraycopy(suffix, 0, out, b64.size, suffix.size)
            }
        }

        private fun writeLeWords(buf: ByteBuffer, value: BigInteger, words: Int) {
            val r32 = BigInteger.ONE.shiftLeft(32)
            var tmp = value
            for (i in 0 until words) {
                val qr = tmp.divideAndRemainder(r32)
                tmp = qr[0]
                buf.putInt(qr[1].toInt())
            }
        }

        internal fun generateSelfSignedRsaCert(priv: RSAPrivateKey, pub: RSAPublicKey): X509Certificate {
            val rng = SecureRandom()
            val nowMs = System.currentTimeMillis()
            val notBefore = Date(nowMs - 24L * 3600L * 1000L)
            val notAfter = Date(nowMs + 3650L * 24L * 3600L * 1000L)
            val serialBytes = ByteArray(16).also { rng.nextBytes(it) }
            serialBytes[0] = (serialBytes[0].toInt() and 0x7F).toByte()
            if (serialBytes[0].toInt() == 0) serialBytes[0] = 1
            val serial = BigInteger(1, serialBytes)

            // sha256WithRSAEncryption: 1.2.840.113549.1.1.11 + NULL
            val sigAlg = derSeq(derOid(intArrayOf(1, 2, 840, 113549, 1, 1, 11)), derTag(0x05, ByteArray(0)))
            val dn = derSeq(derSet(derSeq(derOid(intArrayOf(2, 5, 4, 3)), derTag(0x0C, "FastControl".toByteArray()))))
            val validity = derSeq(derTime(notBefore), derTime(notAfter))
            val tbs = derSeq(
                derTag(0xA0, derTag(0x02, BigInteger.valueOf(2).toByteArray())), // v3
                derTag(0x02, serial.toByteArray()),
                sigAlg,
                dn,
                validity,
                dn,
                pub.encoded,
            )
            val sig = Signature.getInstance("SHA256withRSA").apply {
                initSign(priv, rng)
                update(tbs)
            }.sign()
            val certDer = derSeq(tbs, sigAlg, derBitString(sig))
            return CertificateFactory.getInstance("X.509")
                .generateCertificate(ByteArrayInputStream(certDer)) as X509Certificate
        }

        private fun derTime(date: Date): ByteArray {
            val fmt = SimpleDateFormat("yyMMddHHmmss'Z'", Locale.US).apply {
                timeZone = TimeZone.getTimeZone("UTC")
            }
            return derTag(0x17, fmt.format(date).toByteArray(Charsets.US_ASCII))
        }

        private fun derBitString(bytes: ByteArray): ByteArray {
            val out = ByteArray(bytes.size + 1)
            System.arraycopy(bytes, 0, out, 1, bytes.size)
            return derTag(0x03, out)
        }

        private fun derOid(arcs: IntArray): ByteArray {
            val out = ByteArrayOutputStream()
            out.write(arcs[0] * 40 + arcs[1])
            for (i in 2 until arcs.size) {
                var v = arcs[i]
                if (v == 0) {
                    out.write(0)
                    continue
                }
                val tmp = IntArray(6)
                var n = 0
                while (v > 0) {
                    tmp[n++] = v and 0x7F
                    v = v ushr 7
                }
                for (j in n - 1 downTo 0) {
                    out.write(if (j > 0) (tmp[j] or 0x80) else tmp[j])
                }
            }
            return derTag(0x06, out.toByteArray())
        }

        private fun derSeq(vararg elems: ByteArray): ByteArray = derTag(0x30, concat(*elems))
        private fun derSet(vararg elems: ByteArray): ByteArray = derTag(0x31, concat(*elems))

        private fun derTag(tag: Int, content: ByteArray): ByteArray {
            val out = ByteArrayOutputStream(content.size + 6)
            out.write(tag)
            when {
                content.size < 0x80 -> out.write(content.size)
                content.size <= 0xFF -> {
                    out.write(0x81); out.write(content.size)
                }
                content.size <= 0xFFFF -> {
                    out.write(0x82); out.write((content.size ushr 8) and 0xFF); out.write(content.size and 0xFF)
                }
                else -> {
                    out.write(0x83)
                    out.write((content.size ushr 16) and 0xFF)
                    out.write((content.size ushr 8) and 0xFF)
                    out.write(content.size and 0xFF)
                }
            }
            out.write(content)
            return out.toByteArray()
        }

        private fun concat(vararg chunks: ByteArray): ByteArray {
            val out = ByteArray(chunks.sumOf { it.size })
            var pos = 0
            for (c in chunks) {
                System.arraycopy(c, 0, out, pos, c.size)
                pos += c.size
            }
            return out
        }
    }
}

internal class LocalAdbKeyStore(private val context: Context) {
    private val file = File(context.filesDir, "host_adb_key.json")
    private val lock = Any()

    fun isPaired(): Boolean = synchronized(lock) {
        readJson()?.optBoolean("paired", false) == true
    }

    fun setPaired(paired: Boolean) = synchronized(lock) {
        val obj = readJson() ?: JSONObject()
        obj.put("paired", paired)
        writeJson(obj)
    }

    fun loadOrCreateKey(): LocalAdbKey = synchronized(lock) {
        val obj = readJson()
        if (obj != null && obj.has("privEnc") && obj.has("pubB64")) {
            runCatching {
                val privBytes = decryptKeyBytes(obj.getString("privEnc"), obj.getString("privIv"))
                val pubBytes = Base64.getDecoder().decode(obj.getString("pubB64"))
                return LocalAdbKey.fromEncoded(privBytes, pubBytes)
            }.onFailure { ex ->
                Log.w(TAG, "Stored ADB key unreadable, regenerating: ${ex.message}")
            }
        }
        val key = LocalAdbKey.generate()
        val (encB64, ivB64) = encryptKeyBytes(key.privateKey.encoded)
        val next = (obj ?: JSONObject()).apply {
            put("privEnc", encB64)
            put("privIv", ivB64)
            put("pubB64", Base64.getEncoder().encodeToString(key.publicKey.encoded))
            put("paired", false)
        }
        writeJson(next)
        key
    }

    private fun getOrCreateWrapKey(): SecretKey {
        val ks = KeyStore.getInstance("AndroidKeyStore").apply { load(null) }
        val existing = ks.getKey(KEYSTORE_ALIAS, null) as? SecretKey
        if (existing != null) return existing
        val kg = KeyGenerator.getInstance(KeyProperties.KEY_ALGORITHM_AES, "AndroidKeyStore")
        kg.init(
            KeyGenParameterSpec.Builder(
                KEYSTORE_ALIAS,
                KeyProperties.PURPOSE_ENCRYPT or KeyProperties.PURPOSE_DECRYPT,
            )
                .setBlockModes(KeyProperties.BLOCK_MODE_GCM)
                .setEncryptionPaddings(KeyProperties.ENCRYPTION_PADDING_NONE)
                .setKeySize(256)
                .build(),
        )
        return kg.generateKey()
    }

    private fun encryptKeyBytes(plain: ByteArray): Pair<String, String> {
        val cipher = Cipher.getInstance("AES/GCM/NoPadding")
        cipher.init(Cipher.ENCRYPT_MODE, getOrCreateWrapKey())
        val ct = cipher.doFinal(plain)
        return Base64.getEncoder().encodeToString(ct) to Base64.getEncoder().encodeToString(cipher.iv)
    }

    private fun decryptKeyBytes(ctB64: String, ivB64: String): ByteArray {
        val cipher = Cipher.getInstance("AES/GCM/NoPadding")
        val iv = Base64.getDecoder().decode(ivB64)
        cipher.init(Cipher.DECRYPT_MODE, getOrCreateWrapKey(), GCMParameterSpec(128, iv))
        return cipher.doFinal(Base64.getDecoder().decode(ctB64))
    }

    private fun readJson(): JSONObject? {
        if (!file.exists()) return null
        return runCatching { JSONObject(file.readText(Charsets.UTF_8)) }.getOrNull()
    }

    private fun writeJson(obj: JSONObject) {
        val tmp = File(file.parentFile, "${file.name}.tmp")
        tmp.writeText(obj.toString(), Charsets.UTF_8)
        tmp.setReadable(false, false)
        tmp.setReadable(true, true)
        tmp.setWritable(false, false)
        tmp.setWritable(true, true)
        if (!tmp.renameTo(file)) {
            file.writeText(obj.toString(), Charsets.UTF_8)
            tmp.delete()
        }
    }

    companion object {
        private const val TAG = "FastControlAdbKey"
        private const val KEYSTORE_ALIAS = "fastcontrol_local_adb_wrap_v1"
    }
}

internal class LocalAdbPairingClient(
    private val host: String,
    private val port: Int,
    private val pairCode: String,
    private val key: LocalAdbKey,
) {
    fun pair(): Boolean {
        val raw = Socket()
        raw.tcpNoDelay = true
        raw.soTimeout = 10_000
        raw.connect(InetSocketAddress(host, port), 5_000)

        val ssl = key.buildTls13SslContext().socketFactory
            .createSocket(raw, host, port, true) as SSLSocket
        ssl.soTimeout = 10_000
        var spake: Spake2Ed25519? = null
        try {
            ssl.startHandshake()
            val input = DataInputStream(ssl.inputStream)
            val output = DataOutputStream(ssl.outputStream)

            val exported = exportKeyingMaterial(ssl, EXPORTED_KEY_LABEL, EXPORTED_KEY_SIZE)
                ?: throw IllegalStateException("TLS 1.3 exportKeyingMaterial unavailable on this device")

            val codeBytes = pairCode.trim().toByteArray(Charsets.UTF_8)
            val pw = ByteArray(codeBytes.size + exported.size)
            System.arraycopy(codeBytes, 0, pw, 0, codeBytes.size)
            System.arraycopy(exported, 0, pw, codeBytes.size, exported.size)

            spake = Spake2Ed25519(Spake2Ed25519.Role.ALICE)
            val ourMsg = spake.generateMessage(pw)
            pw.fill(0)
            exported.fill(0)

            writePairingPacket(output, TYPE_SPAKE2_MSG, ourMsg)
            val (theirType, theirMsg) = readPairingPacket(input)
            if (theirType != TYPE_SPAKE2_MSG) return false
            if (spake.processMessage(theirMsg) == null) return false

            val peerInfoPlain = ByteArray(PEER_INFO_SIZE)
            peerInfoPlain[0] = 0 // ADB_RSA_PUB_KEY
            val copyLen = minOf(key.adbPublicKeyBytes.size, PEER_INFO_SIZE - 1)
            System.arraycopy(key.adbPublicKeyBytes, 0, peerInfoPlain, 1, copyLen)

            val encrypted = spake.encrypt(peerInfoPlain) ?: return false
            writePairingPacket(output, TYPE_PEER_INFO, encrypted)

            val (replyType, replyPayload) = readPairingPacket(input)
            if (replyType != TYPE_PEER_INFO) return false
            val decrypted = spake.decrypt(replyPayload) ?: return false
            return decrypted.size == PEER_INFO_SIZE
        } finally {
            spake?.clear()
            runCatching { ssl.close() }
            runCatching { raw.close() }
        }
    }

    private fun writePairingPacket(out: DataOutputStream, type: Byte, payload: ByteArray) {
        val hdr = ByteBuffer.allocate(HEADER_SIZE).order(ByteOrder.BIG_ENDIAN)
            .put(PROTOCOL_VERSION)
            .put(type)
            .putInt(payload.size)
            .array()
        out.write(hdr)
        out.write(payload)
        out.flush()
    }

    private fun readPairingPacket(input: DataInputStream): Pair<Byte, ByteArray> {
        val hdr = ByteArray(HEADER_SIZE)
        input.readFully(hdr)
        val buf = ByteBuffer.wrap(hdr).order(ByteOrder.BIG_ENDIAN)
        val version = buf.get()
        val type = buf.get()
        val payloadLen = buf.int
        require(version == PROTOCOL_VERSION) { "Unsupported ADB pairing version: $version" }
        require(payloadLen in 1..(PEER_INFO_SIZE * 2)) { "Invalid pairing payload size: $payloadLen" }
        val payload = ByteArray(payloadLen)
        input.readFully(payload)
        return type to payload
    }

    companion object {
        private const val PROTOCOL_VERSION: Byte = 1
        private const val TYPE_SPAKE2_MSG: Byte = 0
        private const val TYPE_PEER_INFO: Byte = 1
        private const val HEADER_SIZE = 6
        private const val PEER_INFO_SIZE = 8192
        private const val EXPORTED_KEY_LABEL = "adb-label\u0000"
        private const val EXPORTED_KEY_SIZE = 64

        internal fun exportKeyingMaterial(ssl: SSLSocket, label: String, length: Int): ByteArray? {
            if (Build.VERSION.SDK_INT >= 35) {
                runCatching {
                    return SSLSockets.exportKeyingMaterial(ssl, label, null, length)
                }
            }
            // Fallback for Android 11-14 (API 30-34) via platform Conscrypt.
            return runCatching {
                val cls = Class.forName("com.android.org.conscrypt.Conscrypt")
                val method = cls.getMethod(
                    "exportKeyingMaterial",
                    SSLSocket::class.java,
                    String::class.java,
                    ByteArray::class.java,
                    Int::class.javaPrimitiveType,
                )
                method.invoke(null, ssl, label, null, length) as? ByteArray
            }.getOrNull()
        }
    }
}

internal class LocalAdbTlsClient(
    private val host: String,
    private val port: Int,
    private val key: LocalAdbKey,
) : Closeable {
    private var rawSocket: Socket? = null
    private var sslSocket: SSLSocket? = null
    private lateinit var input: DataInputStream
    private lateinit var output: DataOutputStream

    fun connect(timeoutMs: Int = 6_000) {
        val sock = Socket()
        sock.tcpNoDelay = true
        sock.soTimeout = timeoutMs
        sock.connect(InetSocketAddress(host, port), timeoutMs)
        rawSocket = sock

        val plainIn = DataInputStream(sock.inputStream)
        val plainOut = DataOutputStream(sock.outputStream)
        plainOut.write(AdbPacket.fromString(AdbProtocol.A_CNXN, AdbProtocol.A_VERSION, AdbProtocol.A_MAXDATA, "host::").toWire())
        plainOut.flush()

        val first = AdbPacket.readFrom(plainIn)
        if (first.command == AdbProtocol.A_STLS) {
            plainOut.write(AdbPacket(AdbProtocol.A_STLS, AdbProtocol.A_STLS_VERSION, 0, null).toWire())
            plainOut.flush()

            val tls = key.buildTls13SslContext().socketFactory
                .createSocket(sock, host, port, true) as SSLSocket
            tls.soTimeout = timeoutMs
            tls.startHandshake()
            sslSocket = tls
            input = DataInputStream(tls.inputStream)
            output = DataOutputStream(tls.outputStream)

            val cnxn = AdbPacket.readFrom(input)
            if (cnxn.command != AdbProtocol.A_CNXN) {
                throw IllegalStateException("ADB TLS peer rejected client certificate (expected A_CNXN, got 0x${cnxn.command.toString(16)})")
            }
        } else if (first.command == AdbProtocol.A_CNXN) {
            input = plainIn
            output = plainOut
        } else {
            throw IllegalStateException("Unexpected ADB handshake command: 0x${first.command.toString(16)}")
        }
    }

    fun shell(command: String, timeoutMs: Int = 15_000): String {
        sslSocket?.soTimeout = timeoutMs
        rawSocket?.soTimeout = timeoutMs
        val localId = 1
        output.write(AdbPacket.fromString(AdbProtocol.A_OPEN, localId, 0, "shell:$command").toWire())
        output.flush()

        val out = ByteArrayOutputStream()
        val openReply = AdbPacket.readFrom(input)
        when (openReply.command) {
            AdbProtocol.A_OKAY -> {
                while (true) {
                    val pkt = AdbPacket.readFrom(input)
                    val remoteId = pkt.arg0
                    when (pkt.command) {
                        AdbProtocol.A_WRTE -> {
                            if (pkt.data != null && pkt.data.isNotEmpty()) {
                                out.write(pkt.data)
                            }
                            output.write(AdbPacket(AdbProtocol.A_OKAY, localId, remoteId, null).toWire())
                            output.flush()
                        }
                        AdbProtocol.A_CLSE -> {
                            runCatching {
                                output.write(AdbPacket(AdbProtocol.A_CLSE, localId, remoteId, null).toWire())
                                output.flush()
                            }
                            break
                        }
                        AdbProtocol.A_OKAY -> Unit
                        else -> throw IllegalStateException("Unexpected ADB stream command: 0x${pkt.command.toString(16)}")
                    }
                }
            }
            AdbProtocol.A_CLSE -> {
                runCatching {
                    output.write(AdbPacket(AdbProtocol.A_CLSE, localId, openReply.arg0, null).toWire())
                    output.flush()
                }
            }
            else -> throw IllegalStateException("ADB shell open failed with 0x${openReply.command.toString(16)}")
        }
        return out.toString(Charsets.UTF_8.name())
    }

    override fun close() {
        runCatching { sslSocket?.close() }
        runCatching { rawSocket?.close() }
    }
}

internal object LocalAdbDiscovery {
    private const val TAG = "FastControlAdbMdns"

    fun localDeviceAddresses(): Set<String> {
        val addrs = HashSet<String>().apply {
            add("127.0.0.1")
            add("::1")
        }
        runCatching {
            val ifaces = NetworkInterface.getNetworkInterfaces() ?: return@runCatching
            while (ifaces.hasMoreElements()) {
                val nif = ifaces.nextElement()
                val inetAddrs = nif.inetAddresses
                while (inetAddrs.hasMoreElements()) {
                    val a = inetAddrs.nextElement()
                    val ip = a.hostAddress?.substringBefore('%') ?: continue
                    addrs.add(ip)
                }
            }
        }
        return addrs
    }

    fun discoverLocalPort(
        context: Context,
        serviceType: String,
        timeoutMs: Long = 5_000L,
    ): Int? {
        val nsd = context.getSystemService(NsdManager::class.java) ?: return null
        val localIps = localDeviceAddresses()
        val foundPort = AtomicReference<Int?>(null)
        val latch = CountDownLatch(1)
        val stopped = AtomicBoolean(false)

        val listener = object : NsdManager.DiscoveryListener {
            override fun onStartDiscoveryFailed(sType: String?, err: Int) {
                latch.countDown()
            }
            override fun onStopDiscoveryFailed(sType: String?, err: Int) {}
            override fun onDiscoveryStarted(sType: String?) {}
            override fun onDiscoveryStopped(sType: String?) {}
            override fun onServiceLost(serviceInfo: NsdServiceInfo?) {}

            @Suppress("DEPRECATION")
            override fun onServiceFound(serviceInfo: NsdServiceInfo) {
                if (foundPort.get() != null) return
                runCatching {
                    nsd.resolveService(
                        serviceInfo,
                        object : NsdManager.ResolveListener {
                            override fun onResolveFailed(info: NsdServiceInfo?, err: Int) {}
                            override fun onServiceResolved(info: NsdServiceInfo) {
                                val hostIp = info.host?.hostAddress?.substringBefore('%')
                                val port = info.port
                                if (port in 1..65535 && (hostIp == null || hostIp in localIps)) {
                                    if (foundPort.compareAndSet(null, port)) {
                                        Log.i(TAG, "Resolved local $serviceType at ${hostIp ?: "127.0.0.1"}:$port")
                                        latch.countDown()
                                    }
                                }
                            }
                        },
                    )
                }
            }
        }

        return try {
            nsd.discoverServices(serviceType, NsdManager.PROTOCOL_DNS_SD, listener)
            latch.await(timeoutMs, TimeUnit.MILLISECONDS)
            foundPort.get()
        } catch (t: Throwable) {
            Log.w(TAG, "mDNS discovery failed for $serviceType: ${t.message}")
            null
        } finally {
            if (stopped.compareAndSet(false, true)) {
                runCatching { nsd.stopServiceDiscovery(listener) }
            }
        }
    }

    fun watchPairingPort(
        context: Context,
        onPortChanged: (Int) -> Unit,
    ): Closeable? {
        val nsd = context.getSystemService(NsdManager::class.java) ?: return null
        val localIps = localDeviceAddresses()
        val stopped = AtomicBoolean(false)
        val listener = object : NsdManager.DiscoveryListener {
            override fun onStartDiscoveryFailed(sType: String?, err: Int) {
                Log.w(TAG, "Pairing mDNS start failed: $err")
            }
            override fun onStopDiscoveryFailed(sType: String?, err: Int) {}
            override fun onDiscoveryStarted(sType: String?) {}
            override fun onDiscoveryStopped(sType: String?) {}
            override fun onServiceLost(serviceInfo: NsdServiceInfo?) {}

            @Suppress("DEPRECATION")
            override fun onServiceFound(serviceInfo: NsdServiceInfo) {
                runCatching {
                    nsd.resolveService(
                        serviceInfo,
                        object : NsdManager.ResolveListener {
                            override fun onResolveFailed(info: NsdServiceInfo?, err: Int) {}
                            override fun onServiceResolved(info: NsdServiceInfo) {
                                val hostIp = info.host?.hostAddress?.substringBefore('%')
                                val port = info.port
                                if (port in 1..65535 && (hostIp == null || hostIp in localIps)) {
                                    Log.i(TAG, "Discovered local Wireless Debugging pairing port: $port")
                                    onPortChanged(port)
                                }
                            }
                        },
                    )
                }
            }
        }
        return runCatching {
            nsd.discoverServices(AdbProtocol.SERVICE_TYPE_PAIRING, NsdManager.PROTOCOL_DNS_SD, listener)
            Closeable {
                if (stopped.compareAndSet(false, true)) {
                    runCatching { nsd.stopServiceDiscovery(listener) }
                }
            }
        }.getOrNull()
    }
}

internal data class TurboBootstrapResult(
    val ok: Boolean,
    val message: String,
    val needsWirelessDebuggingEnabled: Boolean = false,
    val needsWirelessPairing: Boolean = false,
)

internal object LocalTurboBootstrapper {
    private const val TAG = "FastControlTurboBoot"
    private const val PKG = "net.siraj.fastcontrol"
    private const val MAIN_CLASS = "net.siraj.fastcontrol.host.shell.ShellHostMain"
    private const val BOOTSTRAP_RECEIVER = "net.siraj.fastcontrol/.host.HostShellBootstrapReceiver"
    private const val ACTION_SECRET = "net.siraj.fastcontrol.ACTION_SHELL_SECRET"
    private const val A11Y_COMPONENT = "net.siraj.fastcontrol/.host.FastControlAccessibilityService"
    private const val DAEMON_PORT = 47919
    private const val SECRET_FILE = "/data/local/tmp/fastcontrol_shell.secret"
    private const val PID_FILE = "/data/local/tmp/fastcontrol_shell.pid"
    private const val LOG_FILE = "/data/local/tmp/fastcontrol_shell.log"

    fun hasWriteSecureSettings(context: Context): Boolean =
        context.checkSelfPermission(Manifest.permission.WRITE_SECURE_SETTINGS) == PackageManager.PERMISSION_GRANTED

    fun isWirelessDebuggingEnabled(context: Context): Boolean =
        runCatching { Settings.Global.getInt(context.contentResolver, "adb_wifi_enabled", 0) == 1 }
            .getOrDefault(false)

    fun parsePairingInput(rawInput: String, discoveredPort: Int): Pair<String, Int>? {
        val trimmed = rawInput.trim()
        if (trimmed.isEmpty()) return null
        val sep = trimmed.indexOf(':')
        if (sep > 0) {
            val code = trimmed.substring(0, sep).filter { it.isDigit() }
            val port = trimmed.substring(sep + 1).trim().toIntOrNull() ?: return null
            if (code.length != 6 || port !in 1..65535) return null
            return code to port
        }
        val digits = trimmed.filter { it.isDigit() }
        if (digits.length != 6 || discoveredPort !in 1..65535) return null
        return digits to discoveredPort
    }

    fun pairWirelessDebugging(context: Context, pairCode: String, port: Int): TurboBootstrapResult {
        val keyStore = LocalAdbKeyStore(context)
        val key = keyStore.loadOrCreateKey()
        return runCatching {
            val ok = LocalAdbPairingClient("127.0.0.1", port, pairCode, key).pair()
            if (ok) {
                keyStore.setPaired(true)
                Log.i(TAG, "Wireless Debugging pairing succeeded on 127.0.0.1:$port")
                TurboBootstrapResult(true, "Paired with Wireless Debugging")
            } else {
                TurboBootstrapResult(false, "Pairing rejected. Check the 6-digit code and try again.")
            }
        }.getOrElse { ex ->
            Log.w(TAG, "Wireless Debugging pairing failed: ${ex.message}")
            TurboBootstrapResult(false, "Pairing failed: ${ex.message ?: "check code and Wireless Debugging"}")
        }
    }

    fun startTurboViaLocalAdb(context: Context, allowAutoToggleWifiAdb: Boolean = true): TurboBootstrapResult {
        val keyStore = LocalAdbKeyStore(context)
        if (!keyStore.isPaired()) {
            return TurboBootstrapResult(
                ok = false,
                message = "Pair Wireless Debugging once to start Turbo Mode without USB.",
                needsWirelessPairing = true,
            )
        }
        val key = keyStore.loadOrCreateKey()
        val wasEnabled = isWirelessDebuggingEnabled(context)
        var enabledByUs = false
        try {
            if (!wasEnabled) {
                if (allowAutoToggleWifiAdb && hasWriteSecureSettings(context)) {
                    val toggled = runCatching {
                        Settings.Global.putInt(context.contentResolver, "adb_wifi_enabled", 1)
                    }.getOrDefault(false)
                    if (toggled) {
                        enabledByUs = true
                        Log.i(TAG, "Temporarily enabled adb_wifi_enabled via WRITE_SECURE_SETTINGS")
                    }
                }
                if (!enabledByUs && !isWirelessDebuggingEnabled(context)) {
                    return TurboBootstrapResult(
                        ok = false,
                        message = "Turn on Wireless Debugging briefly, then tap Start Turbo Mode.",
                        needsWirelessDebuggingEnabled = true,
                    )
                }
            }

            val connectPort = LocalAdbDiscovery.discoverLocalPort(
                context = context,
                serviceType = AdbProtocol.SERVICE_TYPE_CONNECT,
                timeoutMs = if (enabledByUs) 6_000L else 4_500L,
            ) ?: return TurboBootstrapResult(
                ok = false,
                message = "Wireless Debugging port not found on this phone. Make sure Wi-Fi and Wireless Debugging are on.",
                needsWirelessDebuggingEnabled = !wasEnabled,
            )

            val apkPath = context.applicationInfo.sourceDir
            val secretBytes = ByteArray(32).also { SecureRandom().nextBytes(it) }
            val secretHex = secretBytes.joinToString("") { "%02x".format(it) }
            secretBytes.fill(0)

            val launchCmd = buildLaunchShellCommand(apkPath, secretHex)
            val output = LocalAdbTlsClient("127.0.0.1", connectPort, key).use { client ->
                client.connect(6_000)
                client.shell(launchCmd, 15_000)
            }
            Log.i(TAG, "Local ADB Turbo bootstrap output: ${output.trim().take(240)}")
            return if (output.contains("PROBE_OK")) {
                HostIdentityStore(context).saveShellIpcSecretHex(secretHex)
                AndroidHostService.onShellSecretUpdated(context)
                TurboBootstrapResult(true, "Turbo Mode active")
            } else {
                TurboBootstrapResult(false, "Turbo daemon did not respond: ${output.trim().take(120)}")
            }
        } catch (ex: Throwable) {
            val msg = ex.message ?: ex.javaClass.simpleName
            Log.w(TAG, "Local ADB Turbo bootstrap failed: $msg")
            val authFailed = msg.contains("rejected client certificate", ignoreCase = true) ||
                msg.contains("BAD_CERTIFICATE", ignoreCase = true) ||
                msg.contains("certificate", ignoreCase = true)
            if (authFailed) {
                keyStore.setPaired(false)
                return TurboBootstrapResult(
                    ok = false,
                    message = "Wireless Debugging authorization expired. Pair Wireless Debugging again.",
                    needsWirelessPairing = true,
                )
            }
            return TurboBootstrapResult(false, "Could not start Turbo Mode: $msg")
        } finally {
            if (enabledByUs) {
                runCatching {
                    Settings.Global.putInt(context.contentResolver, "adb_wifi_enabled", 0)
                    Log.i(TAG, "Restored adb_wifi_enabled=0 after Turbo launch")
                }
            }
        }
    }

    internal fun buildLaunchShellCommand(apkPath: String, secretHex: String): String {
        val safeApk = apkPath.replace("'", "'\\''")
        return buildString {
            append("umask 077; ")
            append("appops set '$PKG' PROJECT_MEDIA allow >/dev/null 2>&1 || true; ")
            append("appops set '$PKG' RUN_ANY_IN_BACKGROUND allow >/dev/null 2>&1 || true; ")
            append("pm grant '$PKG' android.permission.WRITE_SECURE_SETTINGS >/dev/null 2>&1 || true; ")
            append("dumpsys deviceidle whitelist +'$PKG' >/dev/null 2>&1 || true; ")
            append("settings put global settings_enable_monitor_phantom_procs false >/dev/null 2>&1 || true; ")
            append("device_config set_sync_disabled_for_tests persistent >/dev/null 2>&1 || true; ")
            append("device_config put activity_manager max_phantom_processes 2147483647 >/dev/null 2>&1 || true; ")
            append("cur=\$(settings get secure enabled_accessibility_services 2>/dev/null | tr -d '\\r\\n'); ")
            append("case \"\$cur\" in ''|null) next='$A11Y_COMPONENT';; *'$A11Y_COMPONENT'*|*'net.siraj.fastcontrol/net.siraj.fastcontrol.host.FastControlAccessibilityService'*) next=\"\$cur\";; *) next=\"\$cur:$A11Y_COMPONENT\";; esac; ")
            append("settings put secure enabled_accessibility_services \"\$next\" >/dev/null 2>&1 || true; ")
            append("settings put secure accessibility_enabled 1 >/dev/null 2>&1 || true; ")
            append("CLASSPATH='$safeApk' app_process /system/bin '$MAIN_CLASS' --stop --port '$DAEMON_PORT' --secret-file '$SECRET_FILE' >/dev/null 2>&1 || true; ")
            append("if [ -f '$PID_FILE' ]; then p=\$(cat '$PID_FILE' 2>/dev/null || true); [ -n \"\$p\" ] && kill \"\$p\" 2>/dev/null || true; sleep 0.2; [ -n \"\$p\" ] && kill -9 \"\$p\" 2>/dev/null || true; rm -f '$PID_FILE'; fi; ")
            append("printf '%s\\n' '$secretHex' > '$SECRET_FILE' && chmod 600 '$SECRET_FILE'; ")
            append(": > '$LOG_FILE'; ")
            append("if command -v setsid >/dev/null 2>&1; then ")
            append("CLASSPATH='$safeApk' nohup setsid app_process /system/bin --nice-name=fastcontrol_shell '$MAIN_CLASS' --port '$DAEMON_PORT' --secret-file '$SECRET_FILE' </dev/null >'$LOG_FILE' 2>&1 & ")
            append("else ")
            append("CLASSPATH='$safeApk' nohup app_process /system/bin --nice-name=fastcontrol_shell '$MAIN_CLASS' --port '$DAEMON_PORT' --secret-file '$SECRET_FILE' </dev/null >'$LOG_FILE' 2>&1 & ")
            append("fi; ")
            append("echo \$! > '$PID_FILE'; ")
            append("out=''; for _ in 1 2 3 4 5 6 7 8 9 10; do ")
            append("out=\$(CLASSPATH='$safeApk' app_process /system/bin '$MAIN_CLASS' --probe --port '$DAEMON_PORT' --secret-file '$SECRET_FILE' 2>&1) && break; ")
            append("sleep 0.4; done; ")
            append("am broadcast -n '$BOOTSTRAP_RECEIVER' -a '$ACTION_SECRET' -f 0x01000000 --user 0 --es secret '$secretHex' >/dev/null 2>&1 || true; ")
            append("echo \"\$out\"")
        }
    }
}
