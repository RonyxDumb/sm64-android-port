package dev.droidnew

import android.content.Context
import android.os.Build
import android.os.VibrationAttributes
import android.os.VibrationEffect
import android.os.Vibrator
import android.os.VibratorManager
import android.view.InputDevice

/**
 * Rumble Pak output. Prefers the vibrator of a connected gamepad (Android 12+
 * exposes controller motors), otherwise uses the phone's own vibrator with
 * amplitude control when the hardware has it.
 */
class Haptics(context: Context) {

    private val deviceVibrator: Vibrator? =
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
            (context.getSystemService(Context.VIBRATOR_MANAGER_SERVICE) as? VibratorManager)?.defaultVibrator
        } else {
            @Suppress("DEPRECATION")
            context.getSystemService(Context.VIBRATOR_SERVICE) as? Vibrator
        }

    @Volatile
    private var padVibrator: Vibrator? = null
    private var current: Vibrator? = null
    private var lastAmplitude = 0f

    /** Called when the active gamepad changes (null = none). */
    fun setGamepad(device: InputDevice?) {
        val v = device?.let {
            val vib = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
                it.vibratorManager.defaultVibrator
            } else {
                @Suppress("DEPRECATION")
                it.vibrator
            }
            if (vib.hasVibrator()) vib else null
        }
        if (v !== padVibrator) {
            current?.cancel()
            current = null
            padVibrator = v
            if (lastAmplitude > 0f) rumble(lastAmplitude)
        }
    }

    @Synchronized
    fun rumble(amplitude: Float) {
        lastAmplitude = amplitude
        val target = padVibrator ?: deviceVibrator ?: return
        if (current != null && current !== target) current?.cancel()
        current = target
        if (amplitude <= 0f || !target.hasVibrator()) {
            target.cancel()
            return
        }
        val amp = if (target.hasAmplitudeControl()) {
            (amplitude * 255f).toInt().coerceIn(1, 255)
        } else {
            VibrationEffect.DEFAULT_AMPLITUDE
        }
        // A long one-shot that native code cancels or re-arms as the Rumble Pak
        // duty cycle changes; never left running thanks to rumble(0) on pause.
        val effect = VibrationEffect.createOneShot(5_000L, amp)
        vibrate(target, effect)
    }

    fun tick() {
        val target = deviceVibrator ?: return
        if (!target.hasVibrator()) return
        val effect = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
            VibrationEffect.createPredefined(VibrationEffect.EFFECT_TICK)
        } else {
            VibrationEffect.createOneShot(8L, 60)
        }
        // Don't interrupt an active rumble on the same motor.
        if (lastAmplitude > 0f && padVibrator == null) return
        vibrate(target, effect)
    }

    private fun vibrate(v: Vibrator, effect: VibrationEffect) {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
            v.vibrate(effect, VibrationAttributes.createForUsage(VibrationAttributes.USAGE_MEDIA))
        } else {
            v.vibrate(effect)
        }
    }

    fun stop() {
        current?.cancel()
        lastAmplitude = 0f
    }
}
