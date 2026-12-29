package net.siraj.fastcontrol.session

import android.content.Context
import android.security.keystore.KeyGenParameterSpec
import android.security.keystore.KeyProperties
import net.siraj.fastcontrol.bridge.MdConstants
import net.siraj.fastcontrol.bridge.ScreenNative
import org.json.JSONObject
import java.io.File
import java.io.FileOutputStream
import java.io.IOException
import java.nio.file.AtomicMoveNotSupportedException
import java.nio.file.Files
import java.nio.file.StandardCopyOption
import java.security.KeyStore
import java.util.Base64
import javax.crypto.Cipher
import javax.crypto.KeyGenerator
import javax.crypto.SecretKey
import javax.crypto.spec.GCMParameterSpec

class ScreenIdentityStoreException(message: String, cause: Throwable? = null) : IOException(message, cause)

interface ScreenCryptoProvider {
    @Throws(ScreenIdentityStoreException::class)
    fun encrypt(plaintext: ByteArray): ByteArray

    @Throws(ScreenIdentityStoreException::class)
    fun decrypt(blob: ByteArray): ByteArray
}

private class AndroidKeystoreScreenCrypto : ScreenCryptoProvider {
    private fun getOrCreateMasterKey(): SecretKey {
        try {
            val ks = KeyStore.getInstance(ANDROID_KEYSTORE).apply { load(null) }
            val existing = ks.getEntry(KEY_ALIAS, null) as? KeyStore.SecretKeyEntry
            if (existing != null) {
                return existing.secretKey
            }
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
            throw ScreenIdentityStoreException("Failed To Encrypt Screen Identity", ex)
        }
    }

    override fun decrypt(blob: ByteArray): ByteArray {
        if (blob.size <= 17) {
            throw ScreenIdentityStoreException("Corrupted Encrypted Screen Store")
        }
        val ivLen = blob[0].toInt() and 0xFF
        if (ivLen !in 12..16 || blob.size <= 1 + ivLen + 16) {
            throw ScreenIdentityStoreException("Invalid GCM IV Metadata")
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
            throw ScreenIdentityStoreException("Failed To Decrypt Screen Identity", ex)
        }
    }

    companion object {
        private const val ANDROID_KEYSTORE = "AndroidKeyStore"
        private const val KEY_ALIAS = "fastcontrol_screen_identity_v1"
        private const val TRANSFORMATION = "AES/GCM/NoPadding"
    }
}

data class ScreenHostMeta(
    val serverId: String,
    val hostX25519PkB64: String,
    val hostEd25519PkB64: String = "",
    val udpPort: Int = MdConstants.DEFAULT_PORT,
    val lastHandshakeSeq: Long = 0L,
    val preferredCodec: String = "hevc",
    val preferredPreset: Int = MdConstants.QUALITY_BALANCED,
    val preferredFps: Int = 60,
) {
    fun hostX25519PkBytes(): ByteArray =
        Base64.getUrlDecoder().decode(hostX25519PkB64)

    fun toJson(): JSONObject = JSONObject()
        .put("serverId", serverId)
        .put("hostX25519PkB64", hostX25519PkB64)
        .put("hostEd25519PkB64", hostEd25519PkB64)
        .put("udpPort", udpPort)
        .put("lastHandshakeSeq", lastHandshakeSeq)
        .put("preferredCodec", preferredCodec)
        .put("preferredPreset", preferredPreset)
        .put("preferredFps", preferredFps)

    companion object {
        fun fromJson(serverId: String, obj: JSONObject): ScreenHostMeta? {
            val pk = obj.optString("hostX25519PkB64").trim()
            if (pk.isEmpty()) return null
            return ScreenHostMeta(
                serverId = serverId,
                hostX25519PkB64 = pk,
                hostEd25519PkB64 = obj.optString("hostEd25519PkB64", ""),
                udpPort = obj.optInt("udpPort", MdConstants.DEFAULT_PORT).coerceIn(1, 65535),
                lastHandshakeSeq = obj.optLong("lastHandshakeSeq", 0L).coerceAtLeast(0L),
                preferredCodec = obj.optString("preferredCodec", "hevc").ifBlank { "hevc" },
                preferredPreset = obj.optInt("preferredPreset", MdConstants.QUALITY_BALANCED).coerceIn(0, 2),
                preferredFps = obj.optInt("preferredFps", 60).coerceIn(15, 120),
            )
        }
    }
}

data class ScreenClientPrefs(
    val mouseMode: MouseMode = MouseMode.TRACKPAD,
    val cursorHighlight: Boolean = true,
    val dictationEngine: DictationEngine = DictationEngine.PARAKEET,
    val autoSyncClipboard: Boolean = true,
    val streamAudio: Boolean = false,
) {
    fun toJson(): JSONObject = JSONObject()
        .put("mouseMode", if (mouseMode == MouseMode.DIRECT) "direct" else "trackpad")
        .put("cursorHighlight", cursorHighlight)
        .put("dictationEngine", when (dictationEngine) {
            DictationEngine.PARAKEET -> "parakeet"
            DictationEngine.WHISPER -> "whisper"
            DictationEngine.ANDROID -> "android"
        })
        .put("autoSyncClipboard", autoSyncClipboard)
        .put("streamAudio", streamAudio)
}

