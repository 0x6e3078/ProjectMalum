#!/bin/bash
# Exercise the V3D command encoder and compositor without a Pi.
set -euo pipefail
root="$(cd "$(dirname "$0")/.." && pwd)"
out="$root/build/graphics/out"
tests="$root/build/tests/graphics"
mkdir -p "$tests/out/test"
cd "$tests"
python3 -B "$root/tests/graphics/test_shaders.py"
for name in probe packets geometry texture_access transfer mirror_range integral vblur_window display damage draw pixels blend fragment_inputs image_inputs blit layers resources raster arguments desktop diagnostics; do
    xcrun clang -std=c11 -O2 -Wall -Werror -fsanitize=undefined,address \
        -I"$out/generated" -I"$root/drivers/v3d71/metal" -I"$root/drivers/v3d71/metal/freestanding" \
        -I"$out/../mesa/src" -I"$out/mesa-build/src/broadcom/cle" "$root/tests/graphics/test_$name.c" -o "$name"
    "./$name"
done
./diagnostics disabled
xcrun clang -std=c11 -O2 -Wall -Werror -DMALUM_GRAPHICS_DIAGNOSTICS=0 -I"$root/drivers/v3d71/metal" \
    "$root/tests/graphics/test_diagnostics.c" -o diagnostics_release
./diagnostics_release
xcrun clang -fno-objc-arc -O1 -Wall -Werror -fsanitize=undefined,address -I"$root/drivers/v3d71/metal" \
    "$root/tests/graphics/test_handlers.m" -framework Foundation -o handlers
./handlers
xcrun clang -std=c11 -O2 -Wall -Werror -fno-builtin -fsanitize=undefined,address \
    "$root/tests/graphics/test_scanout.c" -o scanout
./scanout
python3 -B - <<'PYTEST'
from pathlib import Path
expected = b"P6\n1920 2\n255\n" + bytes(1920 * 2 * 3 - 3) + bytes([1, 2, 3])
if Path("out/test/wide.ppm").read_bytes() != expected:
    raise SystemExit("Incorrect RGB conversion, stride or width")
PYTEST
ROOT="$root/drivers/v3d71/metal"
OUT="$out"
SDK="$(xcrun --sdk macosx --show-sdk-path)"
source "$ROOT/flags.sh"
read -ra libs < "$out/mesa.libs"
# Compile the command dumper only for the offline tests. Mesa's decoder
# references both packet revisions even on a V3D 7.1 device.
mesa="$out/../mesa/src/broadcom"
decoder=(-include "$root/tests/graphics/clif_output.h" -DWITH_LIBEXPAT)
xcrun clang $CFLAGS "${decoder[@]}" -c "$mesa/cle/v3d_decoder.c" -o decoder.o
xcrun clang $CFLAGS "${decoder[@]}" -c "$mesa/clif/clif_dump.c" -o clif.o
for version in 42 71; do
    xcrun clang $CFLAGS -UV3D_VERSION -DV3D_VERSION="$version" "${decoder[@]}" \
        -c "$mesa/clif/v3dx_dump.c" -o "dump$version.o"
done
xcrun clang $CFLAGS -I"$root/tests/graphics" -c "$root/tests/graphics/command_decoder.c" -o validation.o
xcrun ar rcs libdiagnostics.a validation.o decoder.o clif.o dump42.o dump71.o

# Exercise internal pass and cache operations with an offline GPU.
for name in mip_cache depth_stencil async_pass; do
    xcrun clang $CFLAGS -Wl,-dead_strip -fsanitize=address,undefined -fno-sanitize-recover=all \
        "$root/tests/graphics/test_$name.c" -o "$name" "$out/lib/libair2nir.a" \
        "$out/lib/libmfv3d.a" libdiagnostics.a "$out/lib/libmalum_mesa.a" "${libs[@]}" -framework IOKit
    "./$name"
done

