#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")/../.."
out=build/graphics/out
mkdir -p build/tests/fixed
xcrun clang -arch arm64 -std=c11 -O2 -Wall -Werror \
    -I"$out/generated" -Imalum-metal -Imalum-metal/freestanding \
    -Ibuild/graphics/mesa/src -I"$out/mesa-build/src/broadcom/cle" \
    tests/pi/fixed.c -framework IOKit -framework CoreFoundation -o build/tests/fixed/probe
