#!/bin/bash
# Build tests/pi/gpu_cost.c against the libraries of a MALUM_GRAPHICS_DIAGNOSTICS=1 plug-in build.
set -euo pipefail
root="$(cd "$(dirname "$0")/../.." && pwd)"
out="$root/build/graphics/out"
mkdir -p "$root/build/tests"
ROOT="$root/drivers/v3d71/metal"
OUT="$out"
SDK="$(xcrun --sdk macosx --show-sdk-path)"
source "$ROOT/flags.sh"
read -ra libs < "$out/mesa.libs"
xcrun clang $CFLAGS -Wl,-dead_strip "$root/tests/pi/gpu_cost.c" -o "$root/build/tests/gpu_cost" \
    "$out/lib/libmfv3d.a" "$out/lib/libmalum_mesa.a" "${libs[@]}" -framework IOKit
codesign -f -s - "$root/build/tests/gpu_cost"
