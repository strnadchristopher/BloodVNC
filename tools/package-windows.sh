#!/usr/bin/env bash
# Packs build/bin/*.exe as dist/BloodVNC-vVERSION-windows-x64.zip. Run tools/build-windows.sh first, and sign in between
# if there is a certificate (tools/sign-windows.ps1). Usage: VERSION=x.y.z tools/package-windows.sh
set -euo pipefail
cd "$(dirname "$0")/.."
name=BloodVNC-v${VERSION:?set VERSION}-windows-x64
blood=${BLOOD_HOME:-$HOME/.local/blood-0.0.25}
rm -rf "dist/$name" "dist/$name.zip"; mkdir -p "dist/$name/licenses"
cp build/bin/bloodvnc.exe build/bin/bloodvnc-window.exe LICENSE "dist/$name/"
cp "$blood/LICENSE" "dist/$name/licenses/Blood.txt"
cp "$(find "$blood" -iname '*third*party*.md' | sort | sed -n 1p)" "dist/$name/licenses/Blood-third-party.md"
cp "$blood/UNICODE-LICENSE.txt" "dist/$name/licenses/Unicode.txt" # the notices above refer to it
tar xzOf "$HOME"/.cache/bloodvnc-deps/libsodium-*.tar.gz --wildcards 'libsodium-*/LICENSE' > "dist/$name/licenses/libsodium.txt"
cp third_party/Inter-OFL.txt "dist/$name/licenses/Inter.txt" # the lettering in the viewer's bar
for f in "dist/$name/licenses"/*; do [ -s "$f" ] || { echo "empty: $f"; exit 1; }; done
(cd dist && python3 -m zipfile -c "$name.zip" "$name" && sha256sum "$name.zip")
