package com.piercingxx.linux.x11

import android.view.MotionEvent
import android.view.View
import com.termux.x11.LorieView
import com.termux.x11.MainActivity
import com.termux.x11.input.InputEventSender
import com.termux.x11.input.TouchInputHandler

/** Connects LorieView to the gesture/input implementation imported from Termux:X11. */
class X11InputController(
    private val lorieView: LorieView,
    onThreeFingerTap: () -> Unit = {},
) {
    private val inputHandler = TouchInputHandler(
        MainActivity.getInstance(),
        InputEventSender(lorieView),
    )

    /** Input mode the user picked last time; survives app restarts. */
    private val savedModes = lorieView.context.getSharedPreferences("desktop_input", android.content.Context.MODE_PRIVATE)

    var mode: Int = savedModes.getInt(KEY_MODE, TouchInputHandler.InputMode.TRACKPAD)
        private set

    /**
     * True while the desktop is on an external monitor and the phone screen is a touchpad.
     * The phone is then always a trackpad; the mode the user picked comes back afterwards.
     */
    var phoneIsTouchpad: Boolean = false
        set(value) {
            if (field == value) return
            field = value
            applyMode()
        }

    init {
        setMode(mode)
        MainActivity.getInstance().setKeyHandler(inputHandler::sendKeyEvent)
        TouchInputHandler.setThreeFingerTapListener { onThreeFingerTap() }
        lorieView.setCallback { width, height, transform ->
            inputHandler.handleInputTransformChanged(width, height, transform)
        }
        lorieView.setOnTouchListener(::handleMotionEvent)
        lorieView.setOnGenericMotionListener(::handleMotionEvent)
    }

    fun nextMode(): Int {
        val next = when (mode) {
            TouchInputHandler.InputMode.TRACKPAD -> TouchInputHandler.InputMode.SIMULATED_TOUCH
            TouchInputHandler.InputMode.SIMULATED_TOUCH -> TouchInputHandler.InputMode.TOUCH
            else -> TouchInputHandler.InputMode.TRACKPAD
        }
        setMode(next)
        return next
    }

    fun modeLabel(): String = when (mode) {
        TouchInputHandler.InputMode.SIMULATED_TOUCH -> "Touchscreen"
        TouchInputHandler.InputMode.TOUCH -> "Direct touch"
        else -> "Trackpad"
    }

    fun dispose() {
        MainActivity.getInstance().setKeyHandler(null)
        TouchInputHandler.setThreeFingerTapListener(null)
        lorieView.setOnTouchListener(null)
        lorieView.setOnGenericMotionListener(null)
        lorieView.setCallback(null)
    }

    private fun setMode(newMode: Int) {
        mode = newMode
        savedModes.edit().putInt(KEY_MODE, newMode).apply()
        applyMode()
    }

    private fun applyMode() {
        val prefs = MainActivity.getPrefs()
        prefs.touchMode.put(mode.toString())
        inputHandler.reloadPreferences(prefs)
        // reloadPreferences sets the mode from prefs, so override it afterwards.
        if (phoneIsTouchpad) inputHandler.setInputMode(TouchInputHandler.InputMode.TRACKPAD)
    }

    private fun handleMotionEvent(view: View, event: MotionEvent): Boolean =
        inputHandler.handleTouchEvent(lorieView, view, event)

    /** Input from the phone-screen touchpad while the desktop is on an external monitor. */
    fun handleTouchpadEvent(pad: View, event: MotionEvent): Boolean =
        inputHandler.handleTouchEvent(pad, pad, event)

    companion object {
        private const val KEY_MODE = "mode"
        const val DISPLAY_SCALE_PERCENT = 150
        /** External monitors run at their native resolution. */
        const val MONITOR_SCALE_PERCENT = 100

        /**
         * Must run before LorieView is measured so the X server gets the scaled resolution.
         * LorieView reads these settings again whenever it is measured, e.g. after moving
         * between the phone screen and a monitor.
         */
        fun configureDisplayScale(percent: Int = DISPLAY_SCALE_PERCENT) {
            MainActivity.getPrefs().apply {
                displayResolutionMode.put("scaled")
                displayScale.put(percent)
                displayStretch.put(true)
                scaleTouchpad.put(true)
            }
        }
    }
}
