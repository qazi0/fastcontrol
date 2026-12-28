package net.siraj.fastcontrol

import net.siraj.fastcontrol.voice.StreamingVoiceParser
import net.siraj.fastcontrol.voice.buildDictationPcmChunkPayload
import net.siraj.fastcontrol.voice.buildDictationWavPayload
import net.siraj.fastcontrol.voice.formatDictationElapsed
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertTrue
import org.junit.Test

class VoiceAndDiscoveryTest {
    @Test
    fun streamingVoiceParserEmitsStopAndFinalClauses() {
        val parser = StreamingVoiceParser()
        val stopResult = parser.onPartial("stop")
        assertTrue(stopResult.stopRequested)

        parser.resetUtterance()
        val splitResult = parser.onFinal("open terminal and scroll down")
        assertFalse(splitResult.stopRequested)
        assertEquals(listOf("open terminal", "scroll down"), splitResult.clauses)
    }

    @Test
    fun storePreservesExistingPairedRelayJsonFormat() {
        val legacyJson = """[{"id":"m5p","name":"m5p","url":"http://192.168.1.101:8787","token":"tok123","alts":["http://100.67.66.88:8787"]}]"""
        val parsed = Store.parseServers(legacyJson)
        assertEquals(1, parsed.size)
        assertEquals("m5p", parsed[0].id)
        assertEquals("http://192.168.1.101:8787", parsed[0].url)
        assertEquals(listOf("http://192.168.1.101:8787", "http://100.67.66.88:8787"), parsed[0].urls)
    }

    @Test
    fun dictationBuildersProduceValidHeaders() {
        val pcm = ByteArray(3200) { 0x11 }
        val wav = buildDictationWavPayload(pcm, engineMode = 0)
        assertNotNull(wav)
        assertEquals(1, wav!![0].toInt())
        assertEquals(0, wav[1].toInt())
        assertEquals('R'.code.toByte(), wav[4])
        assertEquals('I'.code.toByte(), wav[5])
        assertEquals('F'.code.toByte(), wav[6])
        assertEquals('F'.code.toByte(), wav[7])

        val chunk = buildDictationPcmChunkPayload(pcm, pcm.size, engineMode = 1, isStart = true, isFinal = true, seq = 3)
        assertEquals(2, chunk[0].toInt())
        assertEquals(1, chunk[1].toInt())
        assertEquals(0x03, chunk[2].toInt())
        assertEquals(3, chunk[3].toInt())
        assertEquals("1:05", formatDictationElapsed(65_000L))
    }

    @Test
    fun relayDiscoveryParsesUnifiedCapabilitiesAndNoMiddotInProviders() {
        val attrs = RelayDiscovery.parseTxtRecords(
            mapOf(
                "fp" to "abcdef012345".toByteArray(),
                "agents" to "1".toByteArray(),
                "screen" to "1".toByteArray(),
                "voice" to "1".toByteArray(),
                "udp_port" to "47910".toByteArray(),
            ),
        )
        assertTrue(RelayDiscovery.parseCapabilityFlag(attrs["agents"], defaultValue = false))
        assertTrue(RelayDiscovery.parseCapabilityFlag(attrs["screen"], defaultValue = false))
        assertTrue(RelayDiscovery.parseCapabilityFlag(attrs["voice"], defaultValue = false))
        assertEquals(47910, attrs["udp_port"]?.toIntOrNull())

        val subText = Providers.notificationSubText("m5p", "claude")
        assertFalse(subText.contains("\u00B7"))
        assertFalse(subText.contains("\u2014"))
        assertEquals("m5p, Claude Code", subText)
    }
}
