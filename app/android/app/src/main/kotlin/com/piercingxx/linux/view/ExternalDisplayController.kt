package com.piercingxx.linux.view

import android.app.Activity
import android.app.Presentation
import android.content.Context
import android.content.Intent
import android.graphics.Color
import android.hardware.display.DisplayManager
import android.os.Handler
import android.os.Looper
import android.provider.Settings
import android.util.Log
import android.view.Display
import android.view.Gravity
import android.view.InputDevice
import android.view.MotionEvent
import android.view.ViewGroup
import android.view.WindowManager
import android.widget.Button
import android.widget.FrameLayout
import android.widget.LinearLayout
import android.widget.TextView
import com.piercingxx.linux.service.KeyInterceptorService
import com.piercingxx.linux.x11.X11InputController
import com.termux.x11.LorieView

/**
 * Moves the Linux desktop to an external monitor (USB-C or HDMI) while one is connected.
 *
 * The X server keeps running; only the LorieView that shows it moves into a [Presentation]
 * on the monitor, where it is measured again and the X screen takes the monitor's native
 * resolution. The phone screen turns into a touchpad, and a hardware keyboard or mouse
 * keeps working because this activity still has input focus. When the monitor goes away,
 * the desktop comes back to the phone screen.
 */
class ExternalDisplayController(
    private val activity: Activity,
    private val phoneContainer: FrameLayout,
    private val lorieView: LorieView,
    private val inputController: () -> X11InputController?,
    private val onPlacementChanged: (onMonitor: Boolean) -> Unit,
) : DisplayManager.DisplayListener {
    private val displayManager = activity.getSystemService(Context.DISPLAY_SERVICE) as DisplayManager
    private val handler = Handler(Looper.getMainLooper())
    private var presentation: Presentation? = null
    private var touchpad: TouchpadView? = null
    private var started = false

    /** A monitor the user sent back to the phone screen; ignored until it is reconnected. */
    private var declinedDisplayId: Int? = null

    val isOnMonitor: Boolean get() = presentation != null

    fun start() {
        if (started) return
        started = true
        displayManager.registerDisplayListener(this, handler)
        update()
    }

    fun stop() {
        if (!started) return
        started = false
        displayManager.unregisterDisplayListener(this)
        moveToPhone()
    }

    /** Call from onResume: the user may have turned on Super key capture in Settings. */
    fun refresh() {
        touchpad?.refreshButtons()
    }

    override fun onDisplayAdded(displayId: Int) = update()

    override fun onDisplayRemoved(displayId: Int) {
        if (displayId == declinedDisplayId) declinedDisplayId = null
        update()
    }

    override fun onDisplayChanged(displayId: Int) {
        if (displayId != Display.DEFAULT_DISPLAY) update()
    }

    private fun update() {
        if (!started || activity.isFinishing || activity.isDestroyed) return
        val target = displayManager
            .getDisplays(DisplayManager.DISPLAY_CATEGORY_PRESENTATION)
            .firstOrNull {
                it.displayId != Display.DEFAULT_DISPLAY &&
                    it.displayId != declinedDisplayId &&
                    it.state != Display.STATE_OFF
            }
        if (target?.displayId == presentation?.display?.displayId) return
        moveToPhone()
        if (target != null) moveToMonitor(target)
    }

    private fun moveToMonitor(display: Display) {
        Log.i(TAG, "Moving the desktop to display ${display.displayId} (${display.name})")
        X11InputController.configureDisplayScale(X11InputController.MONITOR_SCALE_PERCENT)
        detachLorieView()
        val frame = FrameLayout(activity).apply { setBackgroundColor(Color.BLACK) }
        frame.addView(lorieView, matchParent())
        val shown = Presentation(activity, display)
        shown.setContentView(frame)
        shown.setCancelable(false)
        shown.window?.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        // Android dismisses the presentation itself when the monitor disconnects.
        shown.setOnDismissListener {
            handler.post { if (presentation === shown) moveToPhone() }
        }
        try {
            shown.show()
        } catch (error: WindowManager.InvalidDisplayException) {
            Log.w(TAG, "Display ${display.displayId} went away before the desktop could move", error)
            frame.removeView(lorieView)
            putLorieViewOnPhone()
            return
        }
        presentation = shown
        inputController()?.phoneIsTouchpad = true
        showTouchpad(display)
        onPlacementChanged(true)
    }

    private fun moveToPhone() {
        val shown = presentation ?: return
        Log.i(TAG, "Moving the desktop back to the phone screen")
        presentation = null
        shown.setOnDismissListener(null)
        detachLorieView()
        try {
            if (shown.isShowing) shown.dismiss()
        } catch (error: IllegalArgumentException) {
            // The monitor's window can already be gone after a disconnect.
            Log.w(TAG, "Presentation was already removed", error)
        }
        removeTouchpad()
        inputController()?.phoneIsTouchpad = false
        putLorieViewOnPhone()
        onPlacementChanged(false)
    }

    private fun putLorieViewOnPhone() {
        X11InputController.configureDisplayScale()
        detachLorieView()
        // Index 0 keeps the loading screen and the controls above the desktop.
        phoneContainer.addView(lorieView, 0, matchParent())
        lorieView.requestFocus()
    }

    private fun detachLorieView() {
        (lorieView.parent as? ViewGroup)?.removeView(lorieView)
    }

    private fun showTouchpad(display: Display) {
        removeTouchpad()
        val pad = TouchpadView(display.name ?: "the monitor")
        phoneContainer.addView(pad, 0, matchParent())
        pad.requestFocus()
        touchpad = pad
    }

    private fun removeTouchpad() {
        touchpad?.let {
            if (it.hasPointerCapture()) it.releasePointerCapture()
            phoneContainer.removeView(it)
        }
        touchpad = null
    }

    private fun sendBackToPhone() {
        declinedDisplayId = presentation?.display?.displayId
        moveToPhone()
    }

    private fun matchParent() = FrameLayout.LayoutParams(
        FrameLayout.LayoutParams.MATCH_PARENT,
        FrameLayout.LayoutParams.MATCH_PARENT,
    )

    /**
     * The phone screen while the desktop is on a monitor: one finger moves the pointer, a tap
     * clicks, two fingers scroll or right-click (the Termux:X11 trackpad gestures). A mouse
     * plugged into the phone is captured here so it moves the pointer on the monitor.
     */
    private inner class TouchpadView(monitorName: String) : FrameLayout(activity) {
        private val superKeyButton: Button

        init {
            setBackgroundColor(Color.rgb(18, 18, 20))
            isFocusable = true
            isFocusableInTouchMode = true
            val density = resources.displayMetrics.density
            val column = LinearLayout(activity).apply {
                orientation = LinearLayout.VERTICAL
                gravity = Gravity.CENTER_HORIZONTAL
            }
            fun label(text: String, size: Float, alpha: Float) = TextView(activity).apply {
                this.text = text
                textSize = size
                setTextColor(Color.WHITE)
                this.alpha = alpha
                gravity = Gravity.CENTER
                setPadding(0, (6 * density).toInt(), 0, (6 * density).toInt())
            }
            column.addView(label("Desktop is on $monitorName", 18f, 0.9f))
            column.addView(label("This screen is a touchpad", 15f, 0.7f))
            column.addView(
                label("One finger moves · tap clicks · two fingers scroll or right-click", 13f, 0.5f),
            )
            superKeyButton = Button(activity).apply {
                text = "Turn on Super key capture"
                isAllCaps = false
                setOnClickListener {
                    activity.startActivity(
                        Intent(Settings.ACTION_ACCESSIBILITY_SETTINGS)
                            .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK),
                    )
                }
            }
            column.addView(superKeyButton)
            column.addView(Button(activity).apply {
                text = "Show desktop on the phone"
                isAllCaps = false
                setOnClickListener { sendBackToPhone() }
            })
            addView(
                column,
                LayoutParams(LayoutParams.WRAP_CONTENT, LayoutParams.WRAP_CONTENT, Gravity.CENTER),
            )
            refreshButtons()
        }

        fun refreshButtons() {
            superKeyButton.visibility =
                if (KeyInterceptorService.isEnabled(activity)) GONE else VISIBLE
        }

        override fun onTouchEvent(event: MotionEvent): Boolean = forward(event)

        override fun onGenericMotionEvent(event: MotionEvent): Boolean = forward(event)

        override fun onCapturedPointerEvent(event: MotionEvent): Boolean = forward(event)

        private fun forward(event: MotionEvent): Boolean {
            val isMouse = event.isFromSource(InputDevice.SOURCE_MOUSE) &&
                event.getToolType(event.actionIndex) == MotionEvent.TOOL_TYPE_MOUSE
            if (isMouse && !hasPointerCapture()) {
                // An uncaptured mouse reports phone-screen positions; capture it for relative moves.
                requestFocus()
                requestPointerCapture()
                return true
            }
            return inputController()?.handleTouchpadEvent(this, event) ?: false
        }
    }

    companion object {
        private const val TAG = "ExternalDisplay"
    }
}
