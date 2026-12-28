#!/bin/sh
# Builds and runs the macOS native tests against build/native/libbvnative.a.
set -eu
cd "$(dirname "$0")/../../.."
xcrun clang -O2 -std=gnu23 -fobjc-arc -mmacosx-version-min=15.0 -Wall native/macos/tests/roundtrip.m build/native/libbvnative.a -o build/native/roundtrip \
    -framework AppKit -framework Carbon -framework CoreMedia -framework CoreVideo -framework IOKit -framework IOSurface -framework Metal \
    -framework QuartzCore -framework ScreenCaptureKit -framework ServiceManagement -framework VideoToolbox
exec build/native/roundtrip
