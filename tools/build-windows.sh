#!/usr/bin/env bash
# Cross-builds build/bin/bloodvnc.exe on Linux. Needs Clang 19, lld and an xwin SDK (see native/windows/env.sh).
set -euo pipefail
cd "$(dirname "$0")/.."
[ -f src/core/lib/libsodium.lib ] || tools/deps.sh windows
native/windows/build.sh "$@"
. native/windows/env.sh
mkdir -p build/bin src/core/lib
export BLOOD_CPU=${BLOOD_CPU:-x86-64} # Blood asks for AVX2 otherwise, which older PCs don't have
cp build/native/bvnative.lib src/core/lib/
PATH=$HOME/.local/blood-0.0.25:$PATH blood build bloodvnc.main --release --target x86_64-pc-windows-msvc -o build/bin/bloodvnc.exe
PATH=$HOME/.local/blood-0.0.25:$PATH blood build bloodvnc.window.main --release --target x86_64-pc-windows-msvc -o build/bin/bloodvnc-window.exe
python3 tools/gui-exe.py build/bin/bloodvnc-window.exe
i=native/windows/icons # the numbers are in native/windows/common.h
python3 tools/exe-icons.py build/bin/bloodvnc-window.exe 1=$i/bloodvnc.ico
python3 tools/exe-icons.py build/bin/bloodvnc.exe 1=$i/bloodvnc.ico 10=$i/tray-idle-dark.ico 11=$i/tray-idle-light.ico 12=$i/tray-connected-dark.ico 13=$i/tray-connected-light.ico
