#!/usr/bin/env bash
# Builds build/av1-check/av1-check, or av1-check.exe with "windows". Run the platform's native build first.
set -euo pipefail
cd "$(dirname "$0")/../.."; out=build/av1-check; mkdir -p "$out"
if [ "${1:-}" = windows ]; then
  . native/windows/env.sh
  "$BVNC_CLANG" --target=x86_64-pc-windows-msvc -std=c++20 -O2 -fno-exceptions -fno-rtti -fno-threadsafe-statics -fms-runtime-lib=static -D_WIN32_WINNT=0x0A00 \
    -DWINVER=0x0A00 -D_CRT_SECURE_NO_WARNINGS -Wno-language-extension-token -fuse-ld=lld tools/av1-check/windows.cpp build/native/bvnative.lib \
    -o "$out/av1-check.exe" -Wl,/DEBUG:NONE $(printf -- '-l%s ' $BVNC_WINLIBS)
else
  "${CC:-clang}" -std=gnu11 -O2 -Wall -Wextra -Wno-missing-field-initializers -D_GNU_SOURCE tools/av1-check/linux.c build/native/libbvnative.a -o "$out/av1-check" -lm -ldl -lpthread
fi
ls -l "$out"
