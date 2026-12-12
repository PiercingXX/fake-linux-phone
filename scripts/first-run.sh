#!/usr/bin/env bash
# GitHub.com/PiercingXX
#
# First run of FakeLinux on a real phone over adb: install the build, launch it,
# record logcat while you go through setup, then look for leftover Termux paths
# and check that the path redirect hook works inside the app's prefix.
#
#   scripts/first-run.sh                  # installs app/build/.../app-debug.apk
#   scripts/first-run.sh path/to/app.apk  # installs that APK
#   scripts/first-run.sh --no-install     # use what is already installed
#   scripts/first-run.sh --scan-only      # skip install and launch, only check the prefix
#
# With more than one device attached, set ANDROID_SERIAL first.
# The prefix checks use `run-as`, which works only for a debug (debuggable) build.
# Everything is written to logs/first-run-<time>/.

set -uo pipefail

PKG="com.piercingxx.linux"
ACTIVITY="$PKG/.MainActivity"
here="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
apk="$here/app/build/app/outputs/flutter-apk/app-debug.apk"
install=1
launch=1

for arg in "$@"; do
    case "$arg" in
        --no-install) install=0 ;;
        --scan-only) install=0; launch=0 ;;
        -h|--help) sed -n '3,16p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
        -*) echo "unknown option: $arg" >&2; exit 2 ;;
        *) apk="$arg" ;;
    esac
done

command -v adb >/dev/null || { echo "adb not found; install Android platform-tools" >&2; exit 1; }

out="$here/logs/first-run-$(date +%Y%m%d-%H%M%S)"
mkdir -p "$out"
report="$out/report.txt"
say() { echo "$*" | tee -a "$report"; }

# ── device ───────────────────────────────────────────────────────────────────
state="$(adb get-state 2>&1)"
if [ "$state" != "device" ]; then
    echo "No single ready device ($state). Plug in the phone, allow USB debugging," >&2
    echo "and set ANDROID_SERIAL if more than one device is attached." >&2
    exit 1
fi
prop() { adb shell getprop "$1" | tr -d '\r'; }
say "Device:  $(prop ro.product.manufacturer) $(prop ro.product.model) ($(prop ro.product.device))"
say "Android: $(prop ro.build.version.release) (SDK $(prop ro.build.version.sdk)), build $(prop ro.build.display.id)"
abi="$(prop ro.product.cpu.abi)"
say "ABI:     $abi"
[ "$abi" = "arm64-v8a" ] || say "WARNING: FakeLinux ships arm64-v8a only; this device reports $abi."
say "Output:  $out"
say ""

# ── install ──────────────────────────────────────────────────────────────────
if [ "$install" = 1 ]; then
    if [ ! -f "$apk" ]; then
        echo "APK not found: $apk" >&2
        echo "Build it first: scripts/fetch-bootstrap.sh && (cd app && flutter build apk --debug)" >&2
        exit 1
    fi
    say "Installing $(basename "$apk") ($(sha256sum "$apk" | cut -c1-16)...)"
    if ! adb install -r "$apk" 2>&1 | tee -a "$report" | grep -q Success; then
        say "Install failed. If the phone has a build signed with another key, uninstall it first:"
        say "  adb uninstall $PKG   (this deletes the app's Linux files)"
        exit 1
    fi
fi

# ── launch and record ────────────────────────────────────────────────────────
if [ "$launch" = 1 ]; then
    adb logcat -c 2>/dev/null || true
    adb logcat -v threadtime -b main,system,crash >"$out/logcat.txt" 2>&1 &
    logcat_pid=$!
    trap 'kill "$logcat_pid" 2>/dev/null' EXIT

    say "Launching $ACTIVITY"
    adb shell am start -n "$ACTIVITY" >>"$report" 2>&1
    echo
    echo "Go through setup on the phone until the desktop is up, or until it fails."
    read -r -p "Press Enter here when you are done... " _
    kill "$logcat_pid" 2>/dev/null
    wait "$logcat_pid" 2>/dev/null
    trap - EXIT

    pid="$(adb shell pidof "$PKG" | tr -d '\r')"
    say ""
    say "App process: ${pid:-not running}"
    say "Log lines recorded: $(wc -l <"$out/logcat.txt")"

    # Lines worth reading first, grouped by what usually causes them.
    grep -E 'FATAL EXCEPTION|AndroidRuntime: |F DEBUG|signal (6|7|11)|SIGSEGV|SIGBUS|SEGV_MTE' "$out/logcat.txt" >"$out/crashes.txt"
    grep -E 'CANNOT LINK EXECUTABLE|dlopen failed|library ".*" not found|cannot locate symbol' "$out/logcat.txt" >"$out/linker.txt"
    grep -E 'com\.termux' "$out/logcat.txt" >"$out/termux-paths-in-log.txt"
    grep -E ' (E|W) (LinuxRuntime|FakeLinuxService|X11ServerService|FakeLinuxHook|DesktopActivity|CmdEntryPoint)' \
        "$out/logcat.txt" >"$out/app-errors.txt"
    grep -E 'avc: +denied' "$out/logcat.txt" | grep -F "$PKG" >"$out/selinux.txt"
    say ""
    say "From logcat:"
    for f in crashes linker termux-paths-in-log app-errors selinux; do
        say "  $(printf '%-22s' "$f.txt") $(wc -l <"$out/$f.txt") line(s)"
    done
