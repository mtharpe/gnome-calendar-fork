#!/bin/sh
# The private drop-in identity (org.gnome.Calendar, the owner's build, #73) must
# build, and its identity-dependent files must check out: the upstream metainfo
# validates and the Shell search provider is exported where its ini says.
# Uses the dependencies of the last `bash build.sh`, like run-dev-sdk-tests.sh.
# Usage: sh tools/ci/run-private-sdk-checks.sh
set -eu
root=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
build=${CALENDAR_PRIVATE_TEST_BUILD:-$root/.superpowers/build-sdk-private}
if [ ! -d "$root/.superpowers/flatpak-build/files/lib" ]; then
    echo 'Run "bash build.sh" once first: it prepares the SDK dependencies.' >&2
    exit 1
fi
exec sh "$root/tools/container-flatpak.sh" flatpak build --filesystem="$root" \
    "$root/.superpowers/flatpak-build" sh -c '
        set -eu
        root=$1 build=$2
        cd "$root"
        if [ ! -f "$build/build.ninja" ]; then
            meson setup "$build" -Dprofile=default -Dbuildtype=release -Dapp_id=org.gnome.Calendar --prefix=/app
        fi
        ninja -C "$build"
        grep -qx "Name=Calendar" "$build/data/org.gnome.Calendar.desktop"
        test -f "$build/data/org.gnome.Calendar.search-provider.ini"
        # The drop-in keeps the upstream metainfo; the fork identities have their own.
        grep -q "<developer id=\"org.gnome\">" "$build/src/appdata/org.gnome.Calendar.metainfo.xml"
        cd "$build"
        dbus-run-session -- sh "$root/tools/run-sdk-tests.sh" \
            "Validate appstream file" search-provider-path shell-search-provider' sh "$root" "$build"
