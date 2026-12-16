#!/bin/bash
# Host-side driver for the debugging Sprite (see README.md). It only talks to the
# Sprite through the `sprite` CLI: no GitHub access and no credentials go to it.
#   sprite.sh setup [--wait]                   install tooling + SDK (once, ~10 min)
#   sprite.sh send [--wait] [<commit>]         take the lease, replace the code with `git archive <commit>`
#   sprite.sh run [--keep] [development|public|private]  build + test, then release the lease (--keep holds it)
#   sprite.sh release [--force]                give the lease back (--force: whoever holds it)
#   sprite.sh status                           show the lease holder and the commit on the Sprite
#   sprite.sh fetch <remote-path>              print a file from the Sprite (for example a log)
#   sprite.sh checkpoint "<comment>"            take a Sprite checkpoint (before dependency upgrades, bulk refactors)
set -euo pipefail
# The Fly.io organisation that owns the Sprite has no default here, so the repository names
# none: set SPRITE_ORG once in your shell profile (README.md, "Setup").
org=${SPRITE_ORG:-}
name=${SPRITE_NAME:-gnome-calendar}
here=$(cd "$(dirname "$0")" && pwd)
busy=75
sp() { sprite -o "$org" -s "$name" "$@"; }

# The lease token lives in this worktree's own git dir, so each worktree is its own owner.
# Two agents sharing one worktree each set SPRITE_LOCK_TOKEN (32 hex digits) to stay apart;
# SPRITE_LOCK_OWNER only changes the label others see.
token_file=$(git rev-parse --path-format=absolute --git-path sprite-lease-token)
token() {
    if [ -n "${SPRITE_LOCK_TOKEN:-}" ]; then
        [[ $SPRITE_LOCK_TOKEN =~ ^[0-9a-f]{32}$ ]] || { echo 'SPRITE_LOCK_TOKEN: 32 lowercase hex digits' >&2; exit 2; }
        echo "$SPRITE_LOCK_TOKEN"; return
    fi
    [ -s "$token_file" ] || od -An -N16 -tx1 /dev/urandom | tr -d ' \n' > "$token_file"
    cat "$token_file"
}
owner=${SPRITE_LOCK_OWNER:-$(id -un)@$(hostname -s) $(basename "$(git rev-parse --show-toplevel)")}
# Everything uploaded to the Sprite goes into one directory made there by `mktemp -d` (mode 0700,
# unpredictable name) and removed on exit. Never stage under a fixed or guessable /tmp name:
# the scripts run under sudo, so a pre-planted file or symlink there would run as root.
stage=
mkstage() {
    [ -n "$stage" ] && return 0
    stage=$(sp exec --no-stdin -- mktemp -d /tmp/sprite-stage.XXXXXXXXXX | tr -d '\r\n')
    if [[ ! $stage =~ ^/tmp/sprite-stage\.[A-Za-z0-9]{10}$ ]]; then
        echo "sprite.sh: could not create a staging directory on the Sprite" >&2
        stage=
        exit 1
    fi
}
cleanup() { [ -n "$stage" ] && sp exec --no-stdin -- rm -rf -- "$stage" >/dev/null 2>&1; return 0; }
trap cleanup EXIT
# Settings lease.sh reads on the Sprite. SPRITE_LOCK_DIR and SPRITE_SRC_DIR are for testing the
# lease in a scratch directory; run.sh always builds /srv/src/gnome-calendar.
lease_env=(SPRITE_LOCK_STALE_HOURS="${SPRITE_LOCK_STALE_HOURS:-2}")
[ -n "${SPRITE_LOCK_DIR:-}" ] && lease_env+=(SPRITE_LOCK_DIR="$SPRITE_LOCK_DIR")
[ -n "${SPRITE_SRC_DIR:-}" ] && lease_env+=(SPRITE_SRC_DIR="$SPRITE_SRC_DIR")
# lease <args...>: run lease.sh on the Sprite as root.
lease() {
    mkstage
    sp exec --no-stdin --file "$here/lease.sh:$stage/lease.sh" -- sudo env "${lease_env[@]}" bash "$stage/lease.sh" "$@"
}
# acquire <wait> <sha>: take the lease, polling every SPRITE_LOCK_POLL seconds (default 60) with --wait.
acquire() {
    local rc
    while :; do
        rc=0; lease acquire "$(token)" "$owner" "$2" || rc=$?
        [ "$rc" = "$busy" ] && [ "$1" = 1 ] || return "$rc"
        echo "waiting for the lease (retry in ${SPRITE_LOCK_POLL:-60} s)..." >&2
        sleep "${SPRITE_LOCK_POLL:-60}"
    done
}

