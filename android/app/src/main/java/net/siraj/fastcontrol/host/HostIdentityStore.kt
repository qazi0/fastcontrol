package net.siraj.fastcontrol.host

import android.content.Context
import android.os.Build
import android.security.keystore.KeyGenParameterSpec
import android.security.keystore.KeyProperties
import net.siraj.fastcontrol.bridge.MdConstants
import net.siraj.fastcontrol.bridge.ScreenNative
import net.siraj.fastcontrol.session.ScreenCryptoProvider
import net.siraj.fastcontrol.session.ScreenIdentityStoreException
import org.json.JSONArray
import org.json.JSONObject
import java.io.ByteArrayInputStream
import java.io.File
import java.io.FileOutputStream
import java.nio.file.AtomicMoveNotSupportedException
import java.nio.file.Files
import java.nio.file.StandardCopyOption
import java.security.KeyStore
import java.security.SecureRandom
import java.security.cert.CertificateFactory
import java.security.cert.X509Certificate
import java.util.Base64
import java.util.concurrent.Executors
import javax.crypto.Cipher
import javax.crypto.KeyGenerator
import javax.crypto.SecretKey
import javax.crypto.spec.GCMParameterSpec

data class PairedHostClient(
    val clientX25519PkB64: String,
    val clientEd25519PkB64: String,
    val deviceName: String,
    val handshakeSeqFloor: Long = 0L,
) {
    fun x25519Bytes(): ByteArray = Base64.getUrlDecoder().decode(clientX25519PkB64)
    fun ed25519Bytes(): ByteArray = Base64.getUrlDecoder().decode(clientEd25519PkB64)

    fun toJson(): JSONObject = JSONObject()
        .put("clientX25519PkB64", clientX25519PkB64)
        .put("clientEd25519PkB64", clientEd25519PkB64)
        .put("deviceName", deviceName)
        .put("handshakeSeqFloor", handshakeSeqFloor)

    companion object {
        fun fromJson(obj: JSONObject): PairedHostClient? {
            val x = obj.optString("clientX25519PkB64").trim()
            val e = obj.optString("clientEd25519PkB64").trim()
            if (x.isEmpty() || e.isEmpty()) return null
            return PairedHostClient(
                clientX25519PkB64 = x,
                clientEd25519PkB64 = e,
                deviceName = obj.optString("deviceName", "Mac").ifBlank { "Mac" },
                handshakeSeqFloor = obj.optLong("handshakeSeqFloor", 0L).coerceAtLeast(0L),
            )
        }
    }
}

data class AndroidHostSettings(
    val enabled: Boolean = false,
    val hostName: String = "Android",
    val httpPort: Int = DEFAULT_HTTP_PORT,
    val udpPort: Int = MdConstants.DEFAULT_PORT,
    val useTls: Boolean = true,
    val autoSyncClipboard: Boolean = true,
    val allowScreenOff: Boolean = true,
) {
    companion object {
        const val DEFAULT_HTTP_PORT = 8787
    }
}

private class AndroidKeystoreHostCrypto : ScreenCryptoProvider {
    private fun getOrCreateMasterKey(): SecretKey {
        try {
            val ks = KeyStore.getInstance(ANDROID_KEYSTORE).apply { load(null) }
            val existing = ks.getEntry(KEY_ALIAS, null) as? KeyStore.SecretKeyEntry
            if (existing != null) return existing.secretKey
            val keyGen = KeyGenerator.getInstance(KeyProperties.KEY_ALGORITHM_AES, ANDROID_KEYSTORE)
            val spec = KeyGenParameterSpec.Builder(
                KEY_ALIAS,
                KeyProperties.PURPOSE_ENCRYPT or KeyProperties.PURPOSE_DECRYPT,
            )
                .setBlockModes(KeyProperties.BLOCK_MODE_GCM)
                .setEncryptionPaddings(KeyProperties.ENCRYPTION_PADDING_NONE)
                .setKeySize(256)
                .setRandomizedEncryptionRequired(true)
                .build()
            keyGen.init(spec)
            return keyGen.generateKey()
        } catch (ex: Throwable) {
            throw ScreenIdentityStoreException("Android Keystore Unavailable", ex)
        }
    }

