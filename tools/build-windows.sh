#!/usr/bin/env bash
# Cross-builds build/bin/bloodvnc.exe on Linux. Needs Clang 19, lld and an xwin SDK (see native/windows/env.sh).
set -euo pipefail
cd "$(dirname "$0")/.."
[ -f src/core/lib/libsodium.lib ] || tools/deps.sh windows
native/windows/build.sh "$@"
. native/windows/env.sh
mkdir -p build/bin src/core/lib
cp build/native/bvnative.lib src/core/lib/
PATH=$HOME/.local/blood-0.0.25:$PATH blood build bloodvnc.main --release --target x86_64-pc-windows-msvc -o build/bin/bloodvnc.exe
PATH=$HOME/.local/blood-0.0.25:$PATH blood build bloodvnc.window.main --release --target x86_64-pc-windows-msvc -o build/bin/bloodvnc-window.exe
python3 tools/gui-exe.py build/bin/bloodvnc-window.exe
