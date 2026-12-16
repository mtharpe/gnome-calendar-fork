#!/bin/bash
# Runs ON the Sprite, as root. Usage: run.sh [development|public|private|release]   (default: development)
# private (alias release) is the owner's org.gnome.Calendar drop-in (#73); CI never builds it.
# Builds and tests the code sent by `sprite.sh send` exactly as CI does, with the logs in /srv/logs.
# sprite.sh passes SPRITE_LEASE (path of lease.sh) and SPRITE_TOKEN: the build starts only for
# the caller holding the lease on the source tree (#78).
set -uo pipefail
profile=${1:-development}
case "$profile" in development|public|private|release) ;; *) echo "profile: development, public or private (release)" >&2; exit 2 ;; esac
[ "$(id -u)" = 0 ] || { echo 'run as root: sudo bash run.sh' >&2; exit 1; }
[ -n "${SPRITE_LEASE:-}" ] && [ -n "${SPRITE_TOKEN:-}" ] || { echo 'start it with tools/sprite/sprite.sh run' >&2; exit 2; }
bash "$SPRITE_LEASE" ready "$SPRITE_TOKEN" "running $profile" || exit $?
hb_interval=${SPRITE_HEARTBEAT_INTERVAL:-300}
hb_pid=
stop_heartbeat() {
    if [ -n "$hb_pid" ]; then
        kill "$hb_pid" 2>/dev/null || true
        wait "$hb_pid" 2>/dev/null || true
        hb_pid=
    fi
}
trap stop_heartbeat EXIT
(
    while sleep "$hb_interval"; do
        bash "$SPRITE_LEASE" check "$SPRITE_TOKEN" "running $profile" >/dev/null 2>&1 || exit 0
    done
) </dev/null >/dev/null 2>&1 &
hb_pid=$!
# CALENDAR_CI=1 skips the container checks and keeps the builder log on the terminal; FLATPAK_BWRAP is the /proc workaround;
# UTC again in case the image reset it.
export CALENDAR_CI=1 CALENDAR_CONTAINER_STATE=/srv/state FLATPAK_BWRAP=/srv/bwrap-wrap.py CALENDAR_PROFILE="$profile"
ln -sf /usr/share/zoneinfo/UTC /etc/localtime
cd /srv/src/gnome-calendar || { echo 'no code on the Sprite: run sprite.sh send first' >&2; exit 1; }
mkdir -p /srv/logs
log=/srv/logs/$profile-$(date -u +%Y%m%dT%H%M%SZ).log
start=$(date +%s)
# First line of every log: the commit actually in the tree.
{ bash "$SPRITE_LEASE" built-line; ./build.sh; } 2>&1 | tee "$log"
rc=${PIPESTATUS[0]}
echo "== $profile rc=$rc seconds=$(( $(date +%s)-start )) log=$log"
ls -l dist/*/ 2>/dev/null | tail -20
exit "$rc"
