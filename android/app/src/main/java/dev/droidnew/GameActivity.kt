package dev.droidnew

import android.app.Activity
import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.hardware.Sensor
import android.hardware.SensorEvent
import android.hardware.SensorEventListener
import android.hardware.SensorManager
import android.hardware.input.InputManager
import android.os.Build
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.os.PowerManager
import android.os.Process
import android.view.InputDevice
import android.view.KeyEvent
import android.view.MotionEvent
import android.view.Surface
import android.view.SurfaceHolder
import android.view.SurfaceView
import android.view.View
import android.view.WindowInsets
import android.view.WindowInsetsController
import android.view.WindowManager

/**
 * Hosts the game: a full-screen SurfaceView rendered by the native game thread.
 * Runs in its own process (":game") so a fatal error or exit always restarts cleanly.
 */
class GameActivity : Activity(), SurfaceHolder.Callback, SensorEventListener, InputManager.InputDeviceListener {

    private lateinit var surfaceView: SurfaceView
    private lateinit var haptics: Haptics
    private lateinit var bridge: NativeBridge
    private lateinit var sensors: SensorManager
    private lateinit var inputManager: InputManager
    private lateinit var power: PowerManager
    private var gyro: Sensor? = null
    private var gyroRegistered = false
    private val handler = Handler(Looper.getMainLooper())

    private var padButtons = 0
    private var hatButtons = 0
    private var activePad: InputDevice? = null
    private var thermalThrottled = false

    private val powerReceiver = object : BroadcastReceiver() {
        override fun onReceive(c: Context?, i: Intent?) = updatePowerState()
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.P) {
            window.attributes = window.attributes.apply {
                layoutInDisplayCutoutMode = WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES
            }
        }

        haptics = Haptics(this)
        bridge = NativeBridge(haptics) { reason -> handler.post { onFatal(reason) } }
        sensors = getSystemService(SENSOR_SERVICE) as SensorManager
        gyro = sensors.getDefaultSensor(Sensor.TYPE_GYROSCOPE)
        inputManager = getSystemService(INPUT_SERVICE) as InputManager
        power = getSystemService(POWER_SERVICE) as PowerManager

        surfaceView = SurfaceView(this)
        surfaceView.holder.addCallback(this)
        surfaceView.isFocusable = true
        surfaceView.isFocusableInTouchMode = true
        surfaceView.setOnApplyWindowInsetsListener { _, insets -> applyInsets(insets); insets }
        setContentView(surfaceView)
        surfaceView.requestFocus()
        hideSystemUi()