cmd=${1:-}; [ $# -gt 0 ] && shift
wait=0 keep=0 force=0
args=()
for a in "$@"; do
    case "$a" in --wait) wait=1 ;; --keep) keep=1 ;; --force) force=1 ;; *) args+=("$a") ;; esac
done
set -- "${args[@]+"${args[@]}"}"

# Every command but the usage text talks to the Sprite: stop before the first call
# (and before taking any lease) when the organisation is missing.
case "$cmd" in
setup|send|run|release|status|fetch|checkpoint)
    if [ -z "$org" ]; then
        echo 'sprite.sh: SPRITE_ORG is not set; export it to the Fly.io organisation that owns the Sprite' >&2
        echo '(once, in your shell profile: see "Setup" in tools/sprite/README.md)' >&2
        exit 2
    fi ;;
esac

case "$cmd" in
setup)
    # A lease this worktree already holds (send, run --keep) is used as is and kept.
    held=0; lease check "$(token)" 2>/dev/null >&2 && held=1
    [ "$held" = 1 ] || acquire "$wait" setup
    rc=0
    mkstage
    sp exec --no-stdin --file "$here/setup.sh:$stage/setup.sh" --file "$here/bwrap-wrap.py:$stage/bwrap-wrap.py" -- \
        sudo bash "$stage/setup.sh" || rc=$?
    [ "$held" = 1 ] || lease release "$(token)"
    exit "$rc" ;;
send)
    commit=$(git rev-parse --verify "${1:-HEAD}^{commit}")
    # Tracked files only: no .git, no caches, no untracked or ignored files, no credentials.
    sum=$(git archive "$commit" | sha256sum | cut -d' ' -f1)
    held=0; lease check "$(token)" 2>/dev/null >&2 && held=1
    acquire "$wait" "$commit"
    echo "sending $commit (git archive sha256 $sum)"
    # The Sprite checks the sha256 and the commit id embedded by git archive before replacing the tree.
    mkstage
    rc=0
    git archive "$commit" | sp exec --stdin --file "$here/lease.sh:$stage/lease.sh" -- \
        sudo env "${lease_env[@]}" bash "$stage/lease.sh" extract "$(token)" "$commit" "$sum" || rc=$?
    if [ "$rc" -ne 0 ] && [ "$held" = 0 ]; then
        lease release "$(token)" >/dev/null 2>&1 || true
    fi
    exit "$rc" ;;
run)
    profile=${1:-development}
    case "$profile" in development|public|private|release) ;; *) echo "profile: development, public or private (release)" >&2; exit 2 ;; esac
    rc=0
    mkstage
    sp exec --no-stdin --file "$here/lease.sh:$stage/lease.sh" --file "$here/run.sh:$stage/run.sh" -- \
        sudo env "${lease_env[@]}" SPRITE_LEASE="$stage/lease.sh" SPRITE_TOKEN="$(token)" bash "$stage/run.sh" "$profile" || rc=$?
    # Release whatever the exit code (build.sh may itself return 75); after a refused run
    # the lease is someone else's and release just declines.
    [ "$keep" = 0 ] && { lease release "$(token)" >/dev/null 2>&1 || true; }
    [ "$keep" = 1 ] && echo "lease kept: run again, or sprite.sh release when done"
    exit "$rc" ;;
release)
    if [ "$force" = 1 ]; then lease release --force; else lease release "$(token)"; fi ;;
status)
    lease status ;;
fetch)
    [ -n "${1:-}" ] || { echo 'usage: sprite.sh fetch <remote-path>' >&2; exit 2; }
    sp exec --no-stdin -- sudo cat "$1" ;;
checkpoint)
    # Take one before dependency upgrades or bulk refactors. Restoring one is the owner's call:
    # never run `sprite checkpoint restore` without the owner's confirmation.
    [ -n "${1:-}" ] || { echo 'usage: sprite.sh checkpoint "<comment>"' >&2; exit 2; }
    sp checkpoint create --comment "$1" ;;
*)  sed -n '2,11p' "$0" >&2; exit 2 ;;
esac
