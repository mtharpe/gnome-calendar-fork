#!/bin/sh
# Native build tooling and SDK state stay inside this container/workspace.
set -eu
# CALENDAR_CI=1 is set only by the CircleCI jobs (.circleci/config.yml)
# and tools/sprite/run.sh, which build in a throwaway runner or the debugging
# Sprite instead of the development container.
if [ -z "${CALENDAR_CI:-}" ] && [ ! -e /run/.containerenv ] && [ ! -e /.dockerenv ]; then
    echo 'Flatpak development must run inside the container.' >&2
    exit 1
fi
case "${1:-}" in
    flatpak|flatpak-builder) tool=$1; shift ;;
    *) echo 'Expected flatpak or flatpak-builder.' >&2; exit 2 ;;
esac
binary=$(command -v "$tool")
case "$(readlink -f "$binary")" in
    */distrobox-host-exec|*/host-spawn|*/flatpak-spawn)
        echo 'Host development wrappers are forbidden. Install native container tooling.' >&2
        exit 1 ;;
esac
root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
container_state=${CALENDAR_CONTAINER_STATE:-$root/.superpowers/flatpak-state}
if [ -L "$container_state" ] || { [ -e "$container_state" ] && [ ! -O "$container_state" ]; }; then
    echo 'Container state must be an owned directory, not a symlink.' >&2
    exit 1
fi
umask 077
mkdir -p "$container_state/runtime" "$container_state/config" "$container_state/cache" "$container_state/data"
export FLATPAK_USER_DIR="$container_state/flatpak"
export XDG_RUNTIME_DIR="$container_state/runtime"
export XDG_CONFIG_HOME="$container_state/config"
export XDG_CACHE_HOME="$container_state/cache"
export XDG_DATA_HOME="$container_state/data"
export DBUS_SYSTEM_BUS_ADDRESS="unix:path=$container_state/no-system-bus"
export DBUS_SESSION_BUS_ADDRESS="unix:path=$container_state/no-session-bus"
unset DISPLAY WAYLAND_DISPLAY XAUTHORITY AT_SPI_BUS_ADDRESS SESSION_MANAGER
# Some container managers expose an unlinked resolver inode (link count zero).
# Nested Flatpak cannot bind that inode. Supply an ordinary copy only inside a
# private mount namespace; the container's and host's /etc remain untouched.
if [ "$tool" = flatpak-builder ] && [ -z "${CALENDAR_CI:-}" ]; then exec > "$container_state/builder.log" 2>&1; fi
needs_namespace=0
if [ "$tool" = flatpak-builder ] || [ "${1:-}" = run ] || [ "${1:-}" = build ]; then needs_namespace=1; fi
if [ "$needs_namespace" = 1 ] && [ "${CALENDAR_FLATPAK_RESOLVER_WORKAROUND:-auto}" != 0 ] && [ -r /etc/resolv.conf ] && [ "$(stat -c %h /etc/resolv.conf 2>/dev/null || echo 1)" = 0 ]; then
    rm -rf -- "$container_state/etc-overlay"
    mkdir -p "$container_state/etc-original" "$container_state/etc-overlay"
    for entry in /etc/*; do
        name=${entry##*/}
        [ "$name" != resolv.conf ] || continue
        resolved=$(readlink -f "$entry") || continue
        case "$resolved" in /etc/*) resolved="$container_state/etc-original/${resolved#/etc/}" ;; esac
        ln -sfn "$resolved" "$container_state/etc-overlay/$name"
    done
    cp --remove-destination /etc/resolv.conf "$container_state/etc-overlay/resolv.conf"
    exec bwrap --unshare-user --unshare-pid --bind / / --proc /proc --dev /dev \
        --ro-bind /etc "$container_state/etc-original" \
        --ro-bind "$container_state/etc-overlay" /etc -- "$binary" "$@"
fi
exec "$binary" "$@"
