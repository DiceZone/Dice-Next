package zone.dice.dicenext

import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent

class KeepAliveReceiver : BroadcastReceiver() {
    override fun onReceive(context: Context, intent: Intent?) {
        if (intent?.action != KeepAlive.ACTION_WATCHDOG) return
        KeepAlive.ensureService(context)
    }
}
