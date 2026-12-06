#!/bin/sh
# Isolate desktop services and user state for container test runs.
set -eu
if [ ! -e /run/.containerenv ] && [ ! -e /.dockerenv ]; then
    echo 'Development tests must run inside the container.' >&2
    exit 1
fi
test_state=$(mktemp -d /tmp/calendar-test-session-XXXXXX)
trap 'rm -rf -- "$test_state"' EXIT
trap 'exit 130' HUP INT TERM
umask 077
mkdir -p "$test_state/runtime" "$test_state/config" "$test_state/cache" "$test_state/data"
export XDG_RUNTIME_DIR="$test_state/runtime"
export XDG_CONFIG_HOME="$test_state/config"
export XDG_CACHE_HOME="$test_state/cache"
export XDG_DATA_HOME="$test_state/data"
export XDG_STATE_HOME="$test_state/state"
mkdir -p "$XDG_STATE_HOME"
export DBUS_SYSTEM_BUS_ADDRESS="unix:path=$test_state/no-system-bus"
unset DBUS_SESSION_BUS_ADDRESS AT_SPI_BUS_ADDRESS SESSION_MANAGER
export GTK_A11Y=none
export NO_AT_BRIDGE=1
export ADW_DISABLE_PORTAL=1
# These widget tests do not exercise portals. Avoid starting a desktop portal or
# keyring daemon, and fail rather than using services from the shared session.
export GDK_DEBUG="no-portals${GDK_DEBUG:+,$GDK_DEBUG}"
test_tools=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
if sh "$test_tools/run-test-bus.sh" xvfb-run -a "$@"; then
    status=0
else
    status=$?
fi
exit "$status"
