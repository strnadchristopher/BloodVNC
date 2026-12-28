#!/bin/bash
# Fetches libsodium, checks it against a pinned hash and puts a static library in src/core/lib.
# usage: tools/deps.sh [windows]
set -euo pipefail
cd "$(dirname "$0")/.."
V=1.0.23
SRC_SHA=7a43b97568d3a6b6dbfe1ccef8f13a7a0a04d8ec06499c0353014d5bfe47adf4
WIN_SHA=99500269599821142ec2391ee5b455c3b2a376b22a8230a5ba7e0da5443e5669
URL=https://github.com/jedisct1/libsodium/releases/download/$V-RELEASE
C=${BLOODVNC_CACHE:-$HOME/.cache/bloodvnc-deps}
mkdir -p "$C" src/core/lib
check() { if command -v sha256sum >/dev/null; then sha256sum -c -; else shasum -a 256 -c -; fi; }
fetch() { [ -f "$C/$1" ] || curl -fsSL --max-time 300 -o "$C/$1" "$URL/$1"; echo "$2  $C/$1" | check; }
if [ "${1:-}" = windows ]; then
  fetch libsodium-$V-msvc.zip $WIN_SHA
  python3 -I - "$C/libsodium-$V-msvc.zip" src/core/lib/libsodium.lib <<'E'
import sys, zipfile
open(sys.argv[2], "wb").write(zipfile.ZipFile(sys.argv[1]).read("libsodium/x64/Release/v143/static/libsodium.lib"))
E
else
  fetch libsodium-$V.tar.gz $SRC_SHA
  P="$C/libsodium-$V-$(uname -s)-$(uname -m)"
  if [ ! -f "$P/lib/libsodium.a" ]; then
    T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
    tar xzf "$C/libsodium-$V.tar.gz" -C "$T"
    (cd "$T/libsodium-$V" && CC="${CC:-clang}" CFLAGS="-O2 -fPIC" ./configure --disable-shared --enable-static --prefix="$P" >/dev/null && make -j4 >/dev/null && make install >/dev/null)
  fi
  cp "$P/lib/libsodium.a" src/core/lib/
fi
