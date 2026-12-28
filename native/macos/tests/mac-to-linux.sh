#!/bin/bash
# The real viewer on a Mac against the real host on this Linux machine, over the network. Run it on the Linux side.
#   HOST_ADDRESS=... MAC=ssh-name REPO=checkout-on-the-mac LINUX=bloodvnc GAME=test-window mac-to-linux.sh OUTPUT-DIR
# The Mac needs ${VIEWER:-build/bin/bloodvnc} and build/native/remote.dylib (tests/remote.m). Uses a private X display and
# throwaway keys, and stops everything it started.
set -u
out=$1; mkdir -p "$out"; port=${PORT:-47833}; dir=$(mktemp -d); chmod 700 "$dir"; pids=
me=${HOST_ADDRESS:?this machine, as the Mac reaches it}
trap 'kill -CONT $host 2>/dev/null; kill $pids 2>/dev/null; sleep 0.5; kill -9 $pids 2>/dev/null; rm -rf "$dir"; ssh "$MAC" "rm -rf $REPO/build/e2e"' EXIT
unset WAYLAND_DISPLAY; export DISPLAY=:87 XDG_SESSION_TYPE=x11 BV_BACKEND=x11 SDL_VIDEO_DRIVER=x11 BLOODVNC_DATA=$dir
Xvfb :87 -screen 0 1920x1080x24 -nolisten tcp >"$out/xvfb.log" 2>&1 & pids="$pids $!"; sleep 1
"$GAME" ${GAME_ARGS:-} >"$out/game.log" 2>&1 & pids="$pids $!"; sleep 1.5
"$LINUX" host --port "$port" >"$out/host.log" 2>&1 & host=$!; pids="$pids $host"; sleep 1.5
code=$("$LINUX" code)
read -r -d "" script <<R
cd $REPO; rm -rf build/e2e; mkdir -p build/e2e/data build/e2e/shots
export BLOODVNC_DATA=\$PWD/build/e2e/data SHOTS=\$PWD/build/e2e/shots; p="$me --port $port"
${VIEWER:-build/bin/bloodvnc} pair $me $code --port $port && ${VIEWER:-build/bin/bloodvnc} list \$p || exit 1
DYLD_INSERT_LIBRARIES=\$PWD/build/native/remote.dylib ${VIEWER:-build/bin/bloodvnc} view \$p --stats & v=\$!
(sleep 60; kill \$v) >/dev/null 2>&1 & wait \$v; echo viewer exit \$?
R
ssh "$MAC" bash -s <<<"$script" 2>&1 |
  while IFS= read -r l; do
    echo "${l//$me/HOST}"
    case $l in *STALL*) (sleep 0.3; kill -STOP $host; sleep 5; kill -CONT $host) & ;; *"past every edge"*) import -window root "$out/linux.png" & ;; esac
  done | tee "$out/mac.log"
scp -q "$MAC:$REPO/build/e2e/shots/*.png" "$out/"
echo "--- game"; grep -v '^game [0-9.]* pointer at' "$out/game.log"; echo "--- host"; tail -5 "$out/host.log"