        if (power.isSustainedPerformanceModeSupported) {
            window.setSustainedPerformanceMode(true)
        }
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
            power.addThermalStatusListener(mainExecutor) { status ->
                thermalThrottled = status >= PowerManager.THERMAL_STATUS_SEVERE
                updatePowerState()
            }
        }
        registerReceiver(powerReceiver, IntentFilter(PowerManager.ACTION_POWER_SAVE_MODE_CHANGED))
        updatePowerState()

        val dpi = resources.displayMetrics.let { (it.xdpi + it.ydpi) / 2f }
        bridge.nativeStart(filesDir.absolutePath, RomStore.romFile(this).absolutePath, dpi)
        scanGamepads()
    }

    override fun onDestroy() {
        unregisterReceiver(powerReceiver)
        haptics.stop()
        super.onDestroy()
        if (isFinishing) {
            // Native state can't be torn down and rebuilt in-process; start fresh next time.
            Process.killProcess(Process.myPid())
        }
    }

    override fun onResume() {
        super.onResume()
        hideSystemUi()
        inputManager.registerInputDeviceListener(this, handler)
        scanGamepads()
        updateGyroRegistration()
        bridge.nativeSetPaused(false)
    }

    override fun onPause() {
        bridge.nativeSetPaused(true)
        inputManager.unregisterInputDeviceListener(this)
        if (gyroRegistered) {
            sensors.unregisterListener(this)
            gyroRegistered = false
            lastGyroNs = 0L
        }
        handler.removeCallbacks(gyroCheck)
        haptics.stop()
        super.onPause()
    }

    override fun onWindowFocusChanged(hasFocus: Boolean) {
        super.onWindowFocusChanged(hasFocus)
        if (hasFocus) hideSystemUi()
    }

    private fun onFatal(reason: String) {
        startActivity(Intent(this, MainActivity::class.java).apply {
            putExtra("error", reason)
            putExtra("autostart", false)
            addFlags(Intent.FLAG_ACTIVITY_CLEAR_TOP or Intent.FLAG_ACTIVITY_SINGLE_TOP)
        })
        finish()
    }

    // ------------------------------------------------------------- display

    @Suppress("DEPRECATION")
    private fun hideSystemUi() {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            window.setDecorFitsSystemWindows(false)
            window.insetsController?.let {
                it.hide(WindowInsets.Type.systemBars())
                it.systemBarsBehavior = WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE
            }
        } else {
            window.decorView.systemUiVisibility = (View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY
                or View.SYSTEM_UI_FLAG_FULLSCREEN
                or View.SYSTEM_UI_FLAG_HIDE_NAVIGATION
                or View.SYSTEM_UI_FLAG_LAYOUT_STABLE
                or View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION
                or View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN)
        }
    }

    /** Keeps touch controls and the menu clear of camera cutouts and rounded corners. */
    private fun applyInsets(insets: WindowInsets) {
        var l = 0; var t = 0; var r = 0; var b = 0
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.P) {
            insets.displayCutout?.let {
                l = it.safeInsetLeft; t = it.safeInsetTop; r = it.safeInsetRight; b = it.safeInsetBottom
            }
        }
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
            // Rounded corners: keep controls out of the curved area at the bottom corners.
            val corner = insets.getRoundedCorner(android.view.RoundedCorner.POSITION_BOTTOM_LEFT)
            if (corner != null) {
                val inset = (corner.radius * 0.3f).toInt()
                l = maxOf(l, inset); r = maxOf(r, inset); b = maxOf(b, inset / 2)
            }
        }
        bridge.nativeSetInsets(l, t, r, b)
    }

    private fun updatePowerState() {
        bridge.nativeSetPowerSave(power.isPowerSaveMode || thermalThrottled)
    }

    // -------------------------------------------------------------- surface

    override fun surfaceCreated(holder: SurfaceHolder) {}

    override fun surfaceChanged(holder: SurfaceHolder, format: Int, width: Int, height: Int) {
        bridge.nativeSetSurface(holder.surface)
    }

    override fun surfaceDestroyed(holder: SurfaceHolder) {
        bridge.nativeSetSurface(null)
    }

    // ---------------------------------------------------------------- touch

    override fun onTouchEvent(e: MotionEvent): Boolean {
        val phase = when (e.actionMasked) {
            MotionEvent.ACTION_DOWN, MotionEvent.ACTION_POINTER_DOWN -> NativeBridge.TOUCH_DOWN
            MotionEvent.ACTION_UP, MotionEvent.ACTION_POINTER_UP -> NativeBridge.TOUCH_UP
            MotionEvent.ACTION_CANCEL -> NativeBridge.TOUCH_CANCEL
            MotionEvent.ACTION_MOVE -> NativeBridge.TOUCH_MOVE
            else -> return super.onTouchEvent(e)
        }
        // Surface pixels == view pixels (full-screen SurfaceView at native size).
        if (phase == NativeBridge.TOUCH_MOVE) {
            for (i in 0 until e.pointerCount) {
                bridge.nativeTouch(e.getPointerId(i), phase, e.getX(i), e.getY(i))
            }
        } else if (phase == NativeBridge.TOUCH_CANCEL) {
            for (i in 0 until e.pointerCount) {
                bridge.nativeTouch(e.getPointerId(i), phase, e.getX(i), e.getY(i))
            }
        } else {
            val i = e.actionIndex
            bridge.nativeTouch(e.getPointerId(i), phase, e.getX(i), e.getY(i))
        }
        return true
    }

    // ------------------------------------------------------------- gamepads

    private fun isGamepad(d: InputDevice?): Boolean {
        if (d == null || d.isVirtual) return false
        val s = d.sources
        return (s and InputDevice.SOURCE_GAMEPAD) == InputDevice.SOURCE_GAMEPAD ||
            (s and InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK
    }

    private fun scanGamepads() {
        val pad = InputDevice.getDeviceIds().map { InputDevice.getDevice(it) }.firstOrNull { isGamepad(it) }
        if (pad?.id != activePad?.id) {
            activePad = pad
            haptics.setGamepad(pad)
            bridge.nativePadConnected(pad != null)
        }
    }

    override fun onInputDeviceAdded(deviceId: Int) = scanGamepads()
    override fun onInputDeviceRemoved(deviceId: Int) = scanGamepads()
    override fun onInputDeviceChanged(deviceId: Int) = scanGamepads()

    private fun keyToN64(keyCode: Int): Int = when (keyCode) {
        KeyEvent.KEYCODE_BUTTON_A -> NativeBridge.BTN_A
        KeyEvent.KEYCODE_BUTTON_B, KeyEvent.KEYCODE_BUTTON_X -> NativeBridge.BTN_B
        KeyEvent.KEYCODE_BUTTON_Y -> NativeBridge.BTN_CUP
        KeyEvent.KEYCODE_BUTTON_L1, KeyEvent.KEYCODE_BUTTON_L2 -> NativeBridge.BTN_Z
        KeyEvent.KEYCODE_BUTTON_R1, KeyEvent.KEYCODE_BUTTON_R2 -> NativeBridge.BTN_R
        KeyEvent.KEYCODE_BUTTON_THUMBL -> NativeBridge.BTN_L
        KeyEvent.KEYCODE_BUTTON_START -> NativeBridge.BTN_START
        KeyEvent.KEYCODE_DPAD_UP -> NativeBridge.BTN_DUP
        KeyEvent.KEYCODE_DPAD_DOWN -> NativeBridge.BTN_DDOWN
        KeyEvent.KEYCODE_DPAD_LEFT -> NativeBridge.BTN_DLEFT
        KeyEvent.KEYCODE_DPAD_RIGHT -> NativeBridge.BTN_DRIGHT
        KeyEvent.KEYCODE_DPAD_CENTER -> NativeBridge.BTN_A
        else -> 0
    }

    private fun isMenuKey(keyCode: Int) =
        keyCode == KeyEvent.KEYCODE_BACK || keyCode == KeyEvent.KEYCODE_BUTTON_SELECT ||
            keyCode == KeyEvent.KEYCODE_BUTTON_MODE || keyCode == KeyEvent.KEYCODE_MENU

    override fun dispatchKeyEvent(event: KeyEvent): Boolean {
        val code = event.keyCode
        if (code == KeyEvent.KEYCODE_VOLUME_UP || code == KeyEvent.KEYCODE_VOLUME_DOWN ||
            code == KeyEvent.KEYCODE_VOLUME_MUTE) {
            return super.dispatchKeyEvent(event)
        }
        if (isMenuKey(code)) {
            if (event.action == KeyEvent.ACTION_DOWN && event.repeatCount == 0) {
                bridge.nativeKey(NativeBridge.KEY_MENU, true)
                bridge.nativeKey(NativeBridge.KEY_MENU, false)
            }
            return true
        }
        val mask = keyToN64(code)
        if (mask == 0) return super.dispatchKeyEvent(event)
        if (isGamepad(event.device) && activePad?.id != event.deviceId) {
            activePad = event.device
            haptics.setGamepad(event.device)
            bridge.nativePadConnected(true)
        }
        padButtons = when (event.action) {
            KeyEvent.ACTION_DOWN -> padButtons or mask
            KeyEvent.ACTION_UP -> padButtons and mask.inv()
            else -> padButtons
        }
        bridge.nativePadButtons(padButtons or hatButtons)
        return true
    }

    private fun axis(e: MotionEvent, a: Int): Float {
        val range = e.device?.getMotionRange(a, e.source) ?: return 0f
        val v = e.getAxisValue(a)
        return if (kotlin.math.abs(v) <= range.flat) 0f else v
    }

    override fun dispatchGenericMotionEvent(e: MotionEvent): Boolean {
        if ((e.source and InputDevice.SOURCE_JOYSTICK) != InputDevice.SOURCE_JOYSTICK ||
            e.action != MotionEvent.ACTION_MOVE) {
            return super.dispatchGenericMotionEvent(e)
        }
        val lt = maxOf(axis(e, MotionEvent.AXIS_LTRIGGER), axis(e, MotionEvent.AXIS_BRAKE))
        val rt = maxOf(axis(e, MotionEvent.AXIS_RTRIGGER), axis(e, MotionEvent.AXIS_GAS))
        // N64 convention: +Y is up
        bridge.nativePadAxes(
            axis(e, MotionEvent.AXIS_X), -axis(e, MotionEvent.AXIS_Y),
            axis(e, MotionEvent.AXIS_Z), -axis(e, MotionEvent.AXIS_RZ),
            lt, rt
        )
        val hx = e.getAxisValue(MotionEvent.AXIS_HAT_X)
        val hy = e.getAxisValue(MotionEvent.AXIS_HAT_Y)
        var hat = 0
        if (hx < -0.5f) hat = hat or NativeBridge.BTN_DLEFT
        if (hx > 0.5f) hat = hat or NativeBridge.BTN_DRIGHT
        if (hy < -0.5f) hat = hat or NativeBridge.BTN_DUP
        if (hy > 0.5f) hat = hat or NativeBridge.BTN_DDOWN
        if (hat != hatButtons) {
            hatButtons = hat
            bridge.nativePadButtons(padButtons or hatButtons)
        }
        return true
    }

    // ------------------------------------------------------------------ gyro

    private fun updateGyroRegistration() {
        val want = gyro != null && bridge.nativeWantsGyro()
        if (want && !gyroRegistered) {
            sensors.registerListener(this, gyro, SensorManager.SENSOR_DELAY_GAME, handler)
            gyroRegistered = true
        } else if (!want && gyroRegistered) {
            sensors.unregisterListener(this)
            gyroRegistered = false
        }
        // The setting can change from the in-game menu; re-check periodically.
        handler.removeCallbacks(gyroCheck)
        handler.postDelayed(gyroCheck, 1000)
    }

    private val gyroCheck = Runnable { if (!isFinishing) updateGyroRegistration() }

    override fun onSensorChanged(e: SensorEvent) {
        if (e.sensor.type != Sensor.TYPE_GYROSCOPE) return
        // Remap device axes to the landscape screen: yaw = turning around the
        // screen's vertical axis, pitch = tilting around its horizontal axis.
        val rotation = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            display?.rotation ?: Surface.ROTATION_90
        } else {
            @Suppress("DEPRECATION")
            windowManager.defaultDisplay.rotation
        }
        val (yaw, pitch) = when (rotation) {
            Surface.ROTATION_90 -> e.values[0] to -e.values[1]
            Surface.ROTATION_270 -> -e.values[0] to e.values[1]
            Surface.ROTATION_180 -> -e.values[1] to -e.values[0]
            else -> e.values[1] to e.values[0]
        }
        val dt = if (lastGyroNs != 0L) ((e.timestamp - lastGyroNs) * 1e-9f).coerceIn(0f, 0.1f) else 0f
        lastGyroNs = e.timestamp
        bridge.nativeGyro(pitch * dt, yaw * dt)
    }

    private var lastGyroNs = 0L

    override fun onAccuracyChanged(sensor: Sensor?, accuracy: Int) {}
}
