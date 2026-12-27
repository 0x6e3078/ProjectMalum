#!/bin/bash
# Build the user-space VideoCore VII renderer and AIR compiler.
set -euo pipefail
PROJECT="$(cd "$(dirname "$0")/.." && pwd)"
ROOT="$PROJECT/malum-metal"
OUT="$PROJECT/build/graphics/out"
SDK="$(xcrun --sdk macosx --show-sdk-path)"
CC="$(xcrun -f clang)"
CXX="$(xcrun -f clang++)"
AR="$(xcrun -f ar)"
source "$ROOT/flags.sh"

mkdir -p "$OUT/obj" "$OUT/lib" "$OUT/bin" "$OUT/generated"
# Mesa's NIR builders use C compound literals and C99 designators.
read -ra libs < "$OUT/mesa.libs"
"$CXX" ${CFLAGS/-std=c11/-std=c++20} -Wno-c++11-narrowing -Wno-c99-designator \
    "$ROOT/shaders/compile.cpp" -o "$OUT/bin/compile-fixed" \
    "$OUT/lib/libmalum_mesa.a" "${libs[@]}"
python3 -B "$ROOT/shaders/link.py" "$OUT/bin/compile-fixed" "$OUT/generated/malum_programs.h"

OBJS=()
for f in mfv3d_device mfv3d_offline mfv3d_shader mfv3d_job mfv3d_iokit mfws; do
  dir=v3d
  if [[ "$f" == mfws ]]; then dir=compositor; fi
  "$CC" $CFLAGS -c "$ROOT/$dir/$f.c" -o "$OUT/obj/$f.o"
  OBJS+=("$OUT/obj/$f.o")
done
rm -f "$OUT/lib/libmfv3d.a"
"$AR" rcs "$OUT/lib/libmfv3d.a" "${OBJS[@]}"

LLVM_CONFIG="${LLVM_CONFIG:-/opt/homebrew/opt/llvm/bin/llvm-config}"
AIR="$PROJECT/malum-air2v3d/runtime"
LLVM_INC="$("$LLVM_CONFIG" --includedir)"
"$CC" $CFLAGS -I"$LLVM_INC" -c "$AIR/air2nir.c" -o "$OUT/obj/air2nir.o"
"$CC" $CFLAGS -I"$LLVM_INC" -c "$AIR/air_bc.c" -o "$OUT/obj/air_bc.o"
"$CC" $CFLAGS -I"$LLVM_INC" -c "$AIR/air_math.c" -o "$OUT/obj/air_math.o"
# stitchable-function reflection from AIR (what Metal asks the device compiler for)
"$CC" $CFLAGS -I"$LLVM_INC" -c "$AIR/air_stitch.c" -o "$OUT/obj/air_stitch.o"
# the inputs of a pipeline's functions, for Metal's pipeline reflection
"$CC" $CFLAGS -I"$LLVM_INC" -c "$AIR/air_reflect.c" -o "$OUT/obj/air_reflect.o"
# The clean-up pass pipeline, linked pass by pass (no PassBuilder). Same
# flags LLVM itself was built with: C++17, no RTTI, no exceptions.
"$CXX" -arch arm64 -mcpu=cortex-a76 -mmacosx-version-min=15.0 -isysroot "$SDK" -O2 -g -std=c++17 -fno-rtti -fno-exceptions \
  -DNDEBUG -I"$LLVM_INC" -c "$AIR/air2nir_passes.cpp" -o "$OUT/obj/air2nir_passes.o"
# Metal compute pipelines from AIR (the Metal plug-in links libair2nir.a)
"$CC" $CFLAGS -c "$AIR/mfcs.c" -o "$OUT/obj/mfcs.o"
rm -f "$OUT/lib/libair2nir.a"
"$AR" rcs "$OUT/lib/libair2nir.a" "$OUT/obj/air2nir.o" "$OUT/obj/air_bc.o" "$OUT/obj/air_math.o" "$OUT/obj/air2nir_passes.o" "$OUT/obj/mfcs.o" \
  "$OUT/obj/air_stitch.o" "$OUT/obj/air_reflect.o"
"$CC" $CFLAGS -c "$AIR/mfcs_zstd_stubs.c" -o "$OUT/obj/mfcs_zstd_stubs.o"
LLVM_STATIC="$("$LLVM_CONFIG" --link-static --libs core bitreader ipo instcombine scalaropts transformutils analysis target)"
echo "$LLVM_STATIC" > "$OUT/llvm-static.libs"
