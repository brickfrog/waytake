#!/bin/sh
set -eu
for program in sway pipewire wireplumber pw-cli gst-launch-1.0 ffprobe; do
    command -v "$program" >/dev/null || { echo "Missing $program" >&2; exit 1; }
done
test_binary="$PWD/test-screen-capture"
runtime=$(mktemp -d)
pids=""
cleanup() {
    if [ -n "$pids" ]; then
        kill $pids 2>/dev/null || true
        wait || true
    fi
    rm -rf "$runtime"
}
trap cleanup EXIT
cd "$runtime"
export XDG_RUNTIME_DIR="$runtime" PIPEWIRE_RUNTIME_DIR="$runtime" WAYTAKE_TEST_RUNTIME="$runtime"
export XDG_CONFIG_HOME="$runtime/config" XDG_STATE_HOME="$runtime/state"
export GDK_BACKEND=wayland GSK_RENDERER=cairo GTK_A11Y=none
unset DISPLAY WAYLAND_DISPLAY WAYLAND_SOCKET SWAYSOCK PIPEWIRE_REMOTE
cat >sway.conf <<'CONFIG'
xwayland disable
output HEADLESS-1 mode 1920x1080 scale 1.25
CONFIG
WLR_BACKENDS=headless WLR_HEADLESS_OUTPUTS=1 WLR_RENDERER=pixman sway -c "$runtime/sway.conf" >sway.log 2>&1 &
pids="$!"
pipewire >pipewire.log 2>&1 &
pids="$! $pids"
for i in $(seq 1 100); do
    [ -S wayland-1 ] && [ -S pipewire-0 ] && break
    sleep 0.05
done
[ -S wayland-1 ] && [ -S pipewire-0 ] || { cat *.log >&2; exit 1; }
export WAYLAND_DISPLAY=wayland-1
wireplumber -p policy >wireplumber.log 2>&1 &
pids="$! $pids"
# A portal creates a new source per session. Reusing a disconnected
# pipewiresink can race renegotiation while the previous link is closing.
for n in 1 2 3 4 5; do
    gst-launch-1.0 -q videotestsrc is-live=true pattern=ball ! \
        video/x-raw,format=BGRx,width=1920,height=1080,framerate=30/1 ! \
        pipewiresink mode=provide stream-properties="props,node.name=recorder-test-$n,media.class=Video/Source" >"source-$n.log" 2>&1 &
    pids="$! $pids"
done
for i in $(seq 1 100); do
    nodes=$(pw-cli ls Node | awk '/id [0-9]+,/ {id=int($2)} /node.name = "recorder-test-/ {print id}')
    set -- $nodes
    [ "$#" -eq 5 ] && break
    sleep 0.05
done
[ "$#" -eq 5 ] || { cat *.log >&2; exit 1; }
export WAYTAKE_TEST_NODES="$*"
G_DEBUG=fatal-criticals "$test_binary"
