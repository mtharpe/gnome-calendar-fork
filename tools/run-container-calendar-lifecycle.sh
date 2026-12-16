#!/bin/sh
# Developer-only native Calendar API diagnostic; requires existing private GOA.
set -eu
umask 077
if [ ! -e /run/.containerenv ] && [ ! -e /.dockerenv ]; then exit 1; fi
root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
case "${1:-}" in
  --invitation-plan)
    [ "$#" -eq 2 ] || exit 2
    exec sh "$root/tools/container-env.sh" "$root/build/tools/verify-calendar-lifecycle" "$@"
    ;;
esac
# Explicit private session location; never fall back to the workstation bus.
: "${CALENDAR_WORKSTATION_SESSION_ENV:?Set CALENDAR_WORKSTATION_SESSION_ENV to the private session.env path}"
session_env=$CALENDAR_WORKSTATION_SESSION_ENV
case "$session_env" in /tmp/calendar-workstation.*/session.env) ;; *) exit 2 ;; esac
[ -f "$session_env" ] && [ ! -L "$session_env" ] || exit 1
[ "$(stat -c %u "$session_env")" = "$(id -u)" ] && [ "$(stat -c %a "$session_env")" = 600 ] || exit 1
. "$session_env"
case "$DBUS_SESSION_BUS_ADDRESS" in unix:*) ;; *) exit 1 ;; esac
export G_MESSAGES_DEBUG= GIO_USE_VFS=local GTK_USE_PORTAL=0
unset AT_SPI_BUS_ADDRESS SESSION_MANAGER
case "${1:-}" in
  --prepare|--prepare-invitation)
    [ "$#" -ge 3 ] && [ "$#" -le 4 ] || exit 2
    mode=$1 provider=$2 journal=$3
    shift 3
    identities=${CALENDAR_WORKSTATION_IDENTITIES:-$root/.superpowers/provider-inspection/workstation-identities.json}
    exec sh "$root/tools/container-env.sh" "$root/build/tools/verify-calendar-lifecycle" "$mode" "$provider" "$journal" "$identities" "$@" 2>/dev/null
    ;;
  --run|--cleanup)
    [ "$#" -eq 2 ] || exit 2
    exec sh "$root/tools/container-env.sh" "$root/build/tools/verify-calendar-lifecycle" "$@" 2>/dev/null
    ;;
  --invitation-step)
    [ "$#" -eq 3 ] || exit 2
    case "$2" in create|update|cancel) ;; *) exit 2 ;; esac
    exec sh "$root/tools/container-env.sh" "$root/build/tools/verify-calendar-lifecycle" "$@" 2>/dev/null
    ;;
  *) exit 2 ;;
esac
