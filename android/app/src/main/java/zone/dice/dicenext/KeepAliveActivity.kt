package zone.dice.dicenext

import android.os.Bundle
import android.widget.TextView
import androidx.activity.OnBackPressedCallback
import androidx.appcompat.app.AppCompatActivity
import com.google.android.material.button.MaterialButton
import com.google.android.material.switchmaterial.SwitchMaterial

class KeepAliveActivity : AppCompatActivity() {
    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        setContentView(R.layout.keep_alive)
        findViewById<MaterialButton>(R.id.keep_alive_done).setOnClickListener { finish() }
        findViewById<MaterialButton>(R.id.keep_alive_dont_ask).setOnClickListener {
            KeepAlive.markDontAsk(this)
            finish()
        }
        onBackPressedDispatcher.addCallback(this, object : OnBackPressedCallback(true) {
            override fun handleOnBackPressed() = finish()
        })
        bind()
    }

    override fun onResume() {
        super.onResume()
        bind()
        if (!KeepAlive.snapshot(this).needsPrompt()) finish()
    }

    private fun bind() {
        val snap = KeepAlive.snapshot(this)
        bindSwitch(
            findViewById(R.id.keep_alive_battery),
            findViewById(R.id.keep_alive_battery_hint),
            snap.battery,
            KeepAlive.ITEM_BATTERY,
        )
        bindSwitch(
            findViewById(R.id.keep_alive_autostart),
            findViewById(R.id.keep_alive_autostart_hint),
            snap.autostart,
            KeepAlive.ITEM_AUTOSTART,
        )
        bindSwitch(
            findViewById(R.id.keep_alive_background),
            findViewById(R.id.keep_alive_background_hint),
            snap.background,
            KeepAlive.ITEM_BACKGROUND,
        )
    }

    private fun bindSwitch(sw: SwitchMaterial, hint: TextView, flag: KeepAlive.Flag, id: String) {
        sw.setOnCheckedChangeListener(null)
        sw.isChecked = flag.on
        sw.isEnabled = !flag.on
        hint.setText(
            when {
                flag.on -> R.string.keep_alive_on
                !flag.detectable -> R.string.keep_alive_undetectable
                else -> R.string.keep_alive_off_hint
            },
        )
        sw.setOnCheckedChangeListener { button, checked ->
            if (flag.on) {
                button.isChecked = true
                return@setOnCheckedChangeListener
            }
            button.isChecked = false
            if (checked) KeepAlive.openItem(this, id)
        }
    }
}
