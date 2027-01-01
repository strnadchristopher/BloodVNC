#!/usr/bin/env bash
# Runs a host and a viewer with separate identities on this machine. Works with the stub library.
set -uo pipefail
cd "$(dirname "$0")/.."
bin=$PWD/build/bin/bloodvnc; dir=$(mktemp -d); port=${PORT:-47999}; failed=0
mkdir "$dir/h" "$dir/v"
start() { : >"$dir/host.log"; BLOODVNC_DATA=$dir/h "$bin" host --port "$port" >>"$dir/host.log" 2>&1 & host=$!; for _ in $(seq 100); do grep -q Sharing "$dir/host.log" && return; sleep 0.1; done; echo "FAIL  host did not start"; cat "$dir/host.log"; exit 1; }
stop() { kill "$host" 2>/dev/null; wait "$host" 2>/dev/null; }
trap 'stop; rm -rf "$dir"' EXIT
code() { BLOODVNC_DATA=$dir/h "$bin" code; }
viewer() { BLOODVNC_DATA=$dir/v timeout "${LIMIT:-12}" "$bin" "$@" --port "$port" 2>&1; }
expect() { # name, wanted text, command...
  local name=$1 want=$2 out; shift 2; out=$("$@")
  if [[ $out == *"$want"* ]]; then echo "ok    $name"; else echo "FAIL  $name: $out"; failed=1; fi
}
start
expect "unpaired device is refused" "isn't paired" viewer list 127.0.0.1
expect "pairing needs an open code" "wrong or has expired" viewer pair 127.0.0.1 12345678
c=$(code)
expect "wrong code is refused" "wrong or has expired" viewer pair 127.0.0.1 "$(printf %08d $(((10#$c + 1) % 100000000)))"
expect "a wrong guess destroys the code" "wrong or has expired" viewer pair 127.0.0.1 "$c"
stop; start # clears the failure limit
c=$(code)
expect "right code pairs" "Paired" viewer pair 127.0.0.1 "$c"
expect "a used code is dead" "wrong or has expired" viewer pair 127.0.0.1 "$c"
expect "paired device sees the session list" "monitors" viewer list 127.0.0.1
BV_STUB_FRAMES=240 LIMIT=8 expect "video flows over UDP" "udp" viewer view 127.0.0.1 --stats
BV_STUB_FRAMES=240 LIMIT=8 viewer view 127.0.0.1 --stats
expect "a second session works after the first" "monitors" viewer list 127.0.0.1
# This viewer would rather have H.264. A host that only makes HEVC must still show its screen.
: >"$dir/host.log"
BV_STUB_DECODES=259 BV_STUB_FRAMES=60 LIMIT=8 expect "a viewer that prefers H.264 gets it" "udp" viewer view 127.0.0.1 --stats
if [[ $(grep -o "codecs .*" "$dir/host.log" | sort -u) == "codecs 1" ]]; then echo "ok    and asks for nothing else"; else echo "FAIL  codecs asked for"; cat "$dir/host.log"; failed=1; fi
stop; export BV_STUB_ENCODES=2; start; unset BV_STUB_ENCODES
BV_STUB_DECODES=259 BV_STUB_FRAMES=60 LIMIT=12 expect "a host with only HEVC still shows its screen" "udp" viewer view 127.0.0.1 --stats
# AV1 is off until both ends turn it on. Everything here could make and show it, so only the setting keeps it away.
av1() { BLOODVNC_DATA=$dir/h "$bin" av1 share "$1" && BLOODVNC_DATA=$dir/v "$bin" av1 view "$2"; }
asked() { grep -o "codecs .*" "$dir/host.log" | sort -u | tr '\n' ' '; }
without() { # name, what the host's encoder may be asked for
  : >"$dir/host.log"
  local out; out=$(BV_STUB_DECODES=${DECODES:-7} BV_STUB_FRAMES=60 LIMIT=8 viewer view 127.0.0.1 --stats)
  if [[ $out == *"shown 60 bad 0"* && $out != *"AV1 picture"* && $(asked) == "$2" ]]; then echo "ok    $1"; else echo "FAIL  $1: $out"; cat "$dir/host.log"; failed=1; fi
}
stop; export BV_STUB_ENCODES=7; start; unset BV_STUB_ENCODES
for d in h v; do
  if [[ $(BLOODVNC_DATA=$dir/$d "$bin" av1) == $'share off\nview off' ]]; then echo "ok    AV1 is off at first ($d)"; else echo "FAIL  AV1 default ($d)"; failed=1; fi
