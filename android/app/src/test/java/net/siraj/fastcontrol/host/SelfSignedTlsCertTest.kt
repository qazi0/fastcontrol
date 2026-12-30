package net.siraj.fastcontrol.host

import org.junit.Assert.assertEquals
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertTrue
import org.junit.Test
import java.io.ByteArrayInputStream
import java.security.MessageDigest
import java.security.cert.CertificateFactory
import java.security.cert.X509Certificate

class SelfSignedTlsCertTest {

    @Test
    fun generatesValidSelfSignedX509WithSansAndMatchingSpkiPin() {
        val mat = SelfSignedTlsCert.generate(
            commonName = "Galaxy A73",
            dnsSans = listOf("localhost", "galaxy-a73.local"),
            ipSans = listOf("192.168.1.42", "100.64.1.2", "127.0.0.1"),
        )
        assertEquals(64, mat.pinHex.length)
        assertTrue(mat.pinHex.all { it in '0'..'9' || it in 'a'..'f' })

        val cert = CertificateFactory.getInstance("X.509")
            .generateCertificate(ByteArrayInputStream(mat.certDer)) as X509Certificate
        cert.checkValidity()
        cert.verify(cert.publicKey)

        val expectedPin = MessageDigest.getInstance("SHA-256")
            .digest(cert.publicKey.encoded)
            .joinToString("") { "%02x".format(it.toInt() and 0xFF) }
        assertEquals(expectedPin, mat.pinHex)

        val sans = cert.subjectAlternativeNames?.map { it[0] as Int to it[1].toString() }.orEmpty()
        assertTrue("DNS SAN localhost present", sans.any { it.first == 2 && it.second == "localhost" })
        assertTrue("DNS SAN mDNS name present", sans.any { it.first == 2 && it.second == "galaxy-a73.local" })
        assertTrue("IP SAN LAN present", sans.any { it.first == 7 && it.second == "192.168.1.42" })
        assertTrue("IP SAN Tailscale present", sans.any { it.first == 7 && it.second == "100.64.1.2" })

        val sslCtx = mat.buildSslContext()
        assertNotNull(sslCtx.serverSocketFactory)
    }

    @Test
    fun sanRefreshReusingKeypairPreservesSpkiPin() {
        val first = SelfSignedTlsCert.generate(
            commonName = "Pixel",
            dnsSans = listOf("localhost"),
            ipSans = listOf("192.168.1.10", "127.0.0.1"),
        )
        val firstCert = CertificateFactory.getInstance("X.509")
            .generateCertificate(ByteArrayInputStream(first.certDer)) as X509Certificate

        val refreshed = SelfSignedTlsCert.generate(
            commonName = "Pixel",
            dnsSans = listOf("localhost", "pixel.local"),
            ipSans = listOf("192.168.2.99", "100.100.1.5", "127.0.0.1"),
            existingPrivateKeyPkcs8 = first.privateKeyPkcs8,
            existingPublicKeyX509 = firstCert.publicKey.encoded,
        )

        assertEquals(first.pinHex, refreshed.pinHex)
        assertTrue(first.sanSignature != refreshed.sanSignature)

        val secondCert = CertificateFactory.getInstance("X.509")
            .generateCertificate(ByteArrayInputStream(refreshed.certDer)) as X509Certificate
        secondCert.verify(secondCert.publicKey)
        val sans = secondCert.subjectAlternativeNames?.map { it[0] as Int to it[1].toString() }.orEmpty()
        assertTrue(sans.any { it.first == 7 && it.second == "192.168.2.99" })
        assertTrue(sans.any { it.first == 7 && it.second == "100.100.1.5" })
    }

    @Test
    fun sanSignatureNormalizesImplicitLoopbackAndLocalhostSans() {
        val mat = SelfSignedTlsCert.generate(
            commonName = "Galaxy A73",
            dnsSans = listOf("galaxy-a73.local"),
            ipSans = listOf("192.168.1.50"),
        )
        // Caller passing inputs without explicit localhost/127.0.0.1/::1 must match stored signature.
        val sig = SelfSignedTlsCert.sanSignature(
            dnsSans = listOf("galaxy-a73.local"),
            ipSans = listOf("192.168.1.50"),
        )
        assertEquals(mat.sanSignature, sig)
    }
}