# A full kernel queue, with a user client that answers from this process.
xcrun clang $CFLAGS -Wl,-dead_strip -fsanitize=address,undefined -fno-sanitize-recover=all \
    "$root/tests/graphics/test_queue.c" -o queue "$out/lib/libmfv3d.a" libdiagnostics.a \
    "$out/lib/libmalum_mesa.a" "${libs[@]}" -framework IOKit
./queue

# The passes held for the compositor's job, from several threads.
xcrun clang $CFLAGS -Wl,-dead_strip -fsanitize=thread "$root/tests/graphics/test_async_pass.c" -o async_pass_threads \
    "$out/lib/libair2nir.a" "$out/lib/libmfv3d.a" libdiagnostics.a "$out/lib/libmalum_mesa.a" "${libs[@]}" \
    -framework IOKit
./async_pass_threads threads

# Test the translator's private comparison builder against the V3D optimizer.
llvm_config="${LLVM_CONFIG:-/opt/homebrew/opt/llvm/bin/llvm-config}"
llvm_inc="$("$llvm_config" --includedir)"
xcrun clang $CFLAGS -I"$llvm_inc" -Wl,-dead_strip "$root/tests/graphics/test_unordered.c" \
    -o unordered "$out/lib/libmalum_mesa.a" "${libs[@]}" -framework IOKit
./unordered

# Assemble a synthetic AIR module with the same LLVM used by the driver.
"$("$llvm_config" --bindir)/llvm-as" "$root/tests/graphics/air-unit/clip.ll" -o clip.bc
read -ra llvm_libs < "$out/llvm-static.libs"
# This host-only executable links the local LLVM archives.
xcrun clang $CFLAGS -mmacosx-version-min="$(sw_vers -productVersion)" -Wl,-dead_strip "$root/tests/graphics/test_clip.c" -o clip \
    "$out/lib/libair2nir.a" "$out/lib/libmfv3d.a" libdiagnostics.a "$out/lib/libmalum_mesa.a" \
    "$out/obj/mfcs_zstd_stubs.o" -L"$("$llvm_config" --libdir)" "${llvm_libs[@]}" "${libs[@]}" -framework IOKit
./clip
"$("$llvm_config" --bindir)/llvm-as" "$root/tests/graphics/air-unit/values_between.ll" -o values_between.bc
xcrun clang $CFLAGS -mmacosx-version-min="$(sw_vers -productVersion)" -Wl,-dead_strip \
    "$root/tests/graphics/test_values_between.c" -o values_between "$out/lib/libair2nir.a" "$out/lib/libmfv3d.a" \
    libdiagnostics.a "$out/lib/libmalum_mesa.a" "$out/obj/mfcs_zstd_stubs.o" -L"$("$llvm_config" --libdir)" \
    "${llvm_libs[@]}" "${libs[@]}" -framework IOKit
./values_between
"$("$llvm_config" --bindir)/llvm-as" "$root/tests/graphics/air-unit/varyings.ll" -o varyings.bc
xcrun clang $CFLAGS -mmacosx-version-min="$(sw_vers -productVersion)" -Wl,-dead_strip \
    "$root/tests/graphics/test_varyings.c" -o varyings "$out/lib/libair2nir.a" "$out/lib/libmfv3d.a" \
    libdiagnostics.a "$out/lib/libmalum_mesa.a" "$out/obj/mfcs_zstd_stubs.o" -L"$("$llvm_config" --libdir)" \
    "${llvm_libs[@]}" "${libs[@]}" -framework IOKit
./varyings
"$("$llvm_config" --bindir)/llvm-as" "$root/tests/graphics/air-unit/config.ll" -o config.bc
xcrun clang $CFLAGS -mmacosx-version-min="$(sw_vers -productVersion)" -Wl,-dead_strip \
    "$root/tests/graphics/test_config.c" -o config "$out/lib/libair2nir.a" "$out/lib/libmfv3d.a" \
    libdiagnostics.a "$out/lib/libmalum_mesa.a" "$out/obj/mfcs_zstd_stubs.o" -L"$("$llvm_config" --libdir)" \
    "${llvm_libs[@]}" "${libs[@]}" -framework IOKit
