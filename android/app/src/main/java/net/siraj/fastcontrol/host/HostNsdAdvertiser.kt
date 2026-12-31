package net.siraj.fastcontrol.host

import android.content.Context
import android.net.nsd.NsdManager
import android.net.nsd.NsdServiceInfo
import android.os.Handler
import android.os.Looper
import android.util.Log
import net.siraj.fastcontrol.RelayDiscovery
import net.siraj.fastcontrol.Store

/**
 * Publishes this Android phone as a `_fastcontrol._tcp.` Bonjour/mDNS host service using
 * the exact TXT record contract locked in #136 so Mac FastControl.app discovers it automatically.
 */
internal class HostNsdAdvertiser(
    private val context: Context,
) {
    private val appContext = context.applicationContext
    private val main = Handler(Looper.getMainLooper())
    private var activeListener: NsdManager.RegistrationListener? = null
    private var registeredName: String? = null
    private var lastConfig: AdvertiseConfig? = null

    data class AdvertiseConfig(
        val hostName: String,
        val httpPort: Int,
        val udpPort: Int,
        val useTls: Boolean,
        val token: String,
        val tailscaleIp: String = "",
    )

    private val restartRunnable = Runnable {
        val cfg = lastConfig ?: return@Runnable
        unregisterInternal()
        registerInternal(cfg)
    }

    fun start(config: AdvertiseConfig) {
        main.post {
            lastConfig = config
            unregisterInternal()
            registerInternal(config)
        }
    }

    fun refreshOnNetworkChange(tailscaleIp: String? = null) {
        main.post {
            val cur = lastConfig ?: return@post
            if (tailscaleIp != null) {
                lastConfig = cur.copy(tailscaleIp = tailscaleIp.trim())
            }
            main.removeCallbacks(restartRunnable)
            main.postDelayed(restartRunnable, 600L)
        }
    }

    fun stop() {
        main.post {
            main.removeCallbacks(restartRunnable)
            lastConfig = null
            unregisterInternal()
        }
    }

    private fun registerInternal(cfg: AdvertiseConfig) {
        val nsd = appContext.getSystemService(Context.NSD_SERVICE) as? NsdManager ?: return
        val txt = buildTxtAttributes(cfg)
        val info = NsdServiceInfo().apply {
            serviceName = sanitizeServiceName(cfg.hostName)
            serviceType = RelayDiscovery.SERVICE_TYPE
            port = cfg.httpPort
            for ((k, v) in txt) {
                setAttribute(k, v)
            }
        }
        val listener = object : NsdManager.RegistrationListener {
            override fun onServiceRegistered(serviceInfo: NsdServiceInfo) {
                registeredName = serviceInfo.serviceName
                Log.i(TAG, "mDNS registered ${serviceInfo.serviceName} port=${cfg.httpPort} udp=${cfg.udpPort}")
            }

            override fun onRegistrationFailed(serviceInfo: NsdServiceInfo, errorCode: Int) {
                Log.w(TAG, "mDNS registration failed ($errorCode)")
                if (activeListener === this) {
                    activeListener = null
                }
            }

            override fun onServiceUnregistered(serviceInfo: NsdServiceInfo) {
                Log.i(TAG, "mDNS unregistered ${serviceInfo.serviceName}")
            }

            override fun onUnregistrationFailed(serviceInfo: NsdServiceInfo, errorCode: Int) {
                Log.w(TAG, "mDNS unregistration failed ($errorCode)")
            }
        }
        activeListener = listener
        runCatching {
            nsd.registerService(info, NsdManager.PROTOCOL_DNS_SD, listener)
        }.onFailure { ex ->
            Log.w(TAG, "registerService failed: ${ex.message}")
            activeListener = null
        }
    }

    private fun unregisterInternal() {
        val listener = activeListener ?: return
        activeListener = null
        registeredName = null
        val nsd = appContext.getSystemService(Context.NSD_SERVICE) as? NsdManager ?: return
        runCatching { nsd.unregisterService(listener) }
    }

    companion object {
        private const val TAG = "FastControlHostNsd"

        internal fun buildTxtAttributes(cfg: AdvertiseConfig): Map<String, String> = linkedMapOf(
            "fp" to Store.tokenFingerprint(cfg.token),
            "host" to sanitizeHostLabel(cfg.hostName),
            "tls" to if (cfg.useTls) "1" else "0",
            "v" to "3",
            "agents" to "0",
            "screen" to "1",
            "voice" to "0",
            "udp_port" to cfg.udpPort.toString(),
            "platform" to "android",
        ).apply {
            val ts = cfg.tailscaleIp.trim()
            if (ts.isNotEmpty() && HostNetworkAddresses.classifyIpv4(ts) == "tailscale") {
                put("ts", ts)
            }
        }

        internal fun sanitizeServiceName(raw: String): String {
            val clean = raw.trim().replace(Regex("[^A-Za-z0-9 _-]"), "").take(48).trim()
            return if (clean.isEmpty()) "FastControl Android" else "FastControl $clean"
        }

        internal fun sanitizeHostLabel(raw: String): String {
            val clean = raw.trim().lowercase()
                .replace(Regex("[^a-z0-9-]+"), "-")
                .trim('-')
                .take(48)
            return clean.ifEmpty { "android" }
        }
    }
}
