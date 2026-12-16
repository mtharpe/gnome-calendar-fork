#!/bin/sh
# One explicitly approved diagnostic fixture; no host bus or Calendar writes.
set -eu
umask 077
if [ ! -e /run/.containerenv ] && [ ! -e /.dockerenv ]; then exit 1; fi
stage=${1:-}
[ "$#" -eq 1 ] || exit 2
case "$stage" in prepare|identify|create|update|delete) ;; *) exit 2 ;; esac
root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
journal="$root/.superpowers/sdd/2026-11-09-daily-driver/zoom-recurring-live.json"
if [ "$stage" = prepare ]; then
    exec sh "$root/tools/container-env.sh" "$root/build/tools/verify-zoom-lifecycle" --prepare-recurring "$journal"
fi
: "${DISPLAY:?Container sign-in requires an X11 display}"
inspection_state="$root/.superpowers/provider-inspection"
inspection_runtime=$(mktemp -d /tmp/calendar-zoom-recurring-XXXXXX)
trap 'rm -rf -- "$inspection_runtime"' EXIT
trap 'exit 130' HUP INT TERM
export XDG_RUNTIME_DIR="$inspection_runtime" XDG_CONFIG_HOME="$inspection_state/config"
export XDG_CACHE_HOME="$inspection_state/cache" XDG_DATA_HOME="$inspection_state/data"
export XDG_STATE_HOME="$inspection_state/state"
export DBUS_SYSTEM_BUS_ADDRESS="unix:path=$inspection_state/no-system-bus"
export GTK_A11Y=none NO_AT_BRIDGE=1 ADW_DISABLE_PORTAL=1 GDK_BACKEND=x11 GDK_DEBUG=no-portals
export GSETTINGS_BACKEND=memory G_MESSAGES_DEBUG=
unset DBUS_SESSION_BUS_ADDRESS AT_SPI_BUS_ADDRESS SESSION_MANAGER WAYLAND_DISPLAY
sh "$root/tools/container-env.sh" sh "$root/tools/run-test-bus.sh" \
    "$root/build/tools/verify-zoom-lifecycle" --recurring-step "$stage" "$inspection_state/zoom" "$journal"
