package dev.droidnew

import android.app.Activity
import android.content.Intent
import android.graphics.Color
import android.graphics.Typeface
import android.graphics.drawable.GradientDrawable
import android.os.Bundle
import android.util.TypedValue
import android.view.Gravity
import android.view.View
import android.widget.Button
import android.widget.LinearLayout
import android.widget.ScrollView
import android.widget.TextView
import java.util.concurrent.Executors

/**
 * Launcher: imports and verifies the user's ROM, then starts [GameActivity].
 */
class MainActivity : Activity() {

    private companion object {
        const val REQ_ROM = 1
        const val EXTRA_ERROR = "error"
    }

    private val io = Executors.newSingleThreadExecutor()
    private lateinit var status: TextView
    private lateinit var playButton: Button
    private lateinit var romButton: Button

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        setContentView(buildUi())
        refresh(intent.getStringExtra(EXTRA_ERROR))
    }

    override fun onNewIntent(intent: Intent) {
        super.onNewIntent(intent)
        refresh(intent.getStringExtra(EXTRA_ERROR))
    }

    private fun dp(v: Int) = TypedValue.applyDimension(TypedValue.COMPLEX_UNIT_DIP, v.toFloat(), resources.displayMetrics).toInt()

    private fun styledButton(text: Int, primary: Boolean) = Button(this).apply {
        setText(text)
        isAllCaps = false
        setTextColor(Color.WHITE)
        textSize = 17f
        background = GradientDrawable().apply {
            cornerRadius = dp(24).toFloat()
            setColor(if (primary) Color.parseColor("#2D6CDF") else Color.parseColor("#2A3650"))
        }
        setPadding(dp(28), dp(12), dp(28), dp(12))
    }

    private fun buildUi(): View {
        val col = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            gravity = Gravity.CENTER_HORIZONTAL
            setPadding(dp(32), dp(32), dp(32), dp(32))
        }
        col.addView(TextView(this).apply {
            setText(R.string.launcher_title)
            textSize = 34f
            setTypeface(typeface, Typeface.BOLD)
            setTextColor(Color.WHITE)
            gravity = Gravity.CENTER
        })
        col.addView(TextView(this).apply {
            setText(R.string.launcher_subtitle)
            textSize = 15f
            setTextColor(Color.parseColor("#A8B0C0"))
            gravity = Gravity.CENTER
            setPadding(0, dp(4), 0, dp(20))
        })
        status = TextView(this).apply {
            textSize = 15f
            setTextColor(Color.WHITE)
            gravity = Gravity.CENTER
            setPadding(0, 0, 0, dp(20))
        }
        col.addView(status)

        val row = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER
        }
        romButton = styledButton(R.string.select_rom, false)
        playButton = styledButton(R.string.play, true)
        row.addView(romButton)
        row.addView(View(this), LinearLayout.LayoutParams(dp(16), 1))
        row.addView(playButton)
        col.addView(row)

        col.addView(TextView(this).apply {
            setText(R.string.hint)
            textSize = 13f
            setTextColor(Color.parseColor("#6A7388"))
            gravity = Gravity.CENTER
            setPadding(0, dp(24), 0, 0)
        })

        romButton.setOnClickListener { pickRom() }
        playButton.setOnClickListener { play() }

        return ScrollView(this).apply {
            isFillViewport = true
            addView(LinearLayout(this@MainActivity).apply {
                gravity = Gravity.CENTER
                addView(col)
            })
        }
    }

    private fun refresh(error: String?) {
        status.setText(R.string.importing)
        playButton.isEnabled = false
        io.execute {
            val ok = RomStore.hasValidRom(this)
            runOnUiThread {
                status.text = when (error) {
                    "rom", "assets" -> getString(R.string.error_assets)
                    "gles" -> getString(R.string.error_gles)
                    null -> getString(if (ok) R.string.rom_ok else R.string.rom_needed)
                    else -> getString(R.string.error_stopped)
                }
                playButton.isEnabled = ok
                playButton.alpha = if (ok) 1f else 0.4f
                romButton.setText(if (ok) R.string.change_rom else R.string.select_rom)
                // Returning players go straight into the game.
                if (ok && error == null && intent.getBooleanExtra("autostart", true)) {
                    intent.putExtra("autostart", false)
                    play()
                }
            }
        }
    }

    @Suppress("DEPRECATION")
    private fun pickRom() {
        val i = Intent(Intent.ACTION_OPEN_DOCUMENT).apply {
            addCategory(Intent.CATEGORY_OPENABLE)
            type = "*/*"
        }
        startActivityForResult(i, REQ_ROM)
    }

    @Deprecated("Activity result API without AndroidX")
    override fun onActivityResult(requestCode: Int, resultCode: Int, data: Intent?) {
        super.onActivityResult(requestCode, resultCode, data)
        val uri = data?.data
        if (requestCode != REQ_ROM || resultCode != RESULT_OK || uri == null) return
        status.setText(R.string.importing)
        io.execute {
            val r = RomStore.import(this, uri)
            runOnUiThread {
                status.setText(
                    when (r) {
                        RomStore.Result.OK -> R.string.rom_ok
                        RomStore.Result.WRONG_ROM -> R.string.rom_wrong
                        RomStore.Result.UNREADABLE -> R.string.rom_unreadable
                    }
                )
                val ok = r == RomStore.Result.OK
                playButton.isEnabled = ok
                playButton.alpha = if (ok) 1f else 0.4f
            }
        }
    }

    private fun play() {
        startActivity(Intent(this, GameActivity::class.java))
    }
}