    override fun encrypt(plaintext: ByteArray): ByteArray {
        try {
            val cipher = Cipher.getInstance(TRANSFORMATION)
            cipher.init(Cipher.ENCRYPT_MODE, getOrCreateMasterKey())
            val iv = cipher.iv
            val ct = cipher.doFinal(plaintext)
            val out = ByteArray(1 + iv.size + ct.size)
            out[0] = iv.size.toByte()
            System.arraycopy(iv, 0, out, 1, iv.size)
            System.arraycopy(ct, 0, out, 1 + iv.size, ct.size)
            return out
        } catch (ex: ScreenIdentityStoreException) {
            throw ex
        } catch (ex: Throwable) {
            throw ScreenIdentityStoreException("Failed To Encrypt Host Store", ex)
        }
    }

    override fun decrypt(blob: ByteArray): ByteArray {
        if (blob.size <= 17) throw ScreenIdentityStoreException("Corrupted Host Store")
        val ivLen = blob[0].toInt() and 0xFF
        if (ivLen !in 12..16 || blob.size <= 1 + ivLen + 16) {
            throw ScreenIdentityStoreException("Invalid Host Store IV")
        }
        try {
            val iv = blob.copyOfRange(1, 1 + ivLen)
            val ct = blob.copyOfRange(1 + ivLen, blob.size)
            val cipher = Cipher.getInstance(TRANSFORMATION)
            cipher.init(Cipher.DECRYPT_MODE, getOrCreateMasterKey(), GCMParameterSpec(128, iv))
            return cipher.doFinal(ct)
        } catch (ex: ScreenIdentityStoreException) {
            throw ex
        } catch (ex: Throwable) {
            throw ScreenIdentityStoreException("Failed To Decrypt Host Store", ex)
        }
    }

    companion object {
        private const val ANDROID_KEYSTORE = "AndroidKeyStore"
        private const val KEY_ALIAS = "fastcontrol_android_host_v1"
        private const val TRANSFORMATION = "AES/GCM/NoPadding"
    }
}

/**
 * Hardware-backed encrypted storage for FastControl Android Host credentials:
 * - Bearer auth token (256-bit hex)
 * - UDP X25519+Ed25519 host identity seeds (64 bytes)
 * - Self-signed ECDSA P-256 TLS keypair + X.509 cert (with stable SPKI SHA-256 pin)
 * - Paired client devices (restored into md_transport_host on restart)
 * - UID-2000 shell daemon IPC secret (received via DUMP broadcast or scoped external files dir)
 */
