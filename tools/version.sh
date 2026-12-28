#!/usr/bin/env bash
# Prints the one version number. It is kept in src/core/report.blood (what the program says) and in the two package files
# (what Windows shows), and stops if they differ, or if VERSION is set to something else.
set -euo pipefail
cd "$(dirname "$0")/.."
v=$(sed -n 's/^pub const VERSION: str = "\(.*\)"$/\1/p' src/core/report.blood)
[ -n "$v" ] || { echo "no version in src/core/report.blood" >&2; exit 1; }
for f in src/app/package.blood src/window/package.blood; do grep -q "^    version: \"$v\"$" "$f" || { echo "$f doesn't say $v" >&2; exit 1; }; done
[ "${VERSION:-$v}" = "$v" ] || { echo "VERSION is $VERSION but the program says $v" >&2; exit 1; }
echo "$v"
