#!/bin/sh
# Development-profile counterpart of tools/run-release-sdk-tests.sh: builds with
# the dependencies of the last `bash build.sh` and runs the suite in the SDK.
# Usage: sh tools/ci/run-dev-sdk-tests.sh [meson test arguments]
set -eu
root=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
build=${CALENDAR_DEV_TEST_BUILD:-$root/.superpowers/build-sdk-dev}
if [ ! -d "$root/.superpowers/flatpak-build/files/lib" ]; then
    echo 'Run "bash build.sh" once first: it prepares the SDK dependencies.' >&2
    exit 1
fi
exec sh "$root/tools/container-flatpak.sh" flatpak build --filesystem="$root" \
    "$root/.superpowers/flatpak-build" sh -c '
        set -eu
        root=$1 build=$2; shift 2
        cd "$root"
        if [ ! -f "$build/build.ninja" ]; then
            meson setup "$build" -Dprofile=development --prefix=/app
        fi
        ninja -C "$build"
        cd "$build"
        dbus-run-session -- sh "$root/tools/run-sdk-tests.sh" "$@"' sh "$root" "$build" "$@"
