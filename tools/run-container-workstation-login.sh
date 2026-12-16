#!/bin/sh
# Developer-only, private container GOA session. No host bus or account store.
set -eu
umask 077
if [ ! -e /run/.containerenv ] && [ ! -e /.dockerenv ]; then
    exit 1
fi
root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
mode=${1:---probe}
case "$mode" in --probe|--login) ;; *) exit 2 ;; esac
if [ "${2:-}" != --private-session ]; then
    mkdir -p "$root/.superpowers/tools"
    session=$(mktemp -d "$root/.superpowers/tools/workstation-session.XXXXXX")
    export HOME="$session/home" XDG_CONFIG_HOME="$session/config" XDG_DATA_HOME="$session/data"
    export XDG_CACHE_HOME="$session/cache" XDG_STATE_HOME="$session/state" XDG_RUNTIME_DIR="$(mktemp -d /tmp/calendar-workstation.XXXXXX)"
    mkdir -p "$HOME" "$XDG_CONFIG_HOME" "$XDG_DATA_HOME/applications" "$XDG_CACHE_HOME" "$XDG_STATE_HOME" "$XDG_RUNTIME_DIR"
    export DBUS_SYSTEM_BUS_ADDRESS=unix:path=/nonexistent/container-system-bus
    unset DBUS_SESSION_BUS_ADDRESS DBUS_STARTER_ADDRESS DBUS_STARTER_BUS_TYPE AT_SPI_BUS_ADDRESS SESSION_MANAGER WAYLAND_DISPLAY G_MESSAGES_DEBUG
    export GDK_BACKEND=x11 GTK_A11Y=none NO_AT_BRIDGE=1 ADW_DISABLE_PORTAL=1 GDK_DEBUG=no-portals GSETTINGS_BACKEND=memory
    export GTK_USE_PORTAL=0 GIO_USE_VFS=local
    exec dbus-run-session -- sh "$root/tools/container-env.sh" sh "$0" "$mode" --private-session 3>&2 2>/dev/null
fi
# Source this private file from another container shell to run read-only checks.
# It contains local bus addresses and directory paths, never OAuth credentials.
for name in HOME XDG_CONFIG_HOME XDG_DATA_HOME XDG_CACHE_HOME XDG_STATE_HOME XDG_RUNTIME_DIR DBUS_SESSION_BUS_ADDRESS DBUS_SYSTEM_BUS_ADDRESS; do
    value=$(printenv "$name")
    escaped=$(printf '%s' "$value" | sed "s/'/'\\\\''/g")
    printf "export %s='%s'\n" "$name" "$escaped"
done > "$XDG_RUNTIME_DIR/session.env"
# Use a fixed executable, private browser profile, and Chromium's normal sandbox.
cat > "$XDG_RUNTIME_DIR/browser" <<'BROWSER'
#!/bin/sh
exec /usr/bin/chromium --user-data-dir="$XDG_DATA_HOME/chromium" --ozone-platform=x11 --no-first-run --no-default-browser-check "$@" >/dev/null 2>&1
BROWSER
chmod 700 "$XDG_RUNTIME_DIR/browser"
cat > "$XDG_DATA_HOME/applications/container-browser.desktop" <<DESKTOP
[Desktop Entry]
Type=Application
Name=Container browser
Exec=$XDG_RUNTIME_DIR/browser %u
MimeType=x-scheme-handler/https;x-scheme-handler/http;
DESKTOP
cp /usr/share/applications/org.gnome.OnlineAccounts.OAuth2.desktop "$XDG_DATA_HOME/applications/"
cat > "$XDG_CONFIG_HOME/mimeapps.list" <<'MIME'
[Default Applications]
x-scheme-handler/https=container-browser.desktop
x-scheme-handler/http=container-browser.desktop
x-scheme-handler/goa-oauth2=org.gnome.OnlineAccounts.OAuth2.desktop
x-scheme-handler/com.googleusercontent.apps.44438659992-7kgjeitenc16ssihbtdjbgguch7ju55s=org.gnome.OnlineAccounts.OAuth2.desktop
MIME
export BROWSER="$XDG_RUNTIME_DIR/browser"
cat > "$XDG_DATA_HOME/applications/mimeinfo.cache" <<'CACHE'
[MIME Cache]
x-scheme-handler/https=container-browser.desktop;
x-scheme-handler/http=container-browser.desktop;
x-scheme-handler/goa-oauth2=org.gnome.OnlineAccounts.OAuth2.desktop;
x-scheme-handler/com.googleusercontent.apps.44438659992-7kgjeitenc16ssihbtdjbgguch7ju55s=org.gnome.OnlineAccounts.OAuth2.desktop;
CACHE
# Empty-password keyring is restricted by the private directory's Unix permissions.
printf '\n' | gnome-keyring-daemon --unlock --components=secrets >/dev/null 2>&1
/usr/libexec/goa-daemon >/dev/null 2>&1 &
goa_pid=$!
trap 'kill "$goa_pid" 2>/dev/null || true' EXIT
trap 'exit 130' HUP INT TERM
# Build against the same private GTK/GLib prefix as Calendar.
cc -Wall -Wextra -Wno-unused-parameter -Werror -o "$root/.superpowers/tools/connect-workstation-accounts" \
    "$root/tools/connect-workstation-accounts.c" $(pkg-config --cflags --libs goa-backend-1.0 libadwaita-1)
# D-Bus activation/GOA errors must never expose URLs or account identifiers.
"$root/.superpowers/tools/connect-workstation-accounts" "$mode" 2>/dev/null