./config
"$("$llvm_config" --bindir)/llvm-as" "$root/tests/graphics/air-unit/indirect.ll" -o indirect.bc
xcrun clang $CFLAGS -mmacosx-version-min="$(sw_vers -productVersion)" -Wl,-dead_strip \
    "$root/tests/graphics/test_indirect.c" -o indirect "$out/lib/libair2nir.a" "$out/lib/libmfv3d.a" \
    libdiagnostics.a "$out/lib/libmalum_mesa.a" "$out/obj/mfcs_zstd_stubs.o" -L"$("$llvm_config" --libdir)" \
    "${llvm_libs[@]}" "${libs[@]}" -framework IOKit
./indirect
# the same shaders, for draws to count
xcrun clang $CFLAGS -mmacosx-version-min="$(sw_vers -productVersion)" -Wl,-dead_strip \
    "$root/tests/graphics/test_occlusion.c" -o occlusion "$out/lib/libair2nir.a" "$out/lib/libmfv3d.a" \
    libdiagnostics.a "$out/lib/libmalum_mesa.a" "$out/obj/mfcs_zstd_stubs.o" -L"$("$llvm_config" --libdir)" \
    "${llvm_libs[@]}" "${libs[@]}" -framework IOKit
./occlusion
# and the first vertex of a primitive for its flat values
xcrun clang $CFLAGS -mmacosx-version-min="$(sw_vers -productVersion)" -Wl,-dead_strip \
    "$root/tests/graphics/test_provoking.c" -o provoking "$out/lib/libair2nir.a" "$out/lib/libmfv3d.a" \
    libdiagnostics.a "$out/lib/libmalum_mesa.a" "$out/obj/mfcs_zstd_stubs.o" -L"$("$llvm_config" --libdir)" \
    "${llvm_libs[@]}" "${libs[@]}" -framework IOKit
./provoking
"$("$llvm_config" --bindir)/llvm-as" "$root/tests/graphics/air-unit/targets.ll" -o targets.bc
xcrun clang $CFLAGS -mmacosx-version-min="$(sw_vers -productVersion)" -Wl,-dead_strip \
    "$root/tests/graphics/test_targets.c" -o targets "$out/lib/libair2nir.a" "$out/lib/libmfv3d.a" \
    libdiagnostics.a "$out/lib/libmalum_mesa.a" "$out/obj/mfcs_zstd_stubs.o" -L"$("$llvm_config" --libdir)" \
    "${llvm_libs[@]}" "${libs[@]}" -framework IOKit
./targets
"$("$llvm_config" --bindir)/llvm-as" "$root/tests/graphics/air-unit/mirror_bounds.ll" -o mirror_bounds.bc
xcrun clang $CFLAGS -mmacosx-version-min="$(sw_vers -productVersion)" -Wl,-dead_strip \
    "$root/tests/graphics/test_mirror_bounds.c" -o mirror_bounds "$out/lib/libair2nir.a" "$out/lib/libmfv3d.a" \
    libdiagnostics.a "$out/lib/libmalum_mesa.a" "$out/obj/mfcs_zstd_stubs.o" -L"$("$llvm_config" --libdir)" \
    "${llvm_libs[@]}" "${libs[@]}" -framework IOKit
./mirror_bounds
"$("$llvm_config" --bindir)/llvm-as" "$root/tests/graphics/air-unit/grid_size.ll" -o grid_size.bc
"$("$llvm_config" --bindir)/llvm-as" "$root/tests/graphics/air-unit/texture_fence.ll" -o texture_fence.bc
"$("$llvm_config" --bindir)/llvm-as" "$root/tests/graphics/air-unit/mix.ll" -o mix.bc
"$("$llvm_config" --bindir)/llvm-as" "$root/tests/graphics/air-unit/neighbours.ll" -o neighbours.bc
xcrun clang $CFLAGS -mmacosx-version-min="$(sw_vers -productVersion)" -Wl,-dead_strip \
    "$root/tests/graphics/test_kernel_values.c" -o kernel_values "$out/lib/libair2nir.a" "$out/lib/libmfv3d.a" \
    libdiagnostics.a "$out/lib/libmalum_mesa.a" "$out/obj/mfcs_zstd_stubs.o" -L"$("$llvm_config" --libdir)" \
    "${llvm_libs[@]}" "${libs[@]}" -framework IOKit
