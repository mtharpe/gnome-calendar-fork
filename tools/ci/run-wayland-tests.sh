#!/bin/sh
# Runs meson tests under a private headless Wayland compositor, weston or mutter,
# for the GTK tests that abort under Broadway and X11 on GTK 4.24 (see the
# wayland-tests job in .circleci/config.yml). Run it inside
# dbus-run-session, with XDG_RUNTIME_DIR and WAYLAND_DISPLAY set.
# Usage: sh tools/ci/run-wayland-tests.sh <weston|mutter> <build dir> [meson test arguments]
set -eu
compositor=$1
build_root=$2
shift 2
log=$XDG_RUNTIME_DIR/$compositor.log
socket=$XDG_RUNTIME_DIR/$WAYLAND_DISPLAY
rm -f "$socket" "$socket.lock"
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
    rm -f "$socket" "$socket.lock"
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
status=0
# Run sequentially against the single headless compositor so parallel clients
# cannot race surface teardown in Weston 15 and any compositor crash names the
# exact test that triggered it.
meson test -C "$build_root" --no-rebuild --num-processes=1 --print-errorlogs --verbose "$@" || status=$?
# A compositor that died under the tests takes every later test with it: show
# why, so the failure is not blamed on the test that happened to run next.
if ! kill -0 "$compositor_pid" 2>/dev/null; then
    echo "$compositor exited during the tests; its log:" >&2
    cat "$log" >&2
fi
exit "$status"
