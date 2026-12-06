#!/bin/sh
# Runs meson tests under a private headless Wayland compositor, weston or mutter,
# for the GTK tests that abort under Broadway and X11 on GTK 4.24 (see the
# wayland-popover job in .github/workflows/tests.yml). Run it inside
# dbus-run-session, with XDG_RUNTIME_DIR and WAYLAND_DISPLAY set.
# Usage: sh tools/ci/run-wayland-tests.sh <weston|mutter> <build dir> [meson test arguments]
set -eu
compositor=$1
build_root=$2
shift 2
log=$XDG_RUNTIME_DIR/$compositor.log
case $compositor in
weston)
    weston --backend=headless --socket="$WAYLAND_DISPLAY" --width=1280 --height=800 \
        --idle-time=0 > "$log" 2>&1 &
    ;;
mutter)
    mutter --headless --wayland --no-x11 --wayland-display="$WAYLAND_DISPLAY" \
        --virtual-monitor 1280x800 > "$log" 2>&1 &
    ;;
*)
    echo "Unknown compositor: $compositor" >&2
    exit 2
    ;;
esac
compositor_pid=$!
cleanup() {
    kill "$compositor_pid" 2>/dev/null || true
    wait "$compositor_pid" 2>/dev/null || true
}
trap cleanup EXIT
trap 'exit 130' HUP INT TERM
attempt=0
while [ ! -S "$XDG_RUNTIME_DIR/$WAYLAND_DISPLAY" ]; do
    if ! kill -0 "$compositor_pid" 2>/dev/null || [ "$attempt" -ge 200 ]; then
        cat "$log" >&2
        echo "Headless $compositor did not become ready." >&2
        exit 1
    fi
    attempt=$((attempt + 1))
    sleep 0.05
done
meson test -C "$build_root" --no-rebuild --print-errorlogs --verbose "$@"
