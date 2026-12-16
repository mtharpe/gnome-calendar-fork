#!/bin/sh
# Display a container process for explicitly requested interactive provider login.
# This does not launch/install the host Calendar or use the host session bus.
set -eu
if [ ! -e /run/.containerenv ] && [ ! -e /.dockerenv ]; then
    echo 'Provider inspection must run inside the development container.' >&2
    exit 1
fi
: "${DISPLAY:?An X11 display is required for the container sign-in window}"
root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
inspection_state="$root/.superpowers/provider-inspection"
umask 077
inspection_runtime=$(mktemp -d /tmp/calendar-inspection-XXXXXX)
trap 'rm -rf -- "$inspection_runtime"' EXIT
trap 'exit 130' HUP INT TERM
# WebKit's proxy socket must fit the Unix socket path limit. Keep persistent
# profiles in the workspace, but use a short, private container runtime path.
mkdir -p "$inspection_state/config" "$inspection_state/cache" \
    "$inspection_state/data" "$inspection_state/state"
export XDG_RUNTIME_DIR="$inspection_runtime" XDG_CONFIG_HOME="$inspection_state/config"
export XDG_CACHE_HOME="$inspection_state/cache" XDG_DATA_HOME="$inspection_state/data"
export XDG_STATE_HOME="$inspection_state/state"
export DBUS_SYSTEM_BUS_ADDRESS="unix:path=$inspection_state/no-system-bus"
export GTK_A11Y=none NO_AT_BRIDGE=1 ADW_DISABLE_PORTAL=1 GDK_BACKEND=x11 GDK_DEBUG=no-portals
unset DBUS_SESSION_BUS_ADDRESS AT_SPI_BUS_ADDRESS SESSION_MANAGER WAYLAND_DISPLAY G_MESSAGES_DEBUG
export G_MESSAGES_DEBUG=GcalConferenceWebFlow GSETTINGS_BACKEND=memory
inspection_profile=zoom
inspection_report=zoom-schema.json
if [ "${CALENDAR_INSPECTION_LIFECYCLE:-0}" = 1 ]; then
    sh "$root/tools/container-env.sh" sh "$root/tools/run-test-bus.sh" \
        "$root/build/tools/verify-zoom-lifecycle" --run "$inspection_state/zoom" "$inspection_state/zoom-lifecycle.json"
    exit 0
fi
if [ "${CALENDAR_INSPECTION_SETTINGS:-0}" = 1 ]; then
    inspection_report=zoom-settings-schema.json
fi
if [ "${CALENDAR_INSPECTION_SCHEDULE:-0}" = 1 ]; then
    inspection_report=zoom-schedule-schema.json
fi
if [ "${CALENDAR_INSPECTION_CONNECT:-0}" = 1 ]; then
    inspection_report=zoom-connection-verified.json
fi
if [ "${CALENDAR_INSPECTION_PREFLIGHT:-0}" = 1 ]; then
    inspection_report=zoom-preflight.json
fi
if [ "${CALENDAR_INSPECTION_DISABLE_SYNC:-0}" = 1 ]; then
    inspection_report=zoom-sync-setting.json
fi
if [ "${CALENDAR_INSPECTION_PUBLIC_DEBUG:-0}" = 1 ]; then
    inspection_profile=zoom-public-display-debug
    inspection_report=zoom-public-display-schema.json
fi
sh "$root/tools/container-env.sh" sh "$root/tools/run-test-bus.sh" \
    "$root/build/tools/inspect-conference-session" "$inspection_state/$inspection_profile" "$inspection_state/$inspection_report"
