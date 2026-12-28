#!/usr/bin/env bash
# Builds build/bin/bloodvnc. Run native/<platform>/build.sh (or native/stub/build.sh) and tools/deps.sh first.
set -euo pipefail
cd "$(dirname "$0")/.."
PATH=$HOME/.local/blood-0.0.25:$PATH; export BLOOD_CC=${BLOOD_CC:-clang-19}
mkdir -p build/bin src/core/lib
cp build/native/libbvnative.a src/core/lib/
blood build bloodvnc.main --release -o build/bin/bloodvnc "$@"