fi

# ── prefix checks (debug builds only) ────────────────────────────────────────
say ""
if ! adb shell run-as "$PKG" true >/dev/null 2>&1; then
    say "Skipping the prefix checks: run-as refused. They need a debug build of $PKG."
    say "Done. Logs are in $out"
    exit 0
fi

runas() { adb shell run-as "$PKG" sh -c "'$1'" 2>&1 | tr -d '\r'; }
app_dir="$(runas 'pwd')"
prefix="$app_dir/files/usr"
if [ "$(runas "test -d files/usr/bin && echo yes")" != "yes" ]; then
    say "No prefix at $prefix yet; setup has not unpacked the bootstrap."
    say "Done. Logs are in $out"
    exit 0
fi
say "Prefix: $prefix ($(runas 'du -sh files/usr 2>/dev/null' | cut -f1))"

# Text files that still name com.termux are the ones the relocation should have
# rewritten (scripts, configs, .pc files). Binaries are expected to keep the old
# path and rely on the hook, so they are listed separately for information.
runas 'cd files/usr && grep -rIl "/data/data/com.termux" . 2>/dev/null' | sort >"$out/leftover-text.txt"
runas 'cd files/usr && grep -rl "/data/data/com.termux" . 2>/dev/null' | sort >"$out/leftover-all.txt"
comm -13 "$out/leftover-text.txt" "$out/leftover-all.txt" >"$out/leftover-binary.txt"
say "Files still naming /data/data/com.termux:"
say "  text (should be fixed): $(wc -l <"$out/leftover-text.txt")  -> leftover-text.txt"
say "  binary (hook covers):   $(wc -l <"$out/leftover-binary.txt")  -> leftover-binary.txt"
if [ -s "$out/leftover-text.txt" ]; then
    say "  first few text files:"
    head -n 10 "$out/leftover-text.txt" | sed 's/^/    /' | tee -a "$report" >/dev/null
    head -n 10 "$out/leftover-text.txt" | sed 's/^/    /'
fi

# Run a few commands the way the app does: through bash with the hook preloaded.
say ""
say "Hook smoke test (as the app user, through run-as):"
env_cmd="PREFIX=$prefix HOME=$app_dir/files/home TMPDIR=$app_dir/files/tmp \
LD_LIBRARY_PATH=$prefix/lib PATH=$prefix/bin:/system/bin LD_PRELOAD=$prefix/lib/libsocket_hook.so"
check() {
    local name="$1" cmd="$2"
    local result
    result="$(adb shell run-as "$PKG" sh -c "\"env $env_cmd $prefix/bin/bash -c '$cmd' >/dev/null 2>&1 && echo ok || echo FAIL\"" | tr -d '\r')"
    say "  $(printf '%-44s' "$name") $result"
}
runas 'test -f files/usr/lib/libsocket_hook.so && echo present || echo MISSING' | sed 's/^/  libsocket_hook.so in the prefix: /' | tee -a "$report"
check "bash starts" "true"
check "ls a Termux path" "ls /data/data/com.termux/files/usr/bin"
check "cat a Termux config" "cat /data/data/com.termux/files/usr/etc/bash.bashrc"
check "/usr/bin/env runs a program" "/usr/bin/env true"
check "/bin/sh runs" "/bin/sh -c true"
check "cd into a Termux path" "cd /data/data/com.termux/files/usr/lib"
check "dpkg can read its database" "dpkg -l bash"
check "apt reads its config" "apt-config dump"

say ""
say "Done. Logs are in $out"
say "Send report.txt and the *.txt files next to it when something fails."
