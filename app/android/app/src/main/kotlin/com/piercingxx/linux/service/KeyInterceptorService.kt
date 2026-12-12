package com.piercingxx.linux.service

import android.accessibilityservice.AccessibilityService
import android.content.ComponentName
import android.content.Context
import android.provider.Settings
import android.view.KeyEvent
import android.view.accessibility.AccessibilityEvent
import com.termux.x11.MainActivity as TermuxMainActivity

/**
 * Optional accessibility service that sends the Super (Meta) key and Super+key shortcuts to
 * i3 instead of Android, which otherwise uses them for its own shortcuts (home, app list,
 * assistant). It only acts while the desktop screen is in front, only on keys from a physical
 * keyboard, and only on Super and keys pressed together with Super; everything else passes
 * through untouched. It reads no screen content.
 */
class KeyInterceptorService : AccessibilityService() {
    override fun onKeyEvent(event: KeyEvent): Boolean {
        if (!desktopInFront) return false
        if (event.device?.isVirtual != false) return false
        val isSuper = event.keyCode == KeyEvent.KEYCODE_META_LEFT ||
            event.keyCode == KeyEvent.KEYCODE_META_RIGHT ||
            event.isMetaPressed
        if (!isSuper) return false
        val x11 = TermuxMainActivity.getInstance() ?: return false
        return x11.handleKey(event)
    }

    override fun onAccessibilityEvent(event: AccessibilityEvent?) = Unit

    override fun onInterrupt() = Unit

    companion object {
        /** Set by DesktopActivity while it is resumed. */
        @Volatile
        var desktopInFront = false

        fun isEnabled(context: Context): Boolean {
            val enabled = Settings.Secure.getString(
                context.contentResolver,
                Settings.Secure.ENABLED_ACCESSIBILITY_SERVICES,
            ) ?: return false
            val ours = ComponentName(context, KeyInterceptorService::class.java)
            return enabled.split(':').any { ComponentName.unflattenFromString(it) == ours }
        }
    }
}
