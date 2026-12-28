#!/bin/bash
# A native library that needs no display, for tests: moving fake frames, and a viewer that counts them.
set -euo pipefail
cd "$(dirname "$0")/../.."
mkdir -p build/native
${CC:-clang} -std=c11 -O2 -Wall -Wextra -Wno-unused-parameter -D_GNU_SOURCE -Inative/include -c native/stub/stub.c -o build/native/stub.o
${CC:-clang} -std=c11 -O2 -Wall -D_GNU_SOURCE -c native/common/runtime.c -o build/native/runtime.o
rm -f build/native/libbvnative.a
ar rcs build/native/libbvnative.a build/native/stub.o build/native/runtime.o