done
without "no AV1 by default" "codecs 3 "
DECODES=263 without "no AV1 by default when H.264 comes first" "codecs 1 "
av1 on off; without "no AV1 when only the host has it on" "codecs 3 "
av1 off on; without "a host with AV1 off drops it from what a viewer asks for" "codecs 3 "
: >"$dir/host.log"
out=$(BV_STUB_DECODES=4 BV_STUB_FRAMES=60 LIMIT=4 viewer view 127.0.0.1 --stats)
if [[ $out != *"AV1 picture"* && -z $(asked) ]]; then echo "ok    a viewer that asks only for AV1 gets nothing from it"; else echo "FAIL  AV1 only: $out"; failed=1; fi
echo maybe >"$dir/h/av1.share"; without "a damaged setting counts as off" "codecs 3 "
av1 on on
: >"$dir/host.log"
BV_STUB_DECODES=7 BV_STUB_FRAMES=60 LIMIT=8 expect "AV1 flows when both ends have it on" "AV1 picture" viewer view 127.0.0.1 --stats
BV_STUB_DECODES=7 BV_STUB_FRAMES=60 LIMIT=8 expect "and arrives whole" "shown 60 bad 0" viewer view 127.0.0.1 --stats
if [[ $(asked) == "codecs 7 " ]]; then echo "ok    and is asked for"; else echo "FAIL  AV1 asked for"; failed=1; fi
DECODES=3 without "a viewer that can't show AV1 is never sent it" "codecs 3 "
: >"$dir/host.log"
BV_STUB_DECODES=7 BV_STUB_AV1_BREAKS=60 BV_STUB_FRAMES=100000 LIMIT=8 viewer view 127.0.0.1 --stats >"$dir/av1.log"
if [[ $(grep -o "codecs .*" "$dir/host.log" | tr '\n' ' ') == "codecs 7 codecs 3 " ]] && [[ $(tail -4 "$dir/av1.log" | grep -c 'fps [1-9]') -ge 1 ]]; then echo "ok    when AV1 breaks, the same session carries on in HEVC"; else echo "FAIL  AV1 breaking"; cat "$dir/av1.log" "$dir/host.log"; failed=1; fi
av1 on off
stop; export BV_STUB_ENCODES=7 BV_STUB_FORCES=4; start; unset BV_STUB_ENCODES BV_STUB_FORCES
# No picture comes, so the viewer asks again after 3 seconds and again after 6 more. None of that may ask for AV1.
: >"$dir/host.log"
BV_STUB_DECODES=263 BV_STUB_FRAMES=60 LIMIT=13 viewer view 127.0.0.1 --stats >"$dir/av1.log"
if ! grep -q "AV1 picture\|fps [1-9]" "$dir/av1.log" && [[ $(grep -o "codecs .*" "$dir/host.log" | tr '\n' ' ') == "codecs 1 codecs 3 codecs 1 " ]]; then echo "ok    AV1 sent anyway is refused, and asking again leaves it out"; else echo "FAIL  AV1 sent anyway"; cat "$dir/av1.log" "$dir/host.log"; failed=1; fi
av1 on on; stop; start
BV_STUB_DECODES=7 BV_STUB_FRAMES=60 LIMIT=8 expect "a host without AV1 works with a viewer that has it" "shown 60 bad 0" viewer view 127.0.0.1 --stats
av1 off off
stop; start
# The same through a bad network: 5% loss and 20 ms each way, then no UDP at all.
python3 -I tools/lossy.py $((port + 1)) "$port" 5 20 >"$dir/net.log" & net=$!
sleep 1; direct=$port; port=$((port + 1))
expect "pairing works on a bad network" "Paired" viewer pair 127.0.0.1 "$(code)"
out=$(BV_STUB_FRAMES=240 LIMIT=10 viewer view 127.0.0.1 --stats); echo "$out" | tail -4
if [[ $out =~ shown\ ([0-9]+)\ bad\ 0 ]] && (( BASH_REMATCH[1] >= 200 )); then echo "ok    video keeps going at 5% loss"; else echo "FAIL  video at 5% loss"; failed=1; fi
kill -USR1 $net
BV_STUB_FRAMES=240 LIMIT=12 expect "video falls back to TCP" "tcp" viewer view 127.0.0.1 --stats
kill $net; wait $net 2>/dev/null; cat "$dir/net.log"; port=$direct
ps -o %cpu,rss,nlwp -p "$host"
# The host dies mid-session and comes back: the same viewer must pick up again.
BV_STUB_FRAMES=100000 LIMIT=30 viewer view 127.0.0.1 --stats >"$dir/again.log" & again=$!
sleep 4; kill -9 "$host"; wait "$host" 2>/dev/null; before=$(wc -l <"$dir/again.log"); sleep 2; start; wait $again
after=$(tail -n +$((before + 2)) "$dir/again.log" | grep -c 'fps [1-9]')
if ((after >= 2)); then echo "ok    viewer reconnects by itself ($after busy seconds after)"; else echo "FAIL  reconnect"; cat "$dir/again.log"; failed=1; fi
# Mouse capture. Each of 50 steps moves +3 and -2 and presses once, so the host must see 50 of both.
quiet() { # name, wanted capture lines, viewer log
  if [[ $(grep -c "$2" "$3") == 1 ]]; then echo "ok    $1"; else echo "FAIL  $1"; cat "$3"; failed=1; fi
}
: >"$dir/host.log"
BV_STUB_CAPTURE=50 BV_STUB_FRAMES=240 LIMIT=10 viewer view 127.0.0.1 >"$dir/cap.log"
quiet "capture starts once" "capture 1" "$dir/cap.log"
if grep -q "rel 50 nopos 50" "$dir/host.log"; then echo "ok    relative moves and clicks arrive whole, and keys go up at the end"; else echo "FAIL  relative input"; grep release "$dir/host.log"; failed=1; fi
BV_STUB_CAPTURE=50 BV_STUB_FRAMES=100000 LIMIT=9 viewer view 127.0.0.1 >"$dir/cap.log" & again=$!
sleep 3; kill -STOP "$host"; sleep 3
quiet "a silent host ends capture" "capture 0" "$dir/cap.log"
kill -CONT "$host"; wait $again
: >"$dir/host.log"
BLOODVNC_DATA=$dir/v BV_STUB_CAPTURE=50 BV_STUB_FRAMES=100000 "$bin" view 127.0.0.1 --port "$port" >"$dir/cap.log" 2>&1 & again=$!
sleep 3; before=$(wc -l <"$dir/host.log"); kill -STOP $again; sleep 3; tail -n +$((before + 1)) "$dir/host.log" >"$dir/after.log"
if [[ $(grep -c "stub host: release" "$dir/after.log") == 1 ]] && ! grep -q Disconnected "$dir/after.log"; then echo "ok    a silent captured viewer has its keys let go within 3 seconds"; else echo "FAIL  silent viewer"; cat "$dir/after.log"; failed=1; fi
kill -CONT $again; kill $again; wait $again 2>/dev/null
stop; export BV_STUB_RELATIVE=0; start; unset BV_STUB_RELATIVE
BV_STUB_CAPTURE=50 BV_STUB_FRAMES=120 LIMIT=8 viewer view 127.0.0.1 >"$dir/cap.log"
if grep -q "capture 1" "$dir/cap.log" || grep -q "rel [1-9]" "$dir/host.log"; then echo "FAIL  capture on a screen that can't"; failed=1; else echo "ok    a screen that can't is never captured"; fi
stop; rm "$dir/h/device.key"; start
expect "a changed host key is refused" "different computer" viewer list 127.0.0.1
for _ in 1 2 3 4 5 6; do viewer pair 127.0.0.1 1 >/dev/null; done
c=$(code)
out=$(viewer pair 127.0.0.1 "$c")
if [[ $out == *Paired* ]] || ! kill -0 "$host" || [[ $(ss -tln) != *":$port "* ]]; then echo "FAIL  rate limit: $out"; failed=1; else echo "ok    five failures block even the right code: $out"; fi
if out=$(MAX_MS=500 PORT=$((port + 20)) tools/slow-viewer.sh tcp 12); then echo "ok    a slow viewer on TCP stays under half a second behind"; else echo "FAIL  slow viewer on TCP: $out"; failed=1; fi
# Removing a device must close its session while its viewer is still talking, and let the next one in.
stop; start; gone=0
for _ in 1 2 3 4; do
  viewer pair 127.0.0.1 "$(code)" >/dev/null
  BV_STUB_FRAMES=100000 LIMIT=10 viewer view 127.0.0.1 >"$dir/removed.log" & again=$!
  sleep 2; BLOODVNC_DATA=$dir/h "$bin" remove-device "$(BLOODVNC_DATA=$dir/h "$bin" devices | cut -c1-64)" >/dev/null
  wait $again; [[ $? == 12 ]] && gone=$((gone + 1))
done
if ((gone == 4)); then echo "ok    a removed device is sent away while it is viewing"; else echo "FAIL  removed device: $gone of 4 were sent away"; cat "$dir/removed.log"; failed=1; fi
cat "$dir/host.log"; exit $failed
