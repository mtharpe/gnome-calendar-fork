#!/bin/sh
# Tests may own names on their private bus, but may not activate desktop services.
set -eu
if [ ! -e /run/.containerenv ] && [ ! -e /.dockerenv ] && [ ! -f /.flatpak-info ]; then
    echo 'Development tests must run inside the container.' >&2
    exit 1
fi
: "${XDG_RUNTIME_DIR:?A private test runtime directory is required}"
test_bus_config=$(mktemp "$XDG_RUNTIME_DIR/calendar-test-bus-XXXXXX.conf")
trap 'rm -f -- "$test_bus_config"' EXIT
trap 'exit 130' HUP INT TERM
# Deliberately no standard_session_servicedirs: WebKit requests portal services
# independently of GTK's no-portals setting. No test needs service activation.
cat > "$test_bus_config" <<'EOF'
<!DOCTYPE busconfig PUBLIC "-//freedesktop//DTD D-Bus Bus Configuration 1.0//EN"
 "http://www.freedesktop.org/standards/dbus/1.0/busconfig.dtd">
<busconfig>
  <type>session</type>
  <listen>unix:tmpdir=/tmp</listen>
  <auth>EXTERNAL</auth>
  <policy context="default">
    <allow send_destination="*"/>
    <allow receive_sender="*"/>
    <allow own="*"/>
  </policy>
</busconfig>
EOF
dbus-run-session --config-file="$test_bus_config" -- "$@"
