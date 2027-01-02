#!/bin/sh
# Builds and runs macOS native tests against build/native/libbvnative.a.
#   run.sh            roundtrip only, no window
#   run.sh live capture   named tests; these open a window for a few seconds without taking focus
#   run.sh locks      Caps Lock and held modifiers; shows nothing and touches no real key
set -eu
cd "$(dirname "$0")/../../.."
for t in "${@:-roundtrip}"; do
    xcrun clang -O2 -std=gnu23 -fobjc-arc -mmacosx-version-min=15.0 -Wall "native/macos/tests/$t.m" build/native/libbvnative.a -o "build/native/$t" \
        -framework AppKit -framework Carbon -framework CoreMedia -framework CoreVideo -framework IOKit -framework IOSurface -framework Metal \
        -framework QuartzCore -framework ScreenCaptureKit -framework ServiceManagement -framework VideoToolbox
    "build/native/$t"
done
