#!/bin/bash
# Compare runtime AIR lowering and reflection with the macOS compiler.
set -euo pipefail
project="$(cd "$(dirname "$0")/.." && pwd)"
ROOT="$project/drivers/v3d71/metal"
OUT="$project/build/graphics/out"
SDK="$(xcrun --sdk macosx --show-sdk-path)"
source "$ROOT/flags.sh"
llvm="${LLVM_CONFIG:-/opt/homebrew/opt/llvm/bin/llvm-config}"
fixtures="$project/tests/graphics"
mkdir -p "$project/build/tests/air"
cd "$project/build/tests/air"
read -ra libs < "$OUT/mesa.libs"
read -ra llvm_libs < "$OUT/llvm-static.libs"
for name in air2nir_fc air2nir_ptr air2nir_unit air_values air_stitch; do
    xcrun clang $CFLAGS -I"$("$llvm" --includedir)" -Wl,-dead_strip \
        "$fixtures/test_$name.c" "$OUT/lib/libair2nir.a" "$OUT/lib/libmfv3d.a" \
        "$OUT/lib/libmalum_mesa.a" "$OUT/obj/mfcs_zstd_stubs.o" \
        -L"$("$llvm" --libdir)" "${llvm_libs[@]}" "${libs[@]}" -framework IOKit -o "$name"
done

"$("$llvm" --bindir)/llvm-as" "$fixtures/air-unit/fc_null_fragment.ll" -o fc_null_fragment.bc
./air2nir_fc .
"$("$llvm" --bindir)/llvm-as" "$fixtures/air-unit/ptr_array.ll" -o ptr_array.bc
"$("$llvm" --bindir)/llvm-as" "$fixtures/air-unit/ptr_int.ll" -o ptr_int.bc
"$("$llvm" --bindir)/llvm-as" "$fixtures/air-unit/buffer_addrspace.ll" -o buffer_addrspace.bc
# One module with 70 kernels: more than fit the old 64-entry stage list.
{
    echo 'target triple = "air64_v29-apple-macosx27.2.0"'
    for i in $(seq 0 69); do echo "define void @k$i() {"$'\n'"  ret void"$'\n'"}"; done
    list='!0'
    for i in $(seq 1 69); do list="$list, !$i"; done
    echo "!air.kernel = !{$list}"
    for i in $(seq 0 69); do echo "!$i = !{ptr @k$i, !70, !70}"; done
    echo '!70 = !{}'
} > many_kernels.ll
"$("$llvm" --bindir)/llvm-as" many_kernels.ll -o many_kernels.bc
./air2nir_ptr .
# Cases from darwin-pi5. A draw's vertex and fragment functions are linked into one module, as
# darwin-pi5 packs them into one library.
unit="$fixtures/air-unit"
for name in int64 dp5_as_kernel dp5_as_threadgroup dp5_as_argbuf_constant dp5_image_write dp5_rt2uint texture_fence; do
    "$("$llvm" --bindir)/llvm-as" "$unit/$name.ll" -o "$name.bc"
done
"$("$llvm" --bindir)/llvm-link" "$unit/dp5_as_vertex.ll" "$unit/dp5_as_fragment.ll" -o dp5_as_pair.bc
for frag in caploop3x3 caploopbuf; do
    "$("$llvm" --bindir)/llvm-link" "$unit/dp5_caploop_vs.ll" "$unit/dp5_$frag.ll" -o "dp5_${frag}_pair.bc"
done
# Pointers chosen among thread arrays by a select or phi.
"$("$llvm" --bindir)/llvm-as" "$unit/alloca_select.ll" -o alloca_select.bc
"$("$llvm" --bindir)/llvm-as" "$unit/shuffle.ll" -o shuffle.bc
"$("$llvm" --bindir)/llvm-as" "$unit/thread_memory.ll" -o thread_memory.bc
"$("$llvm" --bindir)/llvm-as" "$unit/buffer_alignment.ll" -o buffer_alignment.bc
./air2nir_unit .
# The values some intrinsics give, evaluated by NIR's constant folding.
"$("$llvm" --bindir)/llvm-as" "$unit/values.ll" -o values.bc
"$("$llvm" --bindir)/llvm-as" "$unit/odd_vectors.ll" -o odd_vectors.bc
for name in varyings fc_float safe_math short_layout draw_ids; do
    "$("$llvm" --bindir)/llvm-as" "$unit/$name.ll" -o "$name.bc"
done
./air_values .
xcrun clang -fobjc-arc -framework Foundation -framework Metal -framework CoreImage \
    "$fixtures/air_stitch/stitch_oracle.m" -o stitch_oracle
python3 -B - "$fixtures"/air_stitch/*.metal <<'PY'
import subprocess
import sys
import tempfile

with tempfile.TemporaryDirectory(dir=".") as output:
    subprocess.run(["./stitch_oracle", output, *sys.argv[1:]], check=True)
    subprocess.run(["./air_stitch", output], check=True)
PY

# Compare the Metal sources embedded for V3D with the system blit encoders.
for check in fill copy ycbcr; do
    xcrun clang -O2 -fobjc-arc -framework Metal -framework Foundation -framework IOSurface \
        -Wno-four-char-constants "-I$project/drivers/v3d71/metal" \
        "$fixtures/mfcs/${check}_check.m" -o "${check}_check"
done
./fill_check "$project/drivers/v3d71/air2v3d/runtime/mfcs_fill_buffer.metal"
./copy_check "$project/drivers/v3d71/air2v3d/runtime/mfcs_copy_bytes.metal"
./ycbcr_check "$project/drivers/v3d71/air2v3d/runtime/mfcs_ycbcr.metal"
