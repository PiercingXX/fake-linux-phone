#!/usr/bin/env bash
# GitHub.com/PiercingXX
#
# Host tests for the path redirect in app/assets/socket_hook.c.
#
# Builds the hook for this machine's libc, lays out a fake app sandbox that
# looks like the phone's (<app>/files/usr, <app>/files/home, <app>/files/tmp),
# and runs tests/hook/hook_test.c with the hook preloaded.
#
# Usage: tests/hook/run.sh            (CC=clang tests/hook/run.sh to switch compiler)

set -euo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
repo="$(cd "$here/../.." && pwd)"
cc="${CC:-cc}"

# The hook redirects /tmp, /usr, /bin, /lib, /etc and /var, so the sandbox must
# live somewhere else. Unix socket paths are limited to 107 bytes, so keep it short.
base="${HOOKTEST_DIR:-$HOME}"
case "$base/" in
    /tmp/*|/usr/*|/bin/*|/lib/*|/etc/*|/var/*)
        echo "HOOKTEST_DIR must not be under /tmp, /usr, /bin, /lib, /etc or /var" >&2
        exit 2
        ;;
esac
work="$(mktemp -d "$base/flh.XXXXXX")"
trap 'rm -rf -- "$work"' EXIT

app="$work/a"
prefix="$app/files/usr"
mkdir -p "$prefix/bin" "$prefix/lib" "$prefix/etc" "$prefix/var" \
    "$app/files/home" "$app/files/tmp"

"$cc" -std=gnu11 -Wall -Wextra -Werror -O2 -shared -fPIC \
    -o "$prefix/lib/libsocket_hook.so" "$repo/app/assets/socket_hook.c" -ldl -lpthread
"$cc" -std=gnu11 -Wall -Wextra -O1 -o "$work/hook_test" "$here/hook_test.c" -ldl

echo "termux-usr" > "$prefix/etc/marker.conf"
touch "$app/files/home/.marker"
printf '#!/bin/sh\nexit 0\n' > "$prefix/bin/sh-marker"
ln -s "$(command -v sh)" "$prefix/bin/sh"
ln -s "$(command -v env)" "$prefix/bin/env"

printf '#!/data/data/com.termux/files/usr/bin/sh\necho "hello:$1"\n' > "$prefix/bin/hello"
printf '#!/usr/bin/env sh\necho "hello:$1"\n' > "$prefix/bin/hello-env"
printf '#!/bin/sh -e\necho "hello:$1"\n' > "$prefix/bin/hello-bin-sh"
printf '#!/data/data/com.termux/files/usr/bin/sh\necho "$HOOKTEST_ENV"\n' \
    > "$prefix/bin/hello-printenv"
# Only the scripts: chmod follows the sh and env symlinks to the system binaries.
find "$prefix/bin" -maxdepth 1 -type f -exec chmod 755 {} +

# Everything the test spawns sees the same world the phone does.
env -i \
    HOME="$app/files/home" \
    PATH="$prefix/bin" \
    TMPDIR="$app/files/tmp" \
    HOOKTEST_PREFIX="$prefix" \
    HOOKTEST_APPDATA="$app" \
    LD_PRELOAD="$prefix/lib/libsocket_hook.so" \
    "$work/hook_test"
