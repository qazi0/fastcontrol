package net.siraj.fastcontrol.host

import java.io.ByteArrayInputStream
import java.io.ByteArrayOutputStream
import java.math.BigInteger
import java.net.InetAddress
import java.security.KeyFactory
import java.security.KeyPair
import java.security.KeyPairGenerator
import java.security.KeyStore
import java.security.MessageDigest
import java.security.PrivateKey
import java.security.SecureRandom
import java.security.Signature
import java.security.cert.CertificateFactory
import java.security.cert.X509Certificate
import java.security.spec.ECGenParameterSpec
import java.security.spec.PKCS8EncodedKeySpec
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale
import java.util.TimeZone
import javax.net.ssl.KeyManagerFactory
import javax.net.ssl.SSLContext

internal data class HostTlsMaterial(
    val privateKeyPkcs8: ByteArray,
    val certDer: ByteArray,
    val pinHex: String,
    val sanSignature: String,
) {
    fun buildSslContext(): SSLContext {
        val kf = KeyFactory.getInstance("EC")
        val privateKey: PrivateKey = kf.generatePrivate(PKCS8EncodedKeySpec(privateKeyPkcs8))
        val cert = CertificateFactory.getInstance("X.509")
            .generateCertificate(ByteArrayInputStream(certDer)) as X509Certificate

        val pass = "fc".toCharArray()
        val ks = KeyStore.getInstance(KeyStore.getDefaultType()).apply {
            load(null, null)
            setKeyEntry("host", privateKey, pass, arrayOf(cert))
        }
        val kmf = KeyManagerFactory.getInstance(KeyManagerFactory.getDefaultAlgorithm()).apply {
            init(ks, pass)
        }
        return SSLContext.getInstance("TLS").apply {
            init(kmf.keyManagers, null, SecureRandom())
        }
    }
}

/**
 * Pure JDK/Android ECDSA P-256 self-signed X.509 v3 certificate generator with SAN support
 * and SPKI SHA-256 pinning (zero BouncyCastle dependency).
 *
 * Reusing the same EC key pair when refreshing SANs keeps the 64-hex SPKI pin constant across
 * Wi-Fi/Tailscale IP address changes so paired Macs never have to re-pair.
 */
internal object SelfSignedTlsCert {
    private val rng = SecureRandom()

    fun generateKeyPair(): KeyPair {
        val kpg = KeyPairGenerator.getInstance("EC")
        kpg.initialize(ECGenParameterSpec("secp256r1"), rng)
        return kpg.generateKeyPair()
    }

    fun generate(
        commonName: String = "FastControl Android",
        dnsSans: List<String> = emptyList(),
        ipSans: List<String> = emptyList(),
        existingPrivateKeyPkcs8: ByteArray? = null,
        existingPublicKeyX509: ByteArray? = null,
    ): HostTlsMaterial {
        val (privateKey, publicKeyDer) = if (existingPrivateKeyPkcs8 != null && existingPublicKeyX509 != null) {
            val kf = KeyFactory.getInstance("EC")
            kf.generatePrivate(PKCS8EncodedKeySpec(existingPrivateKeyPkcs8)) to existingPublicKeyX509
        } else {
            val kp = generateKeyPair()
            kp.private to kp.public.encoded
        }

        val cleanDns = LinkedHashSet<String>().apply {
            add("localhost")
            for (d in dnsSans) {
                val clean = d.trim().trimEnd('.').lowercase(Locale.US)
                if (clean.isNotEmpty() && clean.length <= 253) add(clean)
            }
        }.toList()

        val cleanIps = LinkedHashSet<String>().apply {
            add("127.0.0.1")
            add("::1")
            for (ip in ipSans) {
                val clean = ip.trim().substringBefore('%')
                if (clean.isNotEmpty()) add(clean)
            }
        }.toList()

        val nowMs = System.currentTimeMillis()
        val notBefore = Date(nowMs - 24L * 3600L * 1000L)
        val notAfter = Date(nowMs + 3650L * 24L * 3600L * 1000L)

        val serialBytes = ByteArray(16).also { rng.nextBytes(it) }
        serialBytes[0] = (serialBytes[0].toInt() and 0x7F).toByte()
        if (serialBytes[0].toInt() == 0) serialBytes[0] = 1
        val serial = BigInteger(1, serialBytes)

        val sigAlg = derSequence(derOid(intArrayOf(1, 2, 840, 10045, 4, 3, 2))) // ecdsa-with-SHA256
        val nameDer = buildCommonNameDn(commonName.ifBlank { "FastControl Android" })
        val validity = derSequence(derTime(notBefore), derTime(notAfter))
        val extensions = buildExtensions(cleanDns, cleanIps)

        val tbs = derSequence(
            derContextExplicit(0, derInteger(BigInteger.valueOf(2))), // v3
            derInteger(serial),
            sigAlg,
            nameDer,
            validity,
            nameDer,
            publicKeyDer, // already valid DER SubjectPublicKeyInfo
            derContextExplicit(3, extensions),
        )

        val signer = Signature.getInstance("SHA256withECDSA")
        signer.initSign(privateKey, rng)
        signer.update(tbs)
        val sigBytes = signer.sign()

        val certDer = derSequence(tbs, sigAlg, derBitString(sigBytes))

        // Validate generated DER parses cleanly through the platform X.509 factory.
        val parsed = CertificateFactory.getInstance("X.509")
            .generateCertificate(ByteArrayInputStream(certDer)) as X509Certificate
        val pinHex = computeSpkiPinHex(parsed.publicKey.encoded)
        val sanSig = sanSignature(cleanDns, cleanIps)

        return HostTlsMaterial(
            privateKeyPkcs8 = privateKey.encoded,
            certDer = certDer,
            pinHex = pinHex,
            sanSignature = sanSig,
        )
    }

