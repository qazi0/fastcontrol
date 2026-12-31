package net.siraj.fastcontrol.host

import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import androidx.core.app.RemoteInput

/**
 * Handles inline 6-digit Wireless Debugging pairing code submission from the notification shade
 * so the user never has to leave Android's "Pair device with pairing code" dialog.
 */
class WirelessAdbPairReceiver : BroadcastReceiver() {
    override fun onReceive(context: Context, intent: Intent?) {
        val action = intent?.action ?: return
        val app = context.applicationContext
        when (action) {
            ACTION_REPLY_PAIR_CODE -> {
                val bundle = RemoteInput.getResultsFromIntent(intent) ?: return
                val raw = bundle.getCharSequence(KEY_PAIR_CODE)?.toString()?.trim().orEmpty()
                if (raw.isNotEmpty()) {
                    AndroidHostService.submitWirelessPairCode(app, raw)
                }
            }
            ACTION_CANCEL_PAIR -> {
                AndroidHostService.cancelWirelessPairing(app)
            }
        }
    }

    companion object {
        const val ACTION_REPLY_PAIR_CODE = "net.siraj.fastcontrol.ACTION_WIRELESS_PAIR_REPLY"
        const val ACTION_CANCEL_PAIR = "net.siraj.fastcontrol.ACTION_WIRELESS_PAIR_CANCEL"
        const val KEY_PAIR_CODE = "wireless_pair_code"
    }
}
