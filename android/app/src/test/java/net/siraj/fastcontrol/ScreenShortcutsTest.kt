package net.siraj.fastcontrol

import org.junit.Assert.assertEquals
import org.junit.Test

class ScreenShortcutsTest {
    @Test
    fun formatsLabelsAndOrdersPreferredServerFirst() {
        assertEquals("screen_1c44p0ya", ScreenShortcuts.shortcutId("1c44p0ya"))
        assertEquals("m5p Screen", ScreenShortcuts.shortLabel("m5p"))
        assertEquals("Open m5p Live Screen", ScreenShortcuts.longLabel("m5p"))
        assertEquals("Mac Screen", ScreenShortcuts.shortLabel("   "))

        val servers = listOf(
            Server(id = "a", name = "blakberrisigma", url = "http://100.125.53.124:8787", token = "t1"),
            Server(id = "b", name = "m5p", url = "http://192.168.1.101:8787", token = "t2"),
            Server(id = "c", name = "studio", url = "http://192.168.1.120:8787", token = "t3"),
            Server(id = "d", name = "mini", url = "http://192.168.1.121:8787", token = "t4"),
        )
        val ordered = ScreenShortcuts.orderServers(servers, preferredServerId = "b")
        assertEquals(listOf("b", "a", "c"), ordered.map { it.id })
    }
}
