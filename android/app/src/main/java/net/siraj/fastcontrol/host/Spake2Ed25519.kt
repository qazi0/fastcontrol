package net.siraj.fastcontrol.host

import java.math.BigInteger
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.security.MessageDigest
import java.security.SecureRandom
import javax.crypto.Cipher
import javax.crypto.Mac
import javax.crypto.spec.GCMParameterSpec
import javax.crypto.spec.SecretKeySpec

/**
 * Pure-Kotlin implementation of BoringSSL's SPAKE2-Ed25519 + AOSP ADB pairing cipher
 * (HKDF-SHA256 -> AES-128-GCM with 64-bit little-endian sequence nonces).
 *
 * Matches BoringSSL crypto/curve25519/spake25519.cc and AOSP system/core/adb/pairing_auth
 * byte-for-byte with zero external native or Java crypto libraries.
 */
internal class Spake2Ed25519(
    private val role: Role,
    private val myName: ByteArray = if (role == Role.ALICE) ADB_CLIENT_NAME else ADB_SERVER_NAME,
    private val theirName: ByteArray = if (role == Role.ALICE) ADB_SERVER_NAME else ADB_CLIENT_NAME,
    private val rng: SecureRandom = SecureRandom(),
) {
    enum class Role { ALICE, BOB }

    private var privateKeyScalar: BigInteger = BigInteger.ZERO
    private var passwordScalar: BigInteger = BigInteger.ZERO
    private var passwordHash: ByteArray = ByteArray(0)
    private var myMsg: ByteArray = ByteArray(0)
    private var aesKey: ByteArray? = null
    private var encSeq: Long = 0L
    private var decSeq: Long = 0L

    fun generateMessage(password: ByteArray): ByteArray {
        val rand64 = ByteArray(64).also { rng.nextBytes(it) }
        val privReduced = reduceModL(rand64)
        // Multiply by cofactor 8 (BoringSSL left_shift_3) so peer cofactor clears automatically.
        privateKeyScalar = privReduced.shiftLeft(3)

        val pPoint = scalarMult(BASE_B, privateKeyScalar)

        val sha512 = MessageDigest.getInstance("SHA-512").digest(password)
        passwordHash = sha512
        var pwScalar = reduceModL(sha512)
        // BoringSSL SPAKE2 password_scalar cofactor clearing hack:
        // conditionally add l, 2*l, 4*l so bottom 3 bits become 0 without changing scalar mod l.
        if (pwScalar.testBit(0)) pwScalar = pwScalar.add(L)
        if (pwScalar.testBit(1)) pwScalar = pwScalar.add(L.shiftLeft(1))
        if (pwScalar.testBit(2)) pwScalar = pwScalar.add(L.shiftLeft(2))
        passwordScalar = pwScalar

        val maskPoint = scalarMult(if (role == Role.ALICE) POINT_M else POINT_N, passwordScalar)
        val pStar = pointAdd(pPoint, maskPoint)
        val encoded = encodePoint(pStar)
        myMsg = encoded.copyOf()
        return encoded
    }

    fun processMessage(theirMsg: ByteArray): ByteArray? {
        if (myMsg.size != 32 || theirMsg.size != 32) return null
        val qStar = decodePoint(theirMsg) ?: return null
        val peerMask = scalarMult(if (role == Role.ALICE) POINT_N else POINT_M, passwordScalar)
        val q = pointAdd(qStar, pointNegate(peerMask))
        val dhShared = scalarMult(q, privateKeyScalar)
        val dhEncoded = encodePoint(dhShared)

        val sha = MessageDigest.getInstance("SHA-512")
        if (role == Role.ALICE) {
            updateLengthPrefixed(sha, myName)
            updateLengthPrefixed(sha, theirName)
            updateLengthPrefixed(sha, myMsg)
            updateLengthPrefixed(sha, theirMsg)
        } else {
            updateLengthPrefixed(sha, theirName)
            updateLengthPrefixed(sha, myName)
            updateLengthPrefixed(sha, theirMsg)
            updateLengthPrefixed(sha, myMsg)
        }
        updateLengthPrefixed(sha, dhEncoded)
        updateLengthPrefixed(sha, passwordHash)

        val sharedKey = sha.digest()
        aesKey = hkdfSha256(sharedKey, ByteArray(0), ADB_HKDF_INFO, 16)
        return sharedKey
    }

    fun encrypt(plaintext: ByteArray): ByteArray? {
        val key = aesKey ?: return null
        val nonce = buildNonce(encSeq++)
        val cipher = Cipher.getInstance("AES/GCM/NoPadding")
        cipher.init(Cipher.ENCRYPT_MODE, SecretKeySpec(key, "AES"), GCMParameterSpec(128, nonce))
        return cipher.doFinal(plaintext)
    }

    fun decrypt(ciphertext: ByteArray): ByteArray? {
        val key = aesKey ?: return null
        val nonce = buildNonce(decSeq++)
        return runCatching {
            val cipher = Cipher.getInstance("AES/GCM/NoPadding")
            cipher.init(Cipher.DECRYPT_MODE, SecretKeySpec(key, "AES"), GCMParameterSpec(128, nonce))
            cipher.doFinal(ciphertext)
        }.getOrNull()
    }

    fun clear() {
        aesKey?.fill(0)
        aesKey = null
        passwordHash.fill(0)
        myMsg.fill(0)
        privateKeyScalar = BigInteger.ZERO
        passwordScalar = BigInteger.ZERO
    }

    private fun buildNonce(seq: Long): ByteArray {
        val nonce = ByteArray(12)
        ByteBuffer.wrap(nonce).order(ByteOrder.LITTLE_ENDIAN).putLong(0, seq)
        return nonce
    }

    private fun updateLengthPrefixed(sha: MessageDigest, data: ByteArray) {
        val lenLe = ByteArray(8)
        ByteBuffer.wrap(lenLe).order(ByteOrder.LITTLE_ENDIAN).putLong(0, data.size.toLong())
        sha.update(lenLe)
        sha.update(data)
    }

    internal data class EdPoint(val x: BigInteger, val y: BigInteger)

    companion object {
        // AOSP pairing_auth.cpp passes sizeof(kClientName) which includes the trailing NUL byte.
        val ADB_CLIENT_NAME = "adb pair client\u0000".toByteArray(Charsets.US_ASCII)
        val ADB_SERVER_NAME = "adb pair server\u0000".toByteArray(Charsets.US_ASCII)
        val ADB_HKDF_INFO = "adb pairing_auth aes-128-gcm key".toByteArray(Charsets.US_ASCII)

        private val TWO = BigInteger.valueOf(2)
        private val THREE = BigInteger.valueOf(3)
        private val FOUR = BigInteger.valueOf(4)
        private val FIVE = BigInteger.valueOf(5)
        private val EIGHT = BigInteger.valueOf(8)

        // Field prime p = 2^255 - 19
        internal val P: BigInteger = BigInteger.ONE.shiftLeft(255).subtract(BigInteger.valueOf(19))

        // Subgroup prime order l = 2^252 + 27742317777372353535851937790883648493
        internal val L: BigInteger = BigInteger.ONE.shiftLeft(252)
            .add(BigInteger("27742317777372353535851937790883648493"))

        // Curve constant d = -121665 / 121666 mod p
        private val D: BigInteger = BigInteger.valueOf(-121665)
            .multiply(BigInteger.valueOf(121666).modInverse(P))
            .mod(P)

        // sqrt(-1) mod p = 2^((p-1)/4) mod p
        private val SQRT_M1: BigInteger = TWO.modPow(P.subtract(BigInteger.ONE).divide(FOUR), P)

        private val IDENTITY = EdPoint(BigInteger.ZERO, BigInteger.ONE)

        // Standard Ed25519 base point B: y = 4/5 mod p, x positive (even)
        internal val BASE_B: EdPoint = run {
            val by = FOUR.multiply(FIVE.modInverse(P)).mod(P)
            val bx = recoverX(by, false)!!
            EdPoint(bx, by)
        }

        // Exact BoringSSL crypto/curve25519/spake25519.cc points M and N
        internal val POINT_M = EdPoint(
            x = BigInteger("31406539342727633121250288103050113562375374900226415211311216773867585644232"),
            y = BigInteger("21177308356423958466833845032658859666296341766942662650232962324899758529114"),
        )

        internal val POINT_N = EdPoint(
            x = BigInteger("49918732221787544735331783592030787422991506689877079631459872391322455579424"),
            y = BigInteger("54629554431565467720832445949441049581317094546788069926228343916274969994000"),
        )

        private fun reduceModL(littleEndianBytes: ByteArray): BigInteger {
            val be = ByteArray(littleEndianBytes.size)
            for (i in littleEndianBytes.indices) {
                be[be.size - 1 - i] = littleEndianBytes[i]
            }
            return BigInteger(1, be).mod(L)
        }

        internal fun pointNegate(pt: EdPoint): EdPoint =
            EdPoint(P.subtract(pt.x).mod(P), pt.y)

        internal fun pointAdd(p1: EdPoint, p2: EdPoint): EdPoint {
            val x1x2 = p1.x.multiply(p2.x).mod(P)
            val y1y2 = p1.y.multiply(p2.y).mod(P)
            val x1y2 = p1.x.multiply(p2.y).mod(P)
            val y1x2 = p1.y.multiply(p2.x).mod(P)
            val dxy = D.multiply(x1x2).mod(P).multiply(y1y2).mod(P)

            val xNum = x1y2.add(y1x2).mod(P)
            val xDen = BigInteger.ONE.add(dxy).mod(P)
            val yNum = y1y2.add(x1x2).mod(P)
            val yDen = BigInteger.ONE.subtract(dxy).mod(P)

            return EdPoint(
                x = xNum.multiply(xDen.modInverse(P)).mod(P),
                y = yNum.multiply(yDen.modInverse(P)).mod(P),
            )
        }

        internal fun scalarMult(pt: EdPoint, scalar: BigInteger): EdPoint {
            var acc = IDENTITY
            var addend = pt
            val bitLen = scalar.bitLength()
            for (i in 0 until bitLen) {
                if (scalar.testBit(i)) {
                    acc = pointAdd(acc, addend)
                }
                addend = pointAdd(addend, addend)
            }
            return acc
        }

        internal fun encodePoint(pt: EdPoint): ByteArray {
            val yMod = pt.y.mod(P)
            val out = ByteArray(32)
            val be = yMod.toByteArray()
            for (i in be.indices) {
                val leIdx = be.size - 1 - i
                if (leIdx in 0..31) {
                    out[leIdx] = be[i]
                }
            }
            if (pt.x.mod(P).testBit(0)) {
                out[31] = (out[31].toInt() or 0x80).toByte()
            } else {
                out[31] = (out[31].toInt() and 0x7F).toByte()
            }
            return out
        }

        internal fun decodePoint(encoded: ByteArray): EdPoint? {
            if (encoded.size != 32) return null
            val xOdd = (encoded[31].toInt() and 0x80) != 0
            val copy = encoded.copyOf()
            copy[31] = (copy[31].toInt() and 0x7F).toByte()
            val be = ByteArray(32)
            for (i in 0..31) {
                be[31 - i] = copy[i]
            }
            val y = BigInteger(1, be)
            if (y >= P) return null
            val x = recoverX(y, xOdd) ?: return null
            return EdPoint(x, y)
        }

        private fun recoverX(y: BigInteger, xOdd: Boolean): BigInteger? {
            val y2 = y.multiply(y).mod(P)
            val u = y2.subtract(BigInteger.ONE).mod(P)
            val v = D.multiply(y2).add(BigInteger.ONE).mod(P)
            if (v == BigInteger.ZERO) return null
            val x2 = u.multiply(v.modInverse(P)).mod(P)
            if (x2 == BigInteger.ZERO) {
                return if (xOdd) null else BigInteger.ZERO
            }
            var x = x2.modPow(P.add(THREE).divide(EIGHT), P)
            if (x.multiply(x).mod(P) != x2) {
                x = x.multiply(SQRT_M1).mod(P)
            }
            if (x.multiply(x).mod(P) != x2) {
                return null
            }
            if (x.testBit(0) != xOdd) {
                x = P.subtract(x).mod(P)
            }
            return x
        }

        internal fun hkdfSha256(ikm: ByteArray, salt: ByteArray, info: ByteArray, length: Int): ByteArray {
            val effectiveSalt = if (salt.isEmpty()) ByteArray(32) else salt
            val extractMac = Mac.getInstance("HmacSHA256")
            extractMac.init(SecretKeySpec(effectiveSalt, "HmacSHA256"))
            val prk = extractMac.doFinal(ikm)

            val expandMac = Mac.getInstance("HmacSHA256")
            expandMac.init(SecretKeySpec(prk, "HmacSHA256"))

            val out = ByteArray(length)
            var t = ByteArray(0)
            var offset = 0
            var counter = 1
            while (offset < length) {
                expandMac.reset()
                expandMac.update(t)
                expandMac.update(info)
                expandMac.update(counter.toByte())
                t = expandMac.doFinal()
                val copyLen = minOf(t.size, length - offset)
                System.arraycopy(t, 0, out, offset, copyLen)
                offset += copyLen
                counter++
            }
            prk.fill(0)
            return out
        }
    }
}