./kernel_values
for sanitizer in address,undefined thread; do
    xcrun clang $CFLAGS -mmacosx-version-min="$(sw_vers -productVersion)" -Wl,-dead_strip \
        -fsanitize="$sanitizer" -fno-sanitize-recover=all "$root/tests/graphics/test_slow_store.c" -o slow_store \
        "$out/lib/libair2nir.a" "$out/lib/libmfv3d.a" libdiagnostics.a "$out/lib/libmalum_mesa.a" \
        "$out/obj/mfcs_zstd_stubs.o" -L"$("$llvm_config" --libdir)" "${llvm_libs[@]}" "${libs[@]}" -framework IOKit
    ./slow_store
done
"$("$llvm_config" --bindir)/llvm-as" "$root/tests/graphics/air-unit/partial_groups.ll" -o partial_groups.bc
xcrun clang $CFLAGS -mmacosx-version-min="$(sw_vers -productVersion)" -Wl,-dead_strip \
    "$root/tests/graphics/test_partial_groups.c" -o partial_groups "$out/lib/libair2nir.a" "$out/lib/libmfv3d.a" \
    libdiagnostics.a "$out/lib/libmalum_mesa.a" "$out/obj/mfcs_zstd_stubs.o" -L"$("$llvm_config" --libdir)" \
    "${llvm_libs[@]}" "${libs[@]}" -framework IOKit
./partial_groups
"$("$llvm_config" --bindir)/llvm-as" "$root/tests/graphics/air-unit/fb_fetch.ll" -o fb_fetch.bc
xcrun clang $CFLAGS -mmacosx-version-min="$(sw_vers -productVersion)" -Wl,-dead_strip \
    "$root/tests/graphics/test_fb_fetch.c" -o fb_fetch "$out/lib/libair2nir.a" "$out/lib/libmfv3d.a" \
    libdiagnostics.a "$out/lib/libmalum_mesa.a" "$out/obj/mfcs_zstd_stubs.o" -L"$("$llvm_config" --libdir)" \
    "${llvm_libs[@]}" "${libs[@]}" -framework IOKit
./fb_fetch
"$("$llvm_config" --bindir)/llvm-as" "$root/tests/graphics/air-unit/self_read.ll" -o self_read.bc
xcrun clang $CFLAGS -mmacosx-version-min="$(sw_vers -productVersion)" -Wl,-dead_strip \
    "$root/tests/graphics/test_self_read.c" -o self_read "$out/lib/libair2nir.a" "$out/lib/libmfv3d.a" \
    libdiagnostics.a "$out/lib/libmalum_mesa.a" "$out/obj/mfcs_zstd_stubs.o" -L"$("$llvm_config" --libdir)" \
    "${llvm_libs[@]}" "${libs[@]}" -framework IOKit
./self_read

for name in register_intervals byte_dot large_shader v3d71_cl merge icon_mips hdr10 mfws; do
    xcrun clang $CFLAGS -fsanitize=address,undefined -fno-sanitize-recover=all "$root/tests/graphics/test_$name.c" -o "$name" \
        "$out/lib/libmfv3d.a" libdiagnostics.a "$out/lib/libmalum_mesa.a" "${libs[@]}" -framework IOKit
    if [[ "$name" == mfws ]]; then
        python3 -B - <<'REPLAY'
import subprocess
import tempfile
with tempfile.TemporaryDirectory(dir=".") as cache:
    for mode in ("--cold", "--warm"):
        subprocess.run(["./mfws", mode, cache], check=True)
REPLAY
    else
        "./$name"
    fi
done
