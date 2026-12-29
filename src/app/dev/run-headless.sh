#!/bin/bash
# Runs a command against a private, invisible KWin (virtual backend) on a
# private D-Bus session and a private XDG_RUNTIME_DIR: no window, sound or
# notification can reach the real desktop session.
set -u
# Usage: src/app/dev/run-headless.sh build-app/bin/nimbusphotos --fake-icloud 3000 --dev-script FILE
# Needs kwin_wayland and dbus-run-session.
RT=$(mktemp -d "${TMPDIR:-/tmp}/nimbus-headless.XXXXXX")
exec env -u DISPLAY -u WAYLAND_DISPLAY -u DBUS_SESSION_BUS_ADDRESS \
    XDG_RUNTIME_DIR="$RT" PULSE_SERVER=unix:/nonexistent PIPEWIRE_REMOTE=nonexistent \
    dbus-run-session -- bash -c '
kwin_wayland --virtual --socket nimbus-test-0 --width 1400 --height 900 --no-lockscreen >"$XDG_RUNTIME_DIR/kwin.log" 2>&1 &
KWIN=$!
for i in $(seq 1 100); do [ -S "$XDG_RUNTIME_DIR/nimbus-test-0" ] && break; sleep 0.1; done
WAYLAND_DISPLAY=nimbus-test-0 QT_QPA_PLATFORM=wayland "$@"
rc=$?
kill $KWIN 2>/dev/null; wait $KWIN 2>/dev/null
exit $rc
' headless "$@"
