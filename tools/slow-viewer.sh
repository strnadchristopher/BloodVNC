#!/usr/bin/env bash
# A viewer that needs longer per picture than the host does. How old do its pictures get? Needs the stub library.
# usage: slow-viewer.sh [tcp|udp] [SECONDS] [DELAY_MS one way] [DECODE_MS] [GAP_MS]   HOST and VIEW may name other programs.
set -uo pipefail
cd "$(dirname "$0")/.."
path=${1:-tcp} secs=${2:-20} delay=${3:-0} decode=${4:-12} gap=${5:-7}
HOST=${HOST:-$PWD/build/bin/bloodvnc} VIEW=${VIEW:-$PWD/build/bin/bloodvnc}
dir=$(mktemp -d); port=${PORT:-48110}; loss=0; [[ $path == tcp ]] && loss=100
mkdir "$dir/h" "$dir/v"
BV_STUB_GAP_MS=$gap BLOODVNC_DATA=$dir/h "$HOST" host --port "$port" >"$dir/host.log" 2>&1 & host=$!
python3 -I tools/lossy.py $((port + 1)) "$port" "$loss" "$delay" >"$dir/net.log" & net=$!
trap 'kill $host $net 2>/dev/null; wait 2>/dev/null; rm -rf "$dir"' EXIT
sleep 2
BLOODVNC_DATA=$dir/v "$VIEW" pair 127.0.0.1 "$(BLOODVNC_DATA=$dir/h "$HOST" code)" --port $((port + 1)) >/dev/null
BV_STUB_FRAMES=1000000 BV_STUB_DECODE_MS=$decode BLOODVNC_DATA=$dir/v timeout "$secs" "$VIEW" view 127.0.0.1 --port $((port + 1)) --stats >"$dir/view.log" 2>&1
# Skip the first three seconds, where the connection starts.
grep '^fps' "$dir/view.log" | awk -v name="$path delay=${delay}ms decode=${decode}ms gap=${gap}ms" -v limit="${MAX_MS:-0}" '
  { ms = $4 / 1000; line = line " " int(ms + .5); if (NR > 3) { n++; fps += $2; last = ms; if ($6 / 1000 > worst) worst = $6 / 1000; asked = $(NF - 1); via = $NF } }
  END { printf "%s: fps %.0f, age at end %.0f ms, worst %.0f ms, asked %s, %s\n  mean age each second:%s\n", name, n ? fps / n : 0, last, worst, asked, via, line
        if (!n || fps / n < 10 || (limit && worst > limit)) exit 1 }'
