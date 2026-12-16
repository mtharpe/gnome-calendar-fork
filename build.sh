#!/bin/bash
# Build a Calendar app and one combined app + reminder release.
# Profiles (#73):
#   development (default): io.github.mtharpe.gnome_calendar.Devel, side by side with anything.
#   public: io.github.mtharpe.gnome_calendar, the fork's own identity; GitHub releases publish it.
#   private (alias: release): org.gnome.Calendar, the owner's drop-in that replaces the
#     installed Calendar when its installer runs; built on the Sprite only, never by CI.
set -euo pipefail
cd "$(dirname "$(readlink -f "$0")")"
case "${CALENDAR_PROFILE:-development}" in
    development)
        manifest=build-aux/org.gnome.Calendar.json
        app_id=io.github.mtharpe.gnome_calendar.Devel ;;
    public|private|release)
        identity=${CALENDAR_PROFILE/release/private}
        # The owner's org.gnome.Calendar drop-in is never built by CI, so it can never
        # reach a workflow artifact or a release (#73): build it on the Sprite.
        if [[ $identity == private && ( -n ${GITHUB_ACTIONS:-} || -n ${CIRCLECI:-} ) ]]; then
            echo 'The private org.gnome.Calendar build is not made in CI; use the Sprite.' >&2
            exit 2
        fi
        # Next to the source manifest so its relative source paths resolve the same way.
        manifest=build-aux/.org.gnome.Calendar.$identity.json
        python3 tools/release-manifest.py --identity "$identity" --output "$manifest"
        app_id=$(python3 -c 'import json, sys; print(json.load(open(sys.argv[1]))["app-id"])' "$manifest") ;;
    *) echo 'CALENDAR_PROFILE must be development, public or private (release).' >&2; exit 2 ;;
esac
sh tools/container-flatpak.sh flatpak remote-add --user --if-not-exists flathub https://flathub.org/repo/flathub.flatpakrepo
sh tools/container-flatpak.sh flatpak-builder --user --disable-rofiles-fuse --force-clean \
    --default-branch=master --install-deps-from=flathub --assumeyes \
    --repo=.superpowers/flatpak-repo --state-dir=.superpowers/flatpak-builder \
    .superpowers/flatpak-build "$manifest" "$@"
if [[ " $* " == *" --download-only "* ]]; then exit 0; fi
# CI tests only need the dependencies, built with --stop-at=gnome-calendar.
if [[ -n ${CALENDAR_BUILD_DEPS_ONLY:-} ]]; then exit 0; fi
if [[ -n ${CALENDAR_RELEASE_DIR:-} ]]; then
    release_dir=$CALENDAR_RELEASE_DIR
    mkdir -p "$release_dir"
else
    mkdir -p dist
    release_dir=$(mktemp -d "$PWD/dist/release-XXXXXX")
fi
sh tools/container-flatpak.sh flatpak build-bundle .superpowers/flatpak-repo "$release_dir/calendar.flatpak" \
    "$app_id" master --runtime-repo=https://flathub.org/repo/flathub.flatpakrepo
python3 tools/package-calendar.py --flatpak "$release_dir/calendar.flatpak" --output-dir "$release_dir" --app-id "$app_id"
