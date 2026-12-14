package dev.droidnew

import android.view.Surface

/**
 * JNI boundary with libdroidnew.so (droid/src/android/android_main.c).
 *
 * Calls into native code are thread-safe. [rumble], [hapticTick] and [fatal] are
 * invoked by native code on the game thread.
 */
class NativeBridge(private val haptics: Haptics, private val onFatal: (String) -> Unit) {

    companion object {
        init {
            System.loadLibrary("droidnew")
        }

        // N64 controller button masks (must match droid/include/droid/runtime.h)
        const val BTN_A = 0x8000
        const val BTN_B = 0x4000
        const val BTN_Z = 0x2000
        const val BTN_START = 0x1000
        const val BTN_DUP = 0x0800
        const val BTN_DDOWN = 0x0400
        const val BTN_DLEFT = 0x0200
        const val BTN_DRIGHT = 0x0100
        const val BTN_L = 0x0020
        const val BTN_R = 0x0010
        const val BTN_CUP = 0x0008
        const val BTN_CDOWN = 0x0004
        const val BTN_CLEFT = 0x0002
        const val BTN_CRIGHT = 0x0001

        // enum DroidKey
        const val KEY_MENU = 15

        // enum DroidTouchPhase
        const val TOUCH_DOWN = 0
        const val TOUCH_MOVE = 1
        const val TOUCH_UP = 2
        const val TOUCH_CANCEL = 3
    }

    external fun nativeStart(dataDir: String, romPath: String, dpi: Float)
    external fun nativeSetSurface(surface: Surface?)
    external fun nativeSetPaused(paused: Boolean)
    external fun nativeSetInsets(left: Int, top: Int, right: Int, bottom: Int)
    external fun nativeSetPowerSave(on: Boolean)
    external fun nativeTouch(id: Int, phase: Int, x: Float, y: Float)
    external fun nativePadButtons(mask: Int)
    external fun nativePadAxes(lx: Float, ly: Float, rx: Float, ry: Float, lt: Float, rt: Float)
    external fun nativePadConnected(connected: Boolean)
    external fun nativeKey(key: Int, down: Boolean)
    external fun nativeGyro(pitchDelta: Float, yawDelta: Float)
    external fun nativeWantsGyro(): Boolean

    /** Rumble Pak motor strength 0..1 (0 = stop). Called on the game thread. */
    @Suppress("unused")
    fun rumble(amplitude: Float) = haptics.rumble(amplitude)

    /** Short tick for virtual button presses. Called on the game thread. */
    @Suppress("unused")
    fun hapticTick() = haptics.tick()

    /** Unrecoverable native error ("rom", "assets", "stopped", or a message). */
    @Suppress("unused")
    fun fatal(reason: String) = onFatal(reason)
}
