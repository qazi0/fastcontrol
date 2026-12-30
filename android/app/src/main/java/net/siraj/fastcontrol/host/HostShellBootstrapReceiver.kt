package net.siraj.fastcontrol.host

import android.app.Activity
import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.util.Log

/**
 * DUMP-permission-protected receiver allowing ADB shell tooling (setup-android-host.sh and
 * ShellHostMain) to deliver the 32-byte shell IPC secret to signed non-debuggable release APKs
 * where `run-as` is unavailable, toggle/query Host Mode status, or mint a single-use 5-minute
 * 6-digit pairing code without ever logging secrets or bearer tokens.
 */
class HostShellBootstrapReceiver : BroadcastReceiver() {
    override fun onReceive(context: Context, intent: Intent?) {
        val action = intent?.action ?: return
        val app = context.applicationContext
        when (action) {
            ACTION_SHELL_SECRET -> {
                val secretHex = intent.getStringExtra(EXTRA_SECRET)?.trim().orEmpty()
                if (secretHex.length == 64 && secretHex.all { it in '0'..'9' || it in 'a'..'f' || it in 'A'..'F' }) {
                    HostIdentityStore(app).saveShellIpcSecretHex(secretHex)
                    AndroidHostService.onShellSecretUpdated(app)
                    Log.i(TAG, "Updated shell IPC secret in hardware-backed store")
                } else {
                    Log.w(TAG, "Ignored malformed shell secret broadcast")
                }
            }
            ACTION_HOST_ENABLE -> {
                val enabled = intent.getBooleanExtra(EXTRA_ENABLED, true)
                AndroidHostService.setEnabled(app, enabled)
                Log.i(TAG, "Host mode toggled via bootstrap broadcast: enabled=$enabled")
            }
            ACTION_HOST_STATUS -> {
                val s = AndroidHostService.stateFlow.value
                val pinPrefix = s.tlsPinHex.take(12)
                val summary = "enabled=${s.enabled} running=${s.running} streaming=${s.streaming} " +
                    "mode=${s.activeMode} turbo=${s.turboAvailable} url=${s.primaryUrl} " +
                    "udp=${s.udpPort} pinPrefix=$pinPrefix"
                Log.i(TAG, "Host status: $summary")
                if (isOrderedBroadcast) {
                    resultCode = Activity.RESULT_OK
                    resultData = summary
                }
            }
            ACTION_CREATE_PAIR_CODE -> {
                val offer = AndroidHostService.generatePairingCode()
                val s = AndroidHostService.stateFlow.value
                if (offer != null && s.running) {
                    if (isOrderedBroadcast) {
                        resultCode = Activity.RESULT_OK
                        resultData = "code=${offer.code} url=${s.primaryUrl} pin=${s.tlsPinHex}"
                    }
                    Log.i(TAG, "Issued single-use pairing code via bootstrap broadcast")
                } else {
                    if (isOrderedBroadcast) {
                        resultCode = Activity.RESULT_CANCELED
                        resultData = "error=host_not_running"
                    }
                    Log.w(TAG, "Cannot issue pairing code: host not running")
                }
            }
        }
    }

    companion object {
        private const val TAG = "FastControlHostBootRx"
        const val ACTION_SHELL_SECRET = "net.siraj.fastcontrol.ACTION_SHELL_SECRET"
        const val ACTION_HOST_ENABLE = "net.siraj.fastcontrol.ACTION_HOST_ENABLE"
        const val ACTION_HOST_STATUS = "net.siraj.fastcontrol.ACTION_HOST_STATUS"
        const val ACTION_CREATE_PAIR_CODE = "net.siraj.fastcontrol.ACTION_CREATE_PAIR_CODE"
        const val EXTRA_SECRET = "secret"
        const val EXTRA_ENABLED = "enabled"
    }
}