    fun computeSpkiPinHex(spkiDer: ByteArray): String {
        val digest = MessageDigest.getInstance("SHA-256").digest(spkiDer)
        val hex = CharArray(64)
        val chars = "0123456789abcdef"
        for (i in digest.indices) {
            val v = digest[i].toInt() and 0xFF
            hex[i * 2] = chars[v ushr 4]
            hex[i * 2 + 1] = chars[v and 0x0F]
        }
        return String(hex)
    }

    fun sanSignature(dnsSans: List<String>, ipSans: List<String>): String {
        val d = (dnsSans + "localhost")
            .map { it.trim().trimEnd('.').lowercase(Locale.US) }
            .filter { it.isNotEmpty() && it.length <= 253 }
            .distinct()
            .sorted()
        val i = (ipSans + listOf("127.0.0.1", "::1"))
            .map { it.trim().substringBefore('%') }
            .filter { it.isNotEmpty() }
            .distinct()
            .sorted()
        return d.joinToString(",") + "|" + i.joinToString(",")
    }

    private fun buildCommonNameDn(cn: String): ByteArray {
        val safeCn = cn.take(64)
        val atv = derSequence(
            derOid(intArrayOf(2, 5, 4, 3)), // commonName
            derUtf8String(safeCn),
        )
        return derSequence(derSet(atv))
    }

    private fun buildExtensions(dnsSans: List<String>, ipSans: List<String>): ByteArray {
        val extList = ArrayList<ByteArray>(4)

        // BasicConstraints (2.5.29.19, critical=true): CA=FALSE (empty SEQUENCE)
        extList += derExtension(
            oid = intArrayOf(2, 5, 29, 19),
            critical = true,
            valueDer = derSequence(),
        )

        // KeyUsage (2.5.29.15, critical=true): digitalSignature (bit 0 -> 0x80, 7 unused bits)
        extList += derExtension(
            oid = intArrayOf(2, 5, 29, 15),
            critical = true,
            valueDer = derBitString(byteArrayOf(0x80.toByte()), unusedBits = 7),
        )

        // ExtendedKeyUsage (2.5.29.37): id-kp-serverAuth (1.3.6.1.5.5.7.3.1)
        extList += derExtension(
            oid = intArrayOf(2, 5, 29, 37),
            critical = false,
            valueDer = derSequence(derOid(intArrayOf(1, 3, 6, 1, 5, 5, 7, 3, 1))),
        )

        // SubjectAltName (2.5.29.17)
        val generalNames = ArrayList<ByteArray>()
        for (dns in dnsSans) {
            generalNames += derTag(0x82, dns.toByteArray(Charsets.US_ASCII))
        }
        for (ip in ipSans) {
            val addrBytes = runCatching { InetAddress.getByName(ip).address }.getOrNull() ?: continue
            if (addrBytes.size == 4 || addrBytes.size == 16) {
                generalNames += derTag(0x87, addrBytes)
            }
        }
        if (generalNames.isNotEmpty()) {
            extList += derExtension(
                oid = intArrayOf(2, 5, 29, 17),
                critical = false,
                valueDer = derSequence(*generalNames.toTypedArray()),
            )
        }
        return derSequence(*extList.toTypedArray())
    }

