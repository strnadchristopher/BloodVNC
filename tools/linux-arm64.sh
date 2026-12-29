#!/usr/bin/env bash
# Builds one commit's Linux arm64 .deb and tar.gz on an arm64 Linux machine and puts them in DIR.
# usage: BV_ARM64=COMMAND tools/linux-arm64.sh COMMIT DIR
# BV_ARM64 runs a shell command there and passes stdin and stdout through, for example "ssh my-pi". That machine needs
# Docker and Blood 0.0.25 for Linux arm64 in ~/.local/blood-0.0.25.
set -euo pipefail
cd "$(dirname "$0")/.."
commit=$(git rev-parse --verify "${1:?usage: tools/linux-arm64.sh COMMIT DIR}^{commit}"); out=${2:?usage: tools/linux-arm64.sh COMMIT DIR}
: "${BV_ARM64:?set BV_ARM64 to a command that reaches an arm64 Linux machine, see docs/BUILDING.md}"
mkdir -p "$out"
# shellcheck disable=SC2086 # a command with its arguments
git archive "$commit" | $BV_ARM64 'set -e; [ "$(uname -m)" = aarch64 ] || { echo "not an arm64 machine" >&2; exit 1; }
d=$(mktemp -d ~/bloodvnc-build.XXXXXX); trap "rm -rf $d" EXIT; cd "$d"; tar x; native/linux/pkg/package.sh >&2; cd build/dist; tar c *.tar.gz *.deb' | tar x -C "$out"
ls "$out"/*-linux-aarch64.tar.gz "$out"/*_arm64.deb
