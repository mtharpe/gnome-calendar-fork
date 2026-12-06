#!/bin/bash
# Runs ON the Sprite, as root (tools/sprite/sprite.sh setup does this). Idempotent.
# Installs Flatpak tooling and the GNOME 51 SDK and applies the Sprite workarounds.
set -euo pipefail
[ "$(id -u)" = 0 ] || { echo 'run as root: sudo bash setup.sh' >&2; exit 1; }
export DEBIAN_FRONTEND=noninteractive
apt-get update
apt-get install -y --no-install-recommends flatpak flatpak-builder bubblewrap elfutils git tar zstd \
    xz-utils python3 findutils tzdata dbus dbus-daemon dbus-x11 ca-certificates
# The test suite expects a zone literally named UTC (CI does the same); Ubuntu links Etc/UTC.
ln -sf /usr/share/zoneinfo/UTC /etc/localtime
mkdir -p /srv/state /srv/src /srv/logs
# The Sprite masks parts of /proc, so bwrap cannot mount a fresh proc: see bwrap-wrap.py.
install -m 755 "$(dirname "$0")/bwrap-wrap.py" /srv/bwrap-wrap.py
export FLATPAK_USER_DIR=/srv/state/flatpak
flatpak remote-add --user --if-not-exists flathub https://flathub.org/repo/flathub.flatpakrepo
flatpak install --user -y --noninteractive flathub org.gnome.Platform//51 org.gnome.Sdk//51
echo 'setup done'
