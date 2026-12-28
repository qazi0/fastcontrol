package net.siraj.fastcontrol.session

import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder

class ScreenIdentityStoreTest {
    @get:Rule
    val tmp = TemporaryFolder()

    private class PassthroughCrypto : ScreenCryptoProvider {
        override fun encrypt(plaintext: ByteArray): ByteArray = plaintext.copyOf()
        override fun decrypt(blob: ByteArray): ByteArray = blob.copyOf()
    }

    @Test
    fun generatesPersistsIdentityAndMonotonicHandshakeSeq() {
        val generated = ByteArray(64) { (it + 1).toByte() }
        var genCount = 0
        val store = ScreenIdentityStore(
            storeDir = tmp.newFolder("identity"),
            crypto = PassthroughCrypto(),
            seedGenerator = {
                genCount++
                generated.copyOf()
            },
        )

        val first = store.loadOrCreateIdentitySeeds()
        val second = store.loadOrCreateIdentitySeeds()
        assertEquals(1, genCount)
        assertArrayEquals(generated, first)
        assertArrayEquals(generated, second)

        val pk = ScreenIdentityStore.encodeKeyB64(ByteArray(32) { 0x42 })
        store.upsertHostMeta(
            ScreenHostMeta(
                serverId = "m5p",
                hostX25519PkB64 = pk,
                udpPort = 47910,
                lastHandshakeSeq = 5L,
            ),
        )
        assertEquals(6L, store.reserveNextHandshakeSeq("m5p"))
        assertEquals(11L, store.reserveNextHandshakeSeq("m5p", floorSeq = 10L))
        store.advanceHandshakeSeq("m5p", 15L)
        assertEquals(15L, store.findHostMeta("m5p")?.lastHandshakeSeq)
        assertEquals(32, store.findHostMeta("m5p")?.hostX25519PkBytes()?.size)

        store.pruneRemovedServers(emptySet())
        assertNull(store.findHostMeta("m5p"))
    }

    @Test
    fun parsesMouseModesAndDictationEngines() {
        assertEquals(MouseMode.DIRECT, ScreenIdentityStore.parseMouseMode("direct"))
        assertEquals(MouseMode.TRACKPAD, ScreenIdentityStore.parseMouseMode("trackpad"))
        assertEquals(MouseMode.TRACKPAD, ScreenIdentityStore.parseMouseMode(null))
        assertEquals(DictationEngine.PARAKEET, ScreenIdentityStore.parseDictationEngine("parakeet"))
        assertEquals(DictationEngine.WHISPER, ScreenIdentityStore.parseDictationEngine("whisper"))
        assertEquals(DictationEngine.ANDROID, ScreenIdentityStore.parseDictationEngine("android"))
        assertTrue(ScreenClientPrefs().toJson().getBoolean("cursorHighlight"))
    }
}
