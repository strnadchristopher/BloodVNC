#!/usr/bin/env bash
# Cross-builds build/native/bvnative.lib for 64-bit Windows from Linux or macOS.
# Needs Clang 19+, lld and a Windows SDK laid out by xwin (https://github.com/Jake-Shadle/xwin):
#   xwin --accept-license splat --output DIR      then      BVNC_WINSDK=DIR
set -euo pipefail
cd "$(dirname "$0")/../.."
here=native/windows
. "$here/env.sh"
out=build/native
obj=build/obj/windows
mkdir -p "$out" "$obj"
flags=(--target=x86_64-pc-windows-msvc -std=c++20 -O2 -fno-exceptions -fno-rtti -fno-threadsafe-statics
  -fms-runtime-lib=static -D_WIN32_WINNT=0x0A00 -DWINVER=0x0A00 -D_CRT_SECURE_NO_WARNINGS
  -Wall -Wextra -Wno-missing-field-initializers -Wno-unused-parameter -Wno-cast-function-type-mismatch -Wno-language-extension-token)
objs=()
for f in "$here"/*.cpp; do
  o="$obj/$(basename "${f%.cpp}").obj"
  "$BVNC_CLANG" "${flags[@]}" -c "$f" -o "$o" &
  objs+=("$o")
done
for f in native/common/*.c; do # shared by every platform
  [ -f "$f" ] || continue
  o="$obj/common-$(basename "${f%.c}").obj"
  "$BVNC_CLANG" --target=x86_64-pc-windows-msvc -O2 -fms-runtime-lib=static -c "$f" -o "$o" &
  objs+=("$o")
done
for _ in "${objs[@]}"; do wait -n; done
rm -f "$out/bvnative.lib"
"$BVNC_LLVM_LIB" /nologo "/out:$out/bvnative.lib" "${objs[@]}"
if [ "${1:-}" = test ]; then
  mkdir -p build/bin
  for t in viewtest hosttest cliptest captest av1test servicetest; do
    "$BVNC_CLANG" "${flags[@]}" -fuse-ld=lld "$here/test/$t.cpp" "$out/bvnative.lib" -o "build/bin/$t.exe" \
      -Wl,/DEBUG:NONE $(printf -- '-l%s ' $BVNC_WINLIBS)
  done
fi
echo "ok: $out/bvnative.lib"