    private fun derExtension(oid: IntArray, critical: Boolean, valueDer: ByteArray): ByteArray =
        if (critical) {
            derSequence(derOid(oid), derBoolean(true), derOctetString(valueDer))
        } else {
            derSequence(derOid(oid), derOctetString(valueDer))
        }

    private fun derTime(date: Date): ByteArray {
        val yearFmt = SimpleDateFormat("yyyy", Locale.US).apply { timeZone = TimeZone.getTimeZone("UTC") }
        val year = yearFmt.format(date).toInt()
        return if (year in 1950..2049) {
            val fmt = SimpleDateFormat("yyMMddHHmmss'Z'", Locale.US).apply {
                timeZone = TimeZone.getTimeZone("UTC")
            }
            derTag(0x17, fmt.format(date).toByteArray(Charsets.US_ASCII))
        } else {
            val fmt = SimpleDateFormat("yyyyMMddHHmmss'Z'", Locale.US).apply {
                timeZone = TimeZone.getTimeZone("UTC")
            }
            derTag(0x18, fmt.format(date).toByteArray(Charsets.US_ASCII))
        }
    }

    private fun derBoolean(value: Boolean): ByteArray =
        derTag(0x01, byteArrayOf(if (value) 0xFF.toByte() else 0x00))

    private fun derInteger(value: BigInteger): ByteArray =
        derTag(0x02, value.toByteArray())

    private fun derBitString(bytes: ByteArray, unusedBits: Int = 0): ByteArray {
        val out = ByteArray(1 + bytes.size)
        out[0] = (unusedBits and 0x07).toByte()
        System.arraycopy(bytes, 0, out, 1, bytes.size)
        return derTag(0x03, out)
    }

    private fun derOctetString(bytes: ByteArray): ByteArray =
        derTag(0x04, bytes)

    private fun derUtf8String(value: String): ByteArray =
        derTag(0x0C, value.toByteArray(Charsets.UTF_8))

    private fun derOid(arcs: IntArray): ByteArray {
        require(arcs.size >= 2)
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

    private fun derSequence(vararg elements: ByteArray): ByteArray =
        derTag(0x30, concat(*elements))

    private fun derSet(vararg elements: ByteArray): ByteArray =
        derTag(0x31, concat(*elements))

    private fun derContextExplicit(tagNumber: Int, inner: ByteArray): ByteArray =
        derTag(0xA0 or (tagNumber and 0x1F), inner)

    private fun derTag(tag: Int, content: ByteArray): ByteArray {
        val out = ByteArrayOutputStream(content.size + 6)
        out.write(tag)
        writeDerLength(out, content.size)
        out.write(content)
        return out.toByteArray()
    }

    private fun writeDerLength(out: ByteArrayOutputStream, len: Int) {
        when {
            len < 0x80 -> out.write(len)
            len <= 0xFF -> {
                out.write(0x81)
                out.write(len)
            }
            len <= 0xFFFF -> {
                out.write(0x82)
                out.write((len ushr 8) and 0xFF)
                out.write(len and 0xFF)
            }
            else -> {
                out.write(0x83)
                out.write((len ushr 16) and 0xFF)
                out.write((len ushr 8) and 0xFF)
                out.write(len and 0xFF)
            }
        }
    }

    private fun concat(vararg chunks: ByteArray): ByteArray {
        var total = 0
        for (c in chunks) total += c.size
        val out = ByteArray(total)
        var pos = 0
        for (c in chunks) {
            System.arraycopy(c, 0, out, pos, c.size)
            pos += c.size
        }
        return out
    }
}
