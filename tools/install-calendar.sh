#!/bin/sh
# Release installer: install both components on the target GNOME desktop.
# Development tests use local command doubles; never invoke host wrappers.
set -eu

extension_uuid=calendar-reminder-snooze@mtharpe.github.io
# Earlier builds shipped the same extension under these UUIDs (the second only
# in pre-release builds). They are retired once the current one is installed,
# so two copies never both add snooze actions to the same notification.
legacy_extension_uuids='calendar-reminders@mtharpe calendar-reminder-snooze@gnome-calendar-fork'

# Everything is installed for the user who runs this: as root (sudo included)
# the app and extension would land in root's account, not the desktop user's.
if [ "$(id -u)" = 0 ]; then
    echo 'Run install.sh as your own user, not as root or with sudo: it installs Calendar for the user who runs it.' >&2
    exit 1
fi

bundle_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
for tool in python3 flatpak gnome-shell gnome-extensions gsettings readlink; do
    if ! command -v "$tool" >/dev/null 2>&1; then
        echo "Required desktop tool is missing: $tool" >&2
        exit 1
    fi
done
case "$(readlink -f "$(command -v flatpak)")" in
    */distrobox-host-exec|*/host-spawn|*/flatpak-spawn)
        echo 'Do not route this installer through a container host wrapper.' >&2
        exit 1
        ;;
esac

shell_version=$(gnome-shell --version)
# Isolated mode (-I): no PYTHON* variables (PYTHONOPTIMIZE, PYTHONPATH), user
# site or current directory can change what these checks run.
bundle_info=$(python3 -I - "$bundle_dir" "$shell_version" "$extension_uuid" <<'PY'
import hashlib, json, re, sys, zipfile
from pathlib import Path

# Not assert: an inherited PYTHONOPTIMIZE strips assert statements, and the
# bundle would then be installed unchecked.
class Refused(Exception):
    pass

def require(condition, message):
    if not condition:
        raise Refused(message)

root = Path(sys.argv[1])
try:
    manifest = json.loads((root / 'bundle.json').read_text())
    require(manifest['schema_version'] == 1, 'Unsupported bundle format')
    require(manifest['extension_uuid'] == sys.argv[3], 'Unexpected extension')
    names = {'gnome-calendar.flatpak', 'calendar-reminders.shell-extension.zip', 'install.sh'}
    require(set(manifest['sha256']) == names, 'Incomplete bundle')
    for name in names:
        require(not (root / name).is_symlink(), 'Symlink in release bundle')
        require(hashlib.sha256((root / name).read_bytes()).hexdigest() == manifest['sha256'][name], f'Checksum mismatch: {name}')
    with zipfile.ZipFile(root / 'calendar-reminders.shell-extension.zip') as archive:
        require(set(archive.namelist()) == {'extension.js', 'snooze.js', 'stylesheet.css', 'metadata.json'}, 'Incomplete extension')
        require(archive.testzip() is None, 'Corrupt extension archive')
        metadata = json.loads(archive.read('metadata.json'))
    require(metadata['uuid'] == manifest['extension_uuid'], 'Extension UUID mismatch')
    version = re.search(r'GNOME Shell\s+(\d+)', sys.argv[2])
    require(version and version[1] in metadata['shell-version'], 'This release does not support the running GNOME Shell version')
    require(manifest['app_id'] in ('io.github.mtharpe.gnome_calendar', 'io.github.mtharpe.gnome_calendar.Devel', 'org.gnome.Calendar'), 'Unexpected application ID')
    require(re.fullmatch(r'[A-Za-z0-9._-]+', manifest['branch']), 'Invalid branch')
    print(manifest['app_id'])
    print(manifest['branch'])
except (Refused, OSError, ValueError, KeyError, TypeError, zipfile.BadZipFile) as error:
    sys.exit(f'Cannot install Calendar bundle: {error}')
PY
)
app_id=$(printf '%s\n' "$bundle_info" | sed -n '1p')
branch=$(printf '%s\n' "$bundle_info" | sed -n '2p')

flatpak remote-add --user --if-not-exists flathub https://flathub.org/repo/flathub.flatpakrepo

is_upgrade=0
if flatpak info --user "$app_id" >/dev/null 2>&1; then
    is_upgrade=1
    echo "Upgrading $app_id in place (preserving calendars, settings, and conferencing connections)..."
    flatpak kill "$app_id" >/dev/null 2>&1 || true
else
    echo "Installing $app_id..."
fi

flatpak install --user --noninteractive --reinstall --assumeyes --bundle "$bundle_dir/gnome-calendar.flatpak"
gnome-extensions install --force "$bundle_dir/calendar-reminders.shell-extension.zip"
flatpak make-current --user "$app_id" "$branch"
enabled_now=1
if ! gnome-extensions enable "$extension_uuid"; then
    # A newly installed extension may not be discovered by this Shell session:
    # it is enabled for the next login below.
    enabled_now=0
fi

data_home="${XDG_DATA_HOME:-$HOME/.local/share}"
for legacy in $legacy_extension_uuids; do
    gnome-extensions disable "$legacy" >/dev/null 2>&1 || true
    gnome-extensions uninstall "$legacy" >/dev/null 2>&1 || true
    # Without a running Shell, uninstall cannot reach it: remove the copy an
    # earlier installer put in the user's extension folder, and nothing else.
    legacy_dir="$data_home/gnome-shell/extensions/$legacy"
    if [ -d "$legacy_dir" ] && [ ! -L "$legacy_dir" ] &&
        grep -q "\"uuid\": *\"$legacy\"" "$legacy_dir/metadata.json" 2>/dev/null; then
        rm -rf -- "$legacy_dir"
    fi
done

# Enable the extension for the next login when needed and drop retired UUIDs,
# without replacing other enabled extensions.
current=$(gsettings get org.gnome.shell enabled-extensions)
enabled=$(python3 -I - "$current" "$extension_uuid" "$enabled_now" $legacy_extension_uuids <<'PY'
import ast, sys
value, uuid, enabled_now, legacy = sys.argv[1], sys.argv[2], sys.argv[3], sys.argv[4:]
if value.startswith('@as '):
    value = value[4:]
items = ast.literal_eval(value)
if not isinstance(items, list) or not all(isinstance(item, str) for item in items):
    sys.exit('Invalid enabled-extensions setting')
updated = [item for item in items if item not in legacy]
if enabled_now != '1' and uuid not in updated:
    updated.append(uuid)
print(repr(updated) if updated != items else '')
PY
)
if [ -n "$enabled" ]; then
    gsettings set org.gnome.shell enabled-extensions "$enabled"
fi

# Refresh desktop and icon caches so launcher/icon updates show immediately.
for dir in \
    "$data_home/flatpak/exports/share/applications" \
    "$data_home/applications"
do
    if [ -d "$dir" ] && command -v update-desktop-database >/dev/null 2>&1; then
        update-desktop-database -q "$dir" 2>/dev/null || true
    fi
done
if [ -d "$data_home/flatpak/exports/share/icons/hicolor" ] && command -v gtk-update-icon-cache >/dev/null 2>&1; then
    gtk-update-icon-cache -f -t -q "$data_home/flatpak/exports/share/icons/hicolor" 2>/dev/null || true
fi

if [ "$is_upgrade" = 1 ]; then
    echo "Calendar ($app_id) and its reminder extension have been upgraded in place."
    echo "Your calendars, settings, and conferencing connections in ~/.var/app/$app_id/ were preserved."
else
    echo "Calendar ($app_id) and its reminder extension are installed together."
fi
echo 'Sign out and back in to load the installed extension update.'
