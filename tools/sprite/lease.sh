#!/bin/bash
# Runs ON the Sprite (tools/sprite/sprite.sh uploads it). Lease on the shared source tree (#78):
# one caller at a time owns /srv/src/gnome-calendar from `send` through `run`.
#   lease.sh acquire <token> <owner> <sha>   take or renew the lease; 75 if someone else holds it
#   lease.sh extract <token> <sha> <sha256>  stdin = git archive; replace the tree (lease required)
#   lease.sh check <token> [<state>]         0 if <token> holds the lease (and refresh it), else 75
#   lease.sh ready <token> <state>           check, and the tree holds the lease's commit (run.sh)
#   lease.sh release <token>|--force         give the lease back
#   lease.sh status                          print the holder and the code last sent
# A lease whose last heartbeat is older than SPRITE_LOCK_STALE_HOURS (default 2) is broken
# with a message by the next acquire. Mutations are serialised with flock on a guard file.
set -euo pipefail
dir=${SPRITE_LOCK_DIR:-/srv/locks}
src=${SPRITE_SRC_DIR:-/srv/src/gnome-calendar}
stale_h=${SPRITE_LOCK_STALE_HOURS:-2}
lease=$dir/gnome-calendar.lease
sent=$dir/gnome-calendar.sent
busy=75

