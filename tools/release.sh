#!/usr/bin/env bash
# Builds every download of one commit from a clean export, with the FFmpeg source and SHA256SUMS. Publishes nothing.
# usage: tools/release.sh COMMIT DIR        needs what docs/BUILDING.md lists
set -euo pipefail
cd "$(dirname "$0")/.."
commit=$(git rev-parse --verify "${1:?usage: tools/release.sh COMMIT DIR}^{commit}"); out=$(realpath -m "${2:?usage: tools/release.sh COMMIT DIR}")
[ ! -e "$out" ] || { echo "$out already exists" >&2; exit 1; }
work=$(mktemp -d); trap 'rm -rf "$work"' EXIT
for d in linux windows; do mkdir "$work/$d"; git archive "$commit" | tar x -C "$work/$d"; done
export BV_CACHE=${BV_CACHE:-$HOME/.cache/bloodvnc-release22}
(cd "$work/linux" && native/linux/pkg/package.sh)
(cd "$work/windows" && "${BLOOD_HOME:-$HOME/.local/blood-0.0.25}/blood" pkg fetch && tools/build-windows.sh && tools/package-windows.sh)
version=$("$work/linux/tools/version.sh")
mkdir -p "$out"
cp "$work"/linux/build/dist/bloodvnc*"$version"*.{tar.gz,deb,pkg.tar.zst} "$work/windows/dist/BloodVNC-v$version-windows-x64.zip" "$out/"
# The LGPL asks for the source of the FFmpeg inside the Linux programs. The build has already checked this archive's hash.
ffmpeg=$(sed -n 's/^FFMPEG=\([^ ]*\).*/\1/p' "$work/linux/native/linux/codec/build-deps.sh")
grep ' ffmpeg.tar.xz$' "$work/linux/native/linux/codec/deps.sha256" | (cd "$BV_CACHE/deps/src" && sha256sum -c --quiet)
cp "$BV_CACHE/deps/src/ffmpeg.tar.xz" "$out/ffmpeg-$ffmpeg.tar.xz"
cd "$out"; chmod 644 ./*; sha256sum -- * > "$work/sums"; cp "$work/sums" SHA256SUMS
echo "$version from $commit"; cat SHA256SUMS
