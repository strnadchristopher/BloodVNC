#!/bin/sh
# Builds build/native/libbvnative.a. Needs the Xcode Command Line Tools.
# -fmodules records the frameworks in the archive, so whatever links it needs no list of them.
set -eu
cd "$(dirname "$0")/../.."
out=build/native
mkdir -p "$out/obj"
sdk=$(xcrun --show-sdk-path)
objs=
for f in bv_common bv_codec bv_view bv_host bv_shell; do
    xcrun clang -c -O2 -g0 -std=gnu23 -fmodules -fobjc-arc -fvisibility=hidden -arch arm64 -mmacosx-version-min=15.0 -isysroot "$sdk" \
        -Wall -Wextra -Wno-unused-parameter -ffile-prefix-map="$PWD"=. "native/macos/$f.m" -o "$out/obj/$f.o"
    objs="$objs $out/obj/$f.o"
done
xcrun clang -c -O2 -arch arm64 -mmacosx-version-min=15.0 -isysroot "$sdk" native/common/runtime.c -o "$out/obj/runtime.o"
objs="$objs $out/obj/runtime.o"
rm -f "$out/libbvnative.a"
# shellcheck disable=SC2086
xcrun libtool -static -o "$out/libbvnative.a" $objs
echo "$out/libbvnative.a"