die() { echo "lease: $*" >&2; exit 2; }
[[ $stale_h =~ ^[1-9][0-9]{0,2}$ ]] || die "SPRITE_LOCK_STALE_HOURS must be 1..999 hours"
valid_token() { [[ ${1:-} =~ ^[0-9a-f]{32}$ ]] || die "bad token"; }
valid_sha() { [[ ${1:-} =~ ^([0-9a-f]{40}|setup)$ ]] || die "bad commit id: ${1:-}"; }
valid_src() {
    local p=${1:-}
    [ -n "$p" ] || die "SPRITE_SRC_DIR is empty"
    case "$p/" in */../*|*/./*) die "unsafe SPRITE_SRC_DIR: $p" ;; esac
    [[ $p =~ ^(/srv/src|/tmp)/[^/]+(/[^/]+)*$ ]] || die "unsafe SPRITE_SRC_DIR: $p"
}
iso() { if [[ ${1:-} =~ ^[0-9]+$ ]]; then date -u -d "@$1" +%Y-%m-%dT%H:%M:%SZ; else echo '?'; fi; }

# key=value records; values are read back literally, never sourced.
get() { [ -f "$1" ] || return 0; sed -n "s/^$2=//p" "$1" | head -n1; }
write_record() {  # file, then key value pairs
    local f=$1 tmp; shift
    tmp=$(mktemp "$f.XXXXXX")
    while [ $# -gt 1 ]; do printf '%s=%s\n' "$1" "$2" >> "$tmp"; shift 2; done
    chmod 644 "$tmp"; mv -f "$tmp" "$f"
}
holder() {
    echo "held by: $(get "$lease" owner)"
    echo "  commit: $(get "$lease" sha)   state: $(get "$lease" state)"
    echo "  since: $(iso "$(get "$lease" started)")   last heartbeat: $(iso "$(get "$lease" heartbeat)")"
}
is_stale() {  # a lease without a readable heartbeat counts as stale
    local hb; hb=$(get "$lease" heartbeat); [[ $hb =~ ^[0-9]+$ ]] || return 0
    (( $(date +%s) - hb > stale_h * 3600 ))
}
held_by() { [ -s "$lease" ] && [ "$(get "$lease" token)" = "$1" ]; }
refresh() {  # token, state
    write_record "$lease" token "$1" owner "$(get "$lease" owner)" sha "$(get "$lease" sha)" \
        started "$(get "$lease" started)" heartbeat "$(date +%s)" state "$2"
}

mkdir -p "$dir"
exec 9>"$dir/gnome-calendar.lock"
# A guard held too long reads as "busy" (75), so `sprite.sh --wait` keeps waiting.
guard_wait=${SPRITE_LOCK_GUARD_WAIT:-60}
[[ $guard_wait =~ ^[0-9]{1,4}$ ]] || die "SPRITE_LOCK_GUARD_WAIT must be seconds"
flock -w "$guard_wait" 9 || { echo "lease: $dir/gnome-calendar.lock still taken after $guard_wait s" >&2; exit "$busy"; }

case "${1:-}" in
acquire)
    [ $# = 4 ] || die "usage: acquire <token> <owner> <sha>"
    valid_token "$2"; valid_sha "$4"
    owner=$(printf '%s' "$3" | tr -c 'A-Za-z0-9@._:/+ -' '_' | cut -c1-120)
    [ -n "$owner" ] || die "empty owner"
    now=$(date +%s)
    if [ -s "$lease" ] && ! held_by "$2"; then
        if ! is_stale; then
            echo "Sprite source tree is busy." >&2; holder >&2; exit "$busy"
        fi
        echo "Breaking stale lease (no heartbeat for over $stale_h h):" >&2; holder >&2
    fi
    # Test hook only (tools/ci/test-sprite-lease.py): widen the check-then-write window.
    [ -n "${SPRITE_LOCK_TEST_DELAY:-}" ] && sleep "$SPRITE_LOCK_TEST_DELAY"
    started=$now; held_by "$2" && started=$(get "$lease" started)
    write_record "$lease" token "$2" owner "$owner" sha "$4" started "$started" heartbeat "$now" state acquired
    echo "lease held by $owner for $4 (stale after $stale_h h without heartbeat)" ;;
extract)
    [ $# = 4 ] || die "usage: extract <token> <sha> <sha256> < archive"
    valid_token "$2"; valid_sha "$3"; [[ $4 =~ ^[0-9a-f]{64}$ ]] || die "bad sha256"
    held_by "$2" || { echo "You do not hold the lease: run sprite.sh send again." >&2; [ -s "$lease" ] && holder >&2; exit "$busy"; }
    [ "$(get "$lease" sha)" = "$3" ] || die "the lease is for $(get "$lease" sha), not $3"
    tmp=$(mktemp "$dir/archive.XXXXXX"); trap 'rm -f "$tmp"' EXIT
    cat > "$tmp"
    got=$(sha256sum "$tmp" | cut -d' ' -f1)
    [ "$got" = "$4" ] || die "archive sha256 $got differs from the sent $4"
    id=$(git get-tar-commit-id < "$tmp" || true)
    [ "$id" = "$3" ] || die "archive commit '$id' differs from the sent $3"
    # Forget the previous commit first: a tree left half-extracted must never report it.
    valid_src "$src"
    rm -f "$sent"; rm -rf -- "$src"; mkdir -p "$src"; tar -x -C "$src" -f "$tmp"
    write_record "$sent" sha "$3" archive_sha256 "$4" owner "$(get "$lease" owner)" sent_at "$(date +%s)"
    refresh "$2" sent
    echo "tree replaced with $3: $(find "$src" -type f | wc -l) files, .git: $([ -e "$src/.git" ] && echo present || echo none)" ;;
check)
    [ $# -ge 2 ] || die "usage: check <token> [<state>]"
    valid_token "$2"
    if held_by "$2"; then refresh "$2" "${3:-$(get "$lease" state)}"; exit 0; fi
    echo "You do not hold the Sprite lease: run sprite.sh send first." >&2
    [ -s "$lease" ] && holder >&2; exit "$busy" ;;
ready)
    [ $# = 3 ] || die "usage: ready <token> <state>"
    valid_token "$2"
    held_by "$2" || { echo "You do not hold the Sprite lease: run sprite.sh send first." >&2; [ -s "$lease" ] && holder >&2; exit "$busy"; }
    want=$(get "$lease" sha); have=$(get "$sent" sha)
    [ -n "$have" ] && [ "$have" = "$want" ] ||
        { echo "The tree does not hold the lease's commit $want (sent: ${have:-none}): run sprite.sh send again." >&2; exit "$busy"; }
    refresh "$2" "$3" ;;
release)
    [ $# = 2 ] || die "usage: release <token>|--force"
    [ -s "$lease" ] || { echo "lease already free"; exit 0; }
    if [ "$2" = --force ]; then echo "Forcing release of:"; holder
    else valid_token "$2"; held_by "$2" || { echo "lease is not yours:" >&2; holder >&2; exit "$busy"; }
    fi
    rm -f "$lease"; echo "lease released" ;;
status)
    if [ -s "$lease" ]; then holder; is_stale && echo "  (stale: next acquire breaks it)"; else echo "lease free"; fi
    if [ -s "$sent" ]; then
        echo "tree: commit $(get "$sent" sha) sent by $(get "$sent" owner) at $(iso "$(get "$sent" sent_at)")"
    else echo "tree: no record of a send"; fi ;;
built-line)  # the first line of every run log
    if [ -s "$sent" ]; then
        echo "== built commit $(get "$sent" sha) (git archive sha256 $(get "$sent" archive_sha256), sent by $(get "$sent" owner) at $(iso "$(get "$sent" sent_at)"))"
    else echo "== built commit UNKNOWN (no send record in $sent)"; fi ;;
*) sed -n '2,10p' "$0" >&2; exit 2 ;;
esac
