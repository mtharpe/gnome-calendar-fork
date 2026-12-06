#!/bin/sh
# Run the test suite against a release-configured build, with assertions on.
# Release builds define G_DISABLE_ASSERT; tests/meson.build undoes it for test
# code only, so the application library is checked as it ships (except the few
# sources conference-split-store compiles into its own test program).
# Uses the dependencies of the last `bash build.sh` in the SDK of wherever it runs:
# the GitHub Actions job, the debugging Sprite (tools/sprite) or a container.
# Usage: sh tools/run-release-sdk-tests.sh [meson test arguments, e.g. suite names]
set -eu
if [ -z "${CALENDAR_CI:-}" ] && [ ! -e /run/.containerenv ] && [ ! -e /.dockerenv ]; then
    echo 'Release tests must run inside the container.' >&2
    exit 1
fi
root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
build=${CALENDAR_RELEASE_TEST_BUILD:-$root/.superpowers/build-sdk-release}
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
            meson setup "$build" -Dprofile=default -Dbuildtype=release --prefix=/app
        fi
        ninja -C "$build"
        cd "$build"
        dbus-run-session -- sh "$root/tools/run-sdk-tests.sh" "$@"' sh "$root" "$build" "$@"
