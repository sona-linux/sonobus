#!/usr/bin/env bash
# The control socket test: three headless SonoBus instances, each with a
# PipeWire of its own, meet on a connection server of the test's own and
# send sound to each other (tests/control_socket_test.py says what is
# checked).
#
#   nix build -f tests/test-tools.nix -o /tmp/sb-tools     (once)
#   nix build -o /tmp/sb-result                            (SonoBus itself)
#   PATH=$(readlink -f /tmp/sb-tools)/bin:$PATH tests/private.sh tests/control-socket-test.sh \
#       $(readlink -f /tmp/sb-result)/bin/sonobus $(readlink -f /tmp/sb-result)/bin/sonobus-aooserver
#
# (Paths in /tmp are not seen inside tests/private.sh unless given in
# SB_TEST_BIND; /nix/store paths always are.)
#
# Run inside tests/private.sh: no network but 127.0.0.1, no sound cards, a
# /tmp of its own. Here the test also gets its own folders and its own
# D-Bus session. Nothing is heard, nothing leaves the computer.
#
# Needs on PATH: pipewire, pipewire-pulse, wireplumber, pactl, pacat, parec,
# dbus-run-session, python3.
set -euo pipefail
sonobus=$(readlink -f "${1:?the sonobus program}")
aooserver=$(readlink -f "${2:?the sonobus-aooserver program}")
here=$(cd "$(dirname "$0")" && pwd)
for prog in pipewire pipewire-pulse wireplumber pactl pacat parec dbus-run-session python3; do
    command -v "$prog" > /dev/null || { echo "$prog is missing"; exit 1; }
done

T=/tmp/sb-socket-test
rm -rf "$T"; mkdir -p "$T/home"
export HOME=$T/home
unset DISPLAY WAYLAND_DISPLAY DBUS_SESSION_BUS_ADDRESS XDG_RUNTIME_DIR PULSE_SERVER PIPEWIRE_REMOTE || true
conf=$(dirname "$(dirname "$(readlink -f "$(command -v dbus-run-session)")")")/share/dbus-1/session.conf
args=()
[ -f "$conf" ] && args=(--config-file="$conf")
dbus-run-session "${args[@]}" -- python3 -I "$here/control_socket_test.py" "$sonobus" "$aooserver" "$T"
