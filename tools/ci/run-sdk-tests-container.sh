#!/bin/sh
# Headless GTK checks for the CircleCI sdk-tests job, on a native build in a
# Fedora container. It mirrors tools/run-sdk-tests.sh (the flatpak-builder test
# step) without the /.flatpak-info guard: the same private XDG directories,
# callback-free D-Bus setup, Broadway display and environment, but for a build
# made with meson/ninja in the container (the sdk-tests job) instead of inside
# the Flatpak SDK.
# Usage: sh tools/ci/run-sdk-tests-container.sh [build dir] [meson test arguments]
# The build dir defaults to .superpowers/build-sdk from the repository root.
set -eu
source_root=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
if [ "$#" -gt 0 ]; then
    build_root=$1
    shift
elif [ -f build.ninja ]; then
    build_root=$PWD
else
    build_root=$source_root/.superpowers/build-sdk
fi
test_state=$(mktemp -d /tmp/calendar-sdk-tests-XXXXXX)
daemon_pid=
cleanup() {
    if [ -n "$daemon_pid" ]; then kill "$daemon_pid" 2>/dev/null || true; wait "$daemon_pid" 2>/dev/null || true; fi
    rm -rf -- "$test_state"
}
trap cleanup EXIT
trap 'exit 130' HUP INT TERM
umask 077
mkdir -p "$test_state/runtime" "$test_state/config" "$test_state/cache" "$test_state/data" "$test_state/state"
export XDG_RUNTIME_DIR="$test_state/runtime" XDG_CONFIG_HOME="$test_state/config"
export XDG_CACHE_HOME="$test_state/cache" XDG_DATA_HOME="$test_state/data" XDG_STATE_HOME="$test_state/state"
export DBUS_SYSTEM_BUS_ADDRESS="unix:path=$test_state/no-system-bus"
export GTK_A11Y=none NO_AT_BRIDGE=1 ADW_DISABLE_PORTAL=1 GDK_DEBUG=no-portals
export GDK_BACKEND=broadway BROADWAY_DISPLAY=:37
# Broadway has no GL display. WebKit probes its DMA-BUF renderer before applying
# per-view settings; disable that renderer in this headless test environment.
export WEBKIT_DISABLE_DMABUF_RENDERER=1
# This container intentionally has no Flatpak portal or parent desktop bus.
# WebKit's nested Flatpak launcher cannot run here with its sandbox intact.
# The real browser tests run in the native container; report the SDK target SKIP.
export CALENDAR_TEST_NO_FLATPAK_PORTAL=1
unset DISPLAY WAYLAND_DISPLAY XAUTHORITY AT_SPI_BUS_ADDRESS SESSION_MANAGER
gtk4-broadwayd --address=127.0.0.1 --port=0 :37 > "$test_state/broadway.log" 2>&1 &
daemon_pid=$!
# Broadway names its local socket with the display number plus one.
attempt=0
while [ ! -S "$XDG_RUNTIME_DIR/broadway38.socket" ]; do
    if ! kill -0 "$daemon_pid" 2>/dev/null || [ "$attempt" -ge 100 ]; then
        cat "$test_state/broadway.log" >&2
        echo 'Private GTK display did not become ready.' >&2
        exit 1
    fi
    attempt=$((attempt + 1))
    sleep 0.05
done
# The "wayland" suite needs a real GTK backend and aborts under Broadway: the
# wayland-tests job runs it (tools/ci/wayland-tests.txt), not this script.
sh "$source_root/tools/run-test-bus.sh" meson test -C "$build_root" --no-rebuild --print-errorlogs --no-suite wayland "$@"
