package net.siraj.fastcontrol.host

import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.util.Log

/**
 * Restores FastControl Android Host Mode automatically on boot or app update whenever the
 * user has Host Mode enabled. Starts strictly with SPECIAL_USE FGS (0% idle CPU).
 */
class HostBootReceiver : BroadcastReceiver() {
    override fun onReceive(context: Context, intent: Intent?) {
        val action = intent?.action ?: return
        if (action != Intent.ACTION_BOOT_COMPLETED && action != Intent.ACTION_MY_PACKAGE_REPLACED) {
            return
        }
        val app = context.applicationContext
        if (!HostIdentityStore(app).isHostEnabled()) return
        Log.i(TAG, "Restoring AndroidHostService on $action")
        runCatching {
            AndroidHostService.start(app)
        }.onFailure { ex ->
            Log.w(TAG, "Could not auto-start AndroidHostService on $action: ${ex.message}")
        }
    }

    companion object {
        private const val TAG = "FastControlHostBoot"
    }
}
