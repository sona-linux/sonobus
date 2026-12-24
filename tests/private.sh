#!/usr/bin/env bash
# Runs a command in a private world for SonoBus's tests (bubblewrap):
#  - no network but its own loopback (127.0.0.1): no real SonoBus server
#    (aoo.sonobus.net) and no real group can be reached;
#  - an empty /dev without sound cards (/dev/snd), so nothing can be heard
#    or recorded from a real microphone or speaker;
#  - a /tmp of its own (SB_PRIVATE_TMP, default /tmp/sonobus-tests-UID/tmp),
#    so its hidden display and sockets are nobody else's;
#  - a clean environment (env -i): the person's display, sound server,
#    D-Bus and screen reader are not passed in. The test makes its own.
# The rest of the file system is the real one, so the Nix store and the
# source folder work. A path the test needs that is in the real /tmp (a
# build folder) is given in SB_TEST_BIND (several separated by ":") and is
# bound into the private /tmp at the same place.
#
# The test has its own process numbers (--unshare-pid) and runs as a
# process group of its own (setsid). When it ends, or when this script is
# stopped, that group is stopped: only processes the test started are in it.
set -uo pipefail
private_tmp=${SB_PRIVATE_TMP:-/tmp/sonobus-tests-$(id -u)/tmp}
mkdir -p "$private_tmp" && chmod 700 "$private_tmp"
binds=()
IFS=: read -r -a keep <<< "${SB_TEST_BIND:-}"
for p in "${keep[@]}"; do
    [ -n "$p" ] && binds+=(--bind "$p" "$p")
done
setsid bwrap --bind / / --bind "$private_tmp" /tmp "${binds[@]}" --dev /dev --tmpfs /dev/shm \
    --unshare-net --unshare-ipc --unshare-pid --die-with-parent \
    -- /usr/bin/env -i PATH="$PATH" TERM=dumb LANG=C.UTF-8 "$@" &
group=$!
stop_group() {
    kill -TERM -- "-$group" 2>/dev/null || return 0
    for _ in 1 2 3 4 5 6 7 8 9 10; do
        kill -0 -- "-$group" 2>/dev/null || return 0
        sleep 0.5
    done
    kill -KILL -- "-$group" 2>/dev/null || true
}
trap stop_group EXIT
trap 'exit 143' INT TERM HUP
wait "$group"