/**
 * Hardware-backed Android Keystore store for this phone's persistent X25519+Ed25519 screen
 * transport seed plus per-FastControl-Server handshake sequence and stream preferences.
 * Paired computers remain owned solely by Store.kt ("relay" SharedPreferences).
 */
class ScreenIdentityStore internal constructor(
    private val storeDir: File,
    private val crypto: ScreenCryptoProvider,
    private val seedGenerator: () -> ByteArray?,
    private val prefsStorage: (() -> android.content.SharedPreferences)? = null,
) {
    constructor(context: Context) : this(
        storeDir = File(context.applicationContext.noBackupFilesDir, "screen_identity_v1"),
        crypto = AndroidKeystoreScreenCrypto(),
        seedGenerator = {
            ScreenNative.ensureLoaded()
            ScreenNative.nativeGenerateIdentity()
        },
        prefsStorage = {
            context.applicationContext.getSharedPreferences(PREFS_FILE, Context.MODE_PRIVATE)
        },
    )

    private val lock = Any()
    private val identityFile = File(storeDir, "identity.enc")
    private val metaFile = File(storeDir, "hosts_meta.enc")

    private fun readFileWrapped(file: File): ByteArray? = try {
        if (!file.exists()) null else file.readBytes()
    } catch (ex: Throwable) {
        throw ScreenIdentityStoreException("Failed To Read ${file.name}", ex)
    }

    private fun writeAtomic(target: File, data: ByteArray) {
        val parent = target.parentFile ?: storeDir
        val tmp = File(parent, "${target.name}.tmp.${System.nanoTime()}")
        try {
            if (!parent.exists() && !parent.mkdirs() && !parent.exists()) {
                throw ScreenIdentityStoreException("Failed To Create Screen Store Directory")
            }
            FileOutputStream(tmp).use { fos ->
                fos.write(data)
                fos.fd.sync()
            }
            tmp.setReadable(false, false)
            tmp.setReadable(true, true)
            tmp.setWritable(false, false)
            tmp.setWritable(true, true)
            try {
                Files.move(
                    tmp.toPath(),
                    target.toPath(),
                    StandardCopyOption.REPLACE_EXISTING,
                    StandardCopyOption.ATOMIC_MOVE,
                )
            } catch (_: AtomicMoveNotSupportedException) {
                Files.move(
                    tmp.toPath(),
                    target.toPath(),
                    StandardCopyOption.REPLACE_EXISTING,
                )
            }
        } catch (ex: ScreenIdentityStoreException) {
            runCatching { tmp.delete() }
            throw ex
        } catch (ex: Throwable) {
            runCatching { tmp.delete() }
            throw ScreenIdentityStoreException("Atomic Write Failed For ${target.name}", ex)
        }
    }

    @Throws(ScreenIdentityStoreException::class)
    fun loadOrCreateIdentitySeeds(): ByteArray = synchronized(lock) {
        val existing = readFileWrapped(identityFile)
        if (existing != null) {
            val decrypted = crypto.decrypt(existing)
            if (decrypted.size != SEED_BYTES_LEN) {
                throw ScreenIdentityStoreException("Unexpected Identity Length ${decrypted.size}")
            }
            return decrypted
        }
        val generated = try {
            seedGenerator()
        } catch (ex: Throwable) {
            throw ScreenIdentityStoreException("Identity Generation Failed", ex)
        } ?: throw ScreenIdentityStoreException("Identity Generation Returned Null")
        if (generated.size != SEED_BYTES_LEN) {
            throw ScreenIdentityStoreException("Generated Identity Length ${generated.size}")
        }
        writeAtomic(identityFile, crypto.encrypt(generated))
        return generated
    }

    @Throws(ScreenIdentityStoreException::class)
    fun loadAllHostMeta(): Map<String, ScreenHostMeta> = synchronized(lock) {
        val blob = readFileWrapped(metaFile) ?: return emptyMap()
        val raw = crypto.decrypt(blob)
        return try {
            val root = JSONObject(String(raw, Charsets.UTF_8))
            val out = LinkedHashMap<String, ScreenHostMeta>()
            val keys = root.keys()
            while (keys.hasNext()) {
                val sid = keys.next()
                val obj = root.optJSONObject(sid) ?: continue
                ScreenHostMeta.fromJson(sid, obj)?.let { out[sid] = it }
            }
            out
        } catch (ex: Throwable) {
            throw ScreenIdentityStoreException("Malformed Screen Host Metadata", ex)
        }
    }

    @Throws(ScreenIdentityStoreException::class)
    fun findHostMeta(serverId: String): ScreenHostMeta? = synchronized(lock) {
        loadAllHostMeta()[serverId]
    }

    @Throws(ScreenIdentityStoreException::class)
    fun upsertHostMeta(meta: ScreenHostMeta): ScreenHostMeta = synchronized(lock) {
        val map = loadAllHostMeta().toMutableMap()
        val prev = map[meta.serverId]
        val merged = if (prev != null && prev.hostX25519PkB64 == meta.hostX25519PkB64) {
            meta.copy(lastHandshakeSeq = maxOf(prev.lastHandshakeSeq, meta.lastHandshakeSeq))
        } else {
            meta
        }
        map[meta.serverId] = merged
        saveMetaLocked(map)
        merged
    }

    @Throws(ScreenIdentityStoreException::class)
    fun reserveNextHandshakeSeq(serverId: String, floorSeq: Long = 0L): Long = synchronized(lock) {
        val map = loadAllHostMeta().toMutableMap()
        val prev = map[serverId]
            ?: throw ScreenIdentityStoreException("Screen Host Not Bootstrapped")
        val nextSeq = maxOf(prev.lastHandshakeSeq, floorSeq) + 1L
        map[serverId] = prev.copy(lastHandshakeSeq = nextSeq)
        saveMetaLocked(map)
        nextSeq
    }

    @Throws(ScreenIdentityStoreException::class)
    fun advanceHandshakeSeq(serverId: String, newSeq: Long) = synchronized(lock) {
        if (newSeq <= 0L) return@synchronized
        val map = loadAllHostMeta().toMutableMap()
        val prev = map[serverId] ?: return@synchronized
        if (newSeq > prev.lastHandshakeSeq) {
            map[serverId] = prev.copy(lastHandshakeSeq = newSeq)
            saveMetaLocked(map)
        }
    }

    fun pruneRemovedServers(validServerIds: Set<String>) {
        synchronized(lock) {
            runCatching {
                val map = loadAllHostMeta().toMutableMap()
                if (map.keys.retainAll(validServerIds)) {
                    saveMetaLocked(map)
                }
            }
        }
    }

    private fun saveMetaLocked(map: Map<String, ScreenHostMeta>) {
        val root = JSONObject()
        for ((sid, meta) in map) {
            root.put(sid, meta.toJson())
        }
        val bytes = root.toString().toByteArray(Charsets.UTF_8)
        writeAtomic(metaFile, crypto.encrypt(bytes))
    }

    fun loadClientPrefs(): ScreenClientPrefs {
        val p = prefsStorage?.invoke() ?: return ScreenClientPrefs()
        val mouseRaw = p.getString(KEY_MOUSE_MODE, "trackpad").orEmpty()
        val mode = parseMouseMode(mouseRaw)
        val cursor = p.getBoolean(KEY_CURSOR_HIGHLIGHT, true)
        val engine = parseDictationEngine(p.getString(KEY_DICTATION_ENGINE, "parakeet").orEmpty())
        val autoClip = p.getBoolean(KEY_AUTO_SYNC_CLIPBOARD, true)
        val audio = p.getBoolean(KEY_STREAM_AUDIO, false)
        return ScreenClientPrefs(
            mouseMode = mode,
            cursorHighlight = cursor,
            dictationEngine = engine,
            autoSyncClipboard = autoClip,
            streamAudio = audio,
        )
    }

    fun saveClientPrefs(prefs: ScreenClientPrefs) {
        val p = prefsStorage?.invoke() ?: return
        p.edit()
            .putString(KEY_MOUSE_MODE, if (prefs.mouseMode == MouseMode.DIRECT) "direct" else "trackpad")
            .putBoolean(KEY_CURSOR_HIGHLIGHT, prefs.cursorHighlight)
            .putString(KEY_DICTATION_ENGINE, when (prefs.dictationEngine) {
                DictationEngine.PARAKEET -> "parakeet"
                DictationEngine.WHISPER -> "whisper"
                DictationEngine.ANDROID -> "android"
            })
            .putBoolean(KEY_AUTO_SYNC_CLIPBOARD, prefs.autoSyncClipboard)
            .putBoolean(KEY_STREAM_AUDIO, prefs.streamAudio)
            .apply()
    }

    companion object {
        private const val SEED_BYTES_LEN = 64
        private const val PREFS_FILE = "fastcontrol_screen_prefs"
        private const val KEY_MOUSE_MODE = "mouse_mode"
        private const val KEY_CURSOR_HIGHLIGHT = "cursor_highlight"
        private const val KEY_DICTATION_ENGINE = "dictation_engine"
        private const val KEY_AUTO_SYNC_CLIPBOARD = "auto_sync_clipboard"
        private const val KEY_STREAM_AUDIO = "stream_audio"

        fun encodeKeyB64(bytes: ByteArray): String =
            Base64.getUrlEncoder().withoutPadding().encodeToString(bytes)

        fun parseMouseMode(raw: String?): MouseMode = when (raw?.trim()?.lowercase()) {
            "direct", "direct_touch" -> MouseMode.DIRECT
            else -> MouseMode.TRACKPAD
        }

        fun parseDictationEngine(raw: String?): DictationEngine = when (raw?.trim()?.lowercase()) {
            "whisper" -> DictationEngine.WHISPER
            "android" -> DictationEngine.ANDROID
            else -> DictationEngine.PARAKEET
        }
    }
}