class HostIdentityStore internal constructor(
    private val storeDir: File,
    private val externalFilesDirProvider: () -> File?,
    private val crypto: ScreenCryptoProvider,
    private val udpSeedGenerator: () -> ByteArray?,
    private val prefsStorage: (() -> android.content.SharedPreferences)? = null,
    private val defaultHostNameProvider: () -> String = { sanitizeHostName(Build.MODEL) },
) {
    constructor(context: Context) : this(
        storeDir = File(context.applicationContext.noBackupFilesDir, "android_host_v1"),
        externalFilesDirProvider = { context.applicationContext.getExternalFilesDir(null) },
        crypto = AndroidKeystoreHostCrypto(),
        udpSeedGenerator = {
            ScreenNative.ensureLoaded()
            ScreenNative.nativeGenerateIdentity()
        },
        prefsStorage = {
            context.applicationContext.getSharedPreferences(PREFS_FILE, Context.MODE_PRIVATE)
        },
    )

    private data class FileStamp(val mtime: Long = -1L, val length: Long = -1L)

    private val lock = Any()
    private val rng = SecureRandom()
    private val secretsFile = File(storeDir, "host_secrets.enc")
    private val tlsFile = File(storeDir, "host_tls.enc")
    private val peersFile = File(storeDir, "host_peers.enc")

    @Volatile private var cachedShellSecret: ByteArray? = null
    private var cachedShellSecretHex: String = ""
    private var cachedExtFileMtime: Long = -1L
    @Volatile private var cachedSecretsStamp = FileStamp()
    @Volatile private var cachedPairedClients: List<PairedHostClient>? = null
    @Volatile private var cachedPeersStamp = FileStamp()

    private fun currentFileStamp(file: File): FileStamp =
        if (file.isFile) FileStamp(file.lastModified(), file.length()) else FileStamp()

    fun loadSettings(): AndroidHostSettings {
        val p = prefsStorage?.invoke()
        val fallbackName = defaultHostNameProvider()
        if (p == null) return AndroidHostSettings(hostName = fallbackName)
        return AndroidHostSettings(
            enabled = p.getBoolean(KEY_ENABLED, false),
            hostName = p.getString(KEY_HOST_NAME, fallbackName)?.ifBlank { fallbackName } ?: fallbackName,
            httpPort = p.getInt(KEY_HTTP_PORT, AndroidHostSettings.DEFAULT_HTTP_PORT).coerceIn(1024, 65535),
            udpPort = p.getInt(KEY_UDP_PORT, MdConstants.DEFAULT_PORT).coerceIn(1024, 65535),
            useTls = p.getBoolean(KEY_USE_TLS, true),
            autoSyncClipboard = p.getBoolean(KEY_AUTO_SYNC_CLIPBOARD, true),
            allowScreenOff = p.getBoolean(KEY_ALLOW_SCREEN_OFF, true),
        )
    }

    fun saveSettings(settings: AndroidHostSettings) {
        val p = prefsStorage?.invoke() ?: return
        p.edit()
            .putBoolean(KEY_ENABLED, settings.enabled)
            .putString(KEY_HOST_NAME, sanitizeHostName(settings.hostName))
            .putInt(KEY_HTTP_PORT, settings.httpPort.coerceIn(1024, 65535))
            .putInt(KEY_UDP_PORT, settings.udpPort.coerceIn(1024, 65535))
            .putBoolean(KEY_USE_TLS, settings.useTls)
            .putBoolean(KEY_AUTO_SYNC_CLIPBOARD, settings.autoSyncClipboard)
            .putBoolean(KEY_ALLOW_SCREEN_OFF, settings.allowScreenOff)
            .apply()
    }

    fun isHostEnabled(): Boolean = prefsStorage?.invoke()?.getBoolean(KEY_ENABLED, false) == true

    fun setHostEnabled(enabled: Boolean) {
        prefsStorage?.invoke()?.edit()?.putBoolean(KEY_ENABLED, enabled)?.apply()
    }

    fun loadOrCreateBearerToken(): String = synchronized(lock) {
        synchronized(diskLock) {
            val obj = readSecretsJsonLocked()
            val existing = obj.optString("bearerToken").trim()
            if (existing.length >= 32) return existing
            val fresh = randomHex(32)
            obj.put("bearerToken", fresh)
            writeSecretsJsonLocked(obj)
            cachedSecretsStamp = currentFileStamp(secretsFile)
            fresh
        }
    }

    fun rotateBearerToken(): String = synchronized(lock) {
        synchronized(diskLock) {
            val obj = readSecretsJsonLocked()
            val fresh = randomHex(32)
            obj.put("bearerToken", fresh)
            writeSecretsJsonLocked(obj)
            cachedSecretsStamp = currentFileStamp(secretsFile)
            fresh
        }
    }

    fun loadOrCreateUdpIdentitySeeds(): ByteArray = synchronized(lock) {
        synchronized(diskLock) {
            val obj = readSecretsJsonLocked()
            val existingB64 = obj.optString("udpSeedsB64").trim()
            if (existingB64.isNotEmpty()) {
                val decoded = runCatching { Base64.getUrlDecoder().decode(existingB64) }.getOrNull()
                if (decoded != null && decoded.size == 64) return decoded
            }
            val fresh = udpSeedGenerator()
                ?: throw ScreenIdentityStoreException("Host UDP Identity Generation Failed")
            if (fresh.size != 64) {
                throw ScreenIdentityStoreException("Unexpected Host UDP Seed Length ${fresh.size}")
            }
            obj.put("udpSeedsB64", Base64.getUrlEncoder().withoutPadding().encodeToString(fresh))
            writeSecretsJsonLocked(obj)
            cachedSecretsStamp = currentFileStamp(secretsFile)
            fresh
        }
    }

    fun invalidateShellSecretCache() = synchronized(lock) {
        cachedShellSecret = null
        cachedShellSecretHex = ""
        cachedExtFileMtime = -1L
        cachedSecretsStamp = FileStamp()
    }

    fun saveShellIpcSecretHex(secretHex: String) = synchronized(lock) {
        val clean = secretHex.trim().lowercase()
        if (!HEX_64_REGEX.matches(clean)) return@synchronized
        externalFilesDirProvider()?.let { dir ->
            val extFile = File(dir, SHELL_SECRET_FILE_NAME)
            if (extFile.exists()) {
                runCatching { extFile.delete() }
            }
        }
        cachedExtFileMtime = -1L
        synchronized(diskLock) {
            val obj = readSecretsJsonLocked()
            if (obj.optString("shellSecretHex") != clean) {
                obj.put("shellSecretHex", clean)
                writeSecretsJsonLocked(obj)
            }
            cachedSecretsStamp = currentFileStamp(secretsFile)
        }
        cachedShellSecretHex = clean
        cachedShellSecret = hexToBytes(clean)
    }

    /**
     * Loads the 32-byte shell IPC secret using an in-memory cache so session connects never
     * hit AndroidKeyStore binder IPC on the hot path, while reloading immediately whenever
     * `host_secrets.enc` or `shell_ipc.secret` changes (or [invalidateShellSecretCache] is called).
     * Lock order invariant: strictly `lock -> diskLock`; background persistence acquires only `diskLock`.
     */
    fun loadShellIpcSecretBytes(): ByteArray? = synchronized(lock) {
        val extFile = externalFilesDirProvider()?.let { File(it, SHELL_SECRET_FILE_NAME) }
        if (extFile != null && extFile.isFile) {
            val mtime = extFile.lastModified()
            val cur = cachedShellSecret
            if (cur != null && mtime == cachedExtFileMtime) {
                return cur.copyOf()
            }
            val raw = runCatching { extFile.readText(Charsets.UTF_8).trim().lowercase() }.getOrNull()
            if (raw != null && HEX_64_REGEX.matches(raw)) {
                cachedExtFileMtime = mtime
                val bytes = hexToBytes(raw)
                cachedShellSecret = bytes
                if (cachedShellSecretHex != raw) {
                    cachedShellSecretHex = raw
                    persistExecutor.execute {
                        synchronized(diskLock) {
                            val obj = readSecretsJsonLocked()
                            if (obj.optString("shellSecretHex") != raw) {
                                obj.put("shellSecretHex", raw)
                                runCatching { writeSecretsJsonLocked(obj) }
                            }
                            cachedSecretsStamp = currentFileStamp(secretsFile)
                        }
                    }
                }
                return bytes.copyOf()
            }
        }
        val secStamp = currentFileStamp(secretsFile)
        cachedShellSecret?.let { cur ->
            if (secStamp == cachedSecretsStamp) {
                return cur.copyOf()
            }
        }
        val stored = synchronized(diskLock) {
            val text = readSecretsJsonLocked().optString("shellSecretHex").trim().lowercase()
            cachedSecretsStamp = currentFileStamp(secretsFile)
            text
        }
        if (HEX_64_REGEX.matches(stored)) {
            cachedShellSecretHex = stored
            val bytes = hexToBytes(stored)
            cachedShellSecret = bytes
            bytes.copyOf()
        } else {
            cachedShellSecret = null
            cachedShellSecretHex = ""
            null
        }
    }

    internal fun loadOrRefreshTlsMaterial(
        commonName: String,
        dnsSans: List<String>,
        ipSans: List<String>,
    ): HostTlsMaterial = synchronized(lock) {
        val wantedSanSig = SelfSignedTlsCert.sanSignature(dnsSans, ipSans)
        val existing = readTlsMaterialLocked()
        if (existing != null && existing.sanSignature == wantedSanSig) {
            return existing
        }
        val existingPubDer = existing?.let {
            runCatching {
                val cert = CertificateFactory.getInstance("X.509")
                    .generateCertificate(ByteArrayInputStream(it.certDer)) as X509Certificate
                cert.publicKey.encoded
            }.getOrNull()
        }
        val material = SelfSignedTlsCert.generate(
            commonName = commonName,
            dnsSans = dnsSans,
            ipSans = ipSans,
            existingPrivateKeyPkcs8 = existing?.privateKeyPkcs8,
            existingPublicKeyX509 = existingPubDer,
        )
        writeTlsMaterialLocked(material)
        material
    }

    fun loadPairedClients(): List<PairedHostClient> = synchronized(lock) {
        val stamp = currentFileStamp(peersFile)
        cachedPairedClients?.let { cur ->
            if (stamp == cachedPeersStamp) {
                return cur
            }
        }
        synchronized(diskLock) {
            cachedPeersStamp = currentFileStamp(peersFile)
            val blob = readFile(peersFile) ?: return emptyList<PairedHostClient>().also { cachedPairedClients = it }
            val raw = runCatching { crypto.decrypt(blob) }.getOrNull()
                ?: return emptyList<PairedHostClient>().also { cachedPairedClients = it }
            val arr = runCatching { JSONArray(String(raw, Charsets.UTF_8)) }.getOrNull()
                ?: return emptyList<PairedHostClient>().also { cachedPairedClients = it }
            val out = ArrayList<PairedHostClient>(arr.length())
            for (i in 0 until arr.length()) {
                val item = arr.optJSONObject(i) ?: continue
                PairedHostClient.fromJson(item)?.let { out += it }
            }
            val snapshot = out.toList()
            cachedPairedClients = snapshot
            snapshot
        }
    }

    /**
     * Updates the in-memory paired client cache immediately and persists encrypted disk state
     * asynchronously via the shared single-writer executor (strictly acquiring `diskLock` only,
     * never re-entering `lock`, preventing any AB-BA lock inversion).
     */
    fun upsertPairedClient(client: PairedHostClient) {
        val toPersist: List<PairedHostClient>? = synchronized(lock) {
            val list = loadPairedClients().toMutableList()
            val idx = list.indexOfFirst { it.clientX25519PkB64 == client.clientX25519PkB64 }
            val next = if (idx >= 0) {
                val prev = list[idx]
                val merged = client.copy(
                    handshakeSeqFloor = maxOf(prev.handshakeSeqFloor, client.handshakeSeqFloor),
                )
                if (merged == prev) return@synchronized null
                list[idx] = merged
                list.toList()
            } else {
                list.add(client)
                list.toList()
            }
            cachedPairedClients = next
            next
        }
        if (toPersist != null) {
            persistExecutor.execute {
                synchronized(diskLock) {
                    val latest = cachedPairedClients ?: toPersist
                    runCatching { savePairedClientsLocked(latest) }
                    cachedPeersStamp = currentFileStamp(peersFile)
                }
            }
        }
    }

    fun revokePairedClient(clientX25519PkB64: String): Boolean = synchronized(lock) {
        val list = loadPairedClients().toMutableList()
        val removed = list.removeAll { it.clientX25519PkB64 == clientX25519PkB64 }
        if (removed) {
            val snapshot = list.toList()
            cachedPairedClients = snapshot
            synchronized(diskLock) {
                savePairedClientsLocked(snapshot)
                cachedPeersStamp = currentFileStamp(peersFile)
            }
        }
        removed
    }

    private fun savePairedClientsLocked(list: List<PairedHostClient>) {
        val arr = JSONArray()
        for (c in list) arr.put(c.toJson())
        writeAtomic(peersFile, crypto.encrypt(arr.toString().toByteArray(Charsets.UTF_8)))
    }

    private fun readSecretsJsonLocked(): JSONObject {
        val blob = readFile(secretsFile) ?: return JSONObject()
        val raw = runCatching { crypto.decrypt(blob) }.getOrNull() ?: return JSONObject()
        return runCatching { JSONObject(String(raw, Charsets.UTF_8)) }.getOrDefault(JSONObject())
    }

    private fun writeSecretsJsonLocked(obj: JSONObject) {
        writeAtomic(secretsFile, crypto.encrypt(obj.toString().toByteArray(Charsets.UTF_8)))
    }

    private fun readTlsMaterialLocked(): HostTlsMaterial? {
        val blob = readFile(tlsFile) ?: return null
        val raw = runCatching { crypto.decrypt(blob) }.getOrNull() ?: return null
        val obj = runCatching { JSONObject(String(raw, Charsets.UTF_8)) }.getOrNull() ?: return null
        val keyB64 = obj.optString("keyPkcs8B64")
        val certB64 = obj.optString("certDerB64")
        val pin = obj.optString("pinHex")
        val sanSig = obj.optString("sanSignature")
        if (keyB64.isEmpty() || certB64.isEmpty() || pin.length != 64) return null
        val keyBytes = runCatching { Base64.getUrlDecoder().decode(keyB64) }.getOrNull() ?: return null
        val certBytes = runCatching { Base64.getUrlDecoder().decode(certB64) }.getOrNull() ?: return null
        return HostTlsMaterial(keyBytes, certBytes, pin, sanSig)
    }

    private fun writeTlsMaterialLocked(m: HostTlsMaterial) {
        val obj = JSONObject()
            .put("keyPkcs8B64", Base64.getUrlEncoder().withoutPadding().encodeToString(m.privateKeyPkcs8))
            .put("certDerB64", Base64.getUrlEncoder().withoutPadding().encodeToString(m.certDer))
            .put("pinHex", m.pinHex)
            .put("sanSignature", m.sanSignature)
        writeAtomic(tlsFile, crypto.encrypt(obj.toString().toByteArray(Charsets.UTF_8)))
    }

    private fun readFile(file: File): ByteArray? =
        if (!file.exists()) null else runCatching { file.readBytes() }.getOrNull()

    private fun writeAtomic(target: File, data: ByteArray) {
        val parent = target.parentFile ?: storeDir
        val tmp = File(parent, "${target.name}.tmp.${System.nanoTime()}")
        try {
            if (!parent.exists()) parent.mkdirs()
            FileOutputStream(tmp).use { fos ->
                fos.write(data)
                fos.fd.sync()
            }
            tmp.setReadable(false, false)
            tmp.setReadable(true, true)
            tmp.setWritable(false, false)
            tmp.setWritable(true, true)
            try {
                Files.move(tmp.toPath(), target.toPath(), StandardCopyOption.REPLACE_EXISTING, StandardCopyOption.ATOMIC_MOVE)
            } catch (_: AtomicMoveNotSupportedException) {
                Files.move(tmp.toPath(), target.toPath(), StandardCopyOption.REPLACE_EXISTING)
            }
        } catch (ex: Throwable) {
            runCatching { tmp.delete() }
            throw ScreenIdentityStoreException("Atomic Host Write Failed", ex)
        }
    }

    private fun randomHex(byteCount: Int): String {
        val bytes = ByteArray(byteCount)
        rng.nextBytes(bytes)
        val chars = "0123456789abcdef"
        val out = CharArray(byteCount * 2)
        for (i in bytes.indices) {
            val v = bytes[i].toInt() and 0xFF
            out[i * 2] = chars[v ushr 4]
            out[i * 2 + 1] = chars[v and 0x0F]
        }
        return String(out)
    }

    companion object {
        private const val PREFS_FILE = "fastcontrol_android_host_prefs"
        private val diskLock = Any()
        private val persistExecutor = Executors.newSingleThreadExecutor { r ->
            Thread(r, "fc-host-store-io").apply { isDaemon = true }
        }
        private const val KEY_ENABLED = "host_enabled"
        private const val KEY_HOST_NAME = "host_name"
        private const val KEY_HTTP_PORT = "http_port"
        private const val KEY_UDP_PORT = "udp_port"
        private const val KEY_USE_TLS = "use_tls"
        private const val KEY_AUTO_SYNC_CLIPBOARD = "auto_sync_clipboard"
        private const val KEY_ALLOW_SCREEN_OFF = "allow_screen_off"
        const val SHELL_SECRET_FILE_NAME = "shell_ipc.secret"
        private val HEX_64_REGEX = Regex("^[0-9a-f]{64}$")

        fun sanitizeHostName(raw: String?): String {
            val cleaned = raw?.trim()?.replace(Regex("\\s+"), " ")?.take(48).orEmpty()
            return cleaned.ifEmpty { "Android" }
        }

        fun hexToBytes(hex: String): ByteArray {
            val len = hex.length / 2
            val out = ByteArray(len)
            for (i in 0 until len) {
                out[i] = ((Character.digit(hex[i * 2], 16) shl 4) or Character.digit(hex[i * 2 + 1], 16)).toByte()
            }
            return out
        }
    }
}
