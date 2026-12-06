#!/bin/sh
# The flatpak-builder test step (build-aux/org.gnome.Calendar.json "test-commands").
# Runs the SDK suite with tools/run-sdk-tests.sh, then lets
# tools/ci/check-test-results.py decide, with the same known-failure list and
# minimum test count as CI: the build goes on past known failures and stops on
# any new failure, a missing test log, or too few tests.
# `./build.sh --disable-tests` skips this step entirely.
set -eu
source_root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
if [ -f build.ninja ]; then build_root=$PWD; else build_root=$source_root/_flatpak_build; fi
log=$build_root/meson-logs/testlog.json
# Never judge a log left over from an earlier run.
rm -f -- "$log"
status=0
dbus-run-session -- sh "$source_root/tools/run-sdk-tests.sh" "$@" || status=$?
echo "meson test exit status: $status (judged against tools/ci/known-failures.txt)"
if [ ! -f "$log" ]; then
    echo "No test log at $log: the suite did not run." >&2
    exit 1
fi
exec python3 "$source_root/tools/ci/check-test-results.py" "$log"
