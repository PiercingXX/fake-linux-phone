# GrapheneOS notes

What to flip so the desktop survives on a Pixel running GrapheneOS.

## Install

Sideload the APK: `adb install -r app-release.apk`, or open it from a file
manager that has "Install unknown apps" enabled. The app targets API 28 on
purpose (see below), so Android will warn that it was built for an older
version. Expected.

## Settings that matter

1. **Child process restrictions.** Settings → System → Developer options →
   *Disable child process restrictions*. Without it Android kills the desktop's
   background processes. From a PC:

   ```bash
   adb shell settings put global settings_enable_monitor_phantom_procs false
   adb shell device_config put activity_manager max_phantom_processes 2147483647
   ```

2. **Battery.** App info → Battery → Unrestricted.
3. **Notifications.** Allow them; the foreground service that keeps the
   desktop alive needs one.
4. **Network.** Package installs need it. If you revoked the app's Network
   permission, restore it for setup.

## If something crashes

Run `adb logcat` and look for `SEGV_MTEAERR` or `hardened_malloc`. GrapheneOS
turns on memory tagging for apps. Prebuilt Termux binaries are not all clean
under it. Fix: App info → *Exploit protection compatibility mode*. That weakens
protection for this app only.

## Why API 28

Android 10+ blocks `execve()` on files in an app's data directory for apps that
target API 29 or higher. The Termux userspace lives there, so the app targets 28.
It installs fine on current Android; it just cannot be published on Google Play.
GrapheneOS does not care.

## Graphics

Tensor G4 has a Mali GPU. Mesa renders on the CPU (llvmpipe). Fine for terminals,
neovim and a browser; not for Blender.

## External display

The Pixel 9 can output DisplayPort over USB-C. Plug in a monitor (directly or through a
USB-C dock) while the desktop is open, or open the desktop with the monitor already
connected:

- The desktop moves to the monitor at its native resolution. The X server keeps running,
  so open windows stay where they were and i3 sees a new screen size.
- The phone screen becomes a touchpad: one finger moves the pointer, a tap clicks, two
  fingers scroll or right-click. A mouse on the dock moves the pointer on the monitor.
- A keyboard on the dock types into Linux.
- **Show desktop on the phone** puts the desktop back on the phone while the monitor stays
  connected. Unplugging the monitor does the same.

This has not been tried on a device yet. If the monitor only mirrors the phone, check
that nothing else (screen casting, a recording app) is using the display, and capture a
log with `scripts/first-run.sh --no-install`.

### Super key

Android keeps the Super (Meta) key and most Super+key shortcuts for itself, so i3's
`Mod4` bindings never arrive. The app includes an optional accessibility service,
**FakeLinux Super key**, that hands Super and Super+key from a physical keyboard to i3
while the desktop is open. It does nothing else and reads nothing on screen. The rice
uses `Mod4`, so without it most i3 shortcuts don't work from a hardware keyboard.

To turn it on:

1. GrapheneOS and Android 13+ block accessibility services in apps installed outside an
   app store. Open Settings > Apps > FakeLinux, open the ⋮ menu and choose
   **Allow restricted settings** (the menu item appears only after you have tried to turn
   the service on once).
2. Settings > Accessibility > FakeLinux Super key > on. The touchpad screen has a button
   that opens this page.

Turn it off the same way. Ctrl, Alt, Tab and letters work without it.
