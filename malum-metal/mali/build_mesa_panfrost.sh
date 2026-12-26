#!/bin/bash
# Build Mesa 26.3.2 Panfrost/Valhall shader compiler (libpanfrost_compiler) for RK3588 Mali-G610.
# Writes exclusively to build/graphics/out-mali/ so Pi 5's build/graphics/out/ stays untouched.
set -euo pipefail
PROJECT="$(cd "$(dirname "$0")/../.." && pwd)"
ROOT="$PROJECT/build/graphics"
INPUTS="${MALUM_GRAPHICS_INPUTS:-$PROJECT/build/downloads}"
DEPS="$PROJECT/malum-metal/mesa"
MESA="$ROOT/mesa"
if [[ ! -f "$MESA/meson.build" ]]; then
    echo "Missing $MESA (run malum-metal/mesa/build.sh first to extract verified Mesa 26.3.2)" >&2
    exit 1
fi

OUT="$ROOT/out-mali"
BUILD="$OUT/mesa-build"
OUTLIB="$OUT/lib"
SDK="$(xcrun --sdk macosx --show-sdk-path)"
CC="$(xcrun -f clang)"
CXX="$(xcrun -f clang++)"
AR="$(xcrun -f ar)"
MESON="${MESON:-meson}"
export SDKROOT="$SDK"
export PYTHONPATH="$INPUTS/pydeps${PYTHONPATH:+:$PYTHONPATH}"

mkdir -p "$OUT" "$OUTLIB"
NATIVE="$OUT/macos-arm64.native"
cat > "$NATIVE" <<EOF
[binaries]
c = '$CC'
cpp = '$CXX'
objc = '$CC'
ar = '$AR'
pkg-config = '/usr/bin/false'
[built-in options]
c_args = ['-arch', 'arm64', '-mmacosx-version-min=15.0', '-isysroot', '$SDK', '-I$DEPS/compat/include']
cpp_args = ['-arch', 'arm64', '-mmacosx-version-min=15.0', '-isysroot', '$SDK', '-I$DEPS/compat/include']
c_link_args = ['-arch', 'arm64', '-mmacosx-version-min=15.0', '-isysroot', '$SDK']
cpp_link_args = ['-arch', 'arm64', '-mmacosx-version-min=15.0', '-isysroot', '$SDK']
objc_args = ['-arch', 'arm64', '-mmacosx-version-min=15.0', '-isysroot', '$SDK']
objc_link_args = ['-arch', 'arm64', '-mmacosx-version-min=15.0', '-isysroot', '$SDK']
EOF

if [ ! -f "$BUILD/build.ninja" ] || [ "${1:-}" = "--reconfigure" ]; then
  rm -rf "$BUILD"
  "$MESON" setup "$BUILD" "$MESA" --native-file "$NATIVE" --wrap-mode=nodownload \
    -Dbuildtype=debugoptimized -Db_ndebug=true \
    -Dvulkan-drivers=broadcom -Dgallium-drivers= -Dtools=panfrost -Dpanfrost-disassemble=false \
    -Dllvm=disabled -Dplatforms= \
    -Dglx=disabled -Degl=disabled -Dgbm=disabled -Dopengl=false -Dgles1=disabled -Dgles2=disabled \
    -Dvulkan-layers= -Dzstd=disabled -Dexpat=enabled -Dxmlconfig=disabled \
    -Dlibunwind=disabled -Dlmsensors=disabled -Dvalgrind=disabled -Dbuild-tests=false \
    -Dvideo-codecs= -Dperfetto=false
fi

TARGETS=(
  src/panfrost/compiler/libpanfrost_compiler.a
  src/panfrost/compiler/bifrost/libpanfrost_bifrost.a
  src/panfrost/compiler/midgard/libpanfrost_midgard.a
  src/panfrost/compiler/midgard/libpanfrost_midgard_disasm.a
  src/panfrost/model/libpanfrost_model_lib.a
  src/panfrost/shared/libpanfrost_shared.a
  src/compiler/nir/libnir.a
  src/compiler/libcompiler.a
  src/util/libmesa_util.a
  src/util/blake3/libblake3.a
  src/c11/impl/libmesa_util_c11.a
)
ninja -C "$BUILD" "${TARGETS[@]}"

COMBINED="$OUTLIB/libmalum_panfrost.a"
rm -f "$COMBINED"
TMP="$(mktemp -d "$OUT/.ar.XXXXXX")"
trap 'rm -rf "$TMP"' EXIT
i=0
for t in "${TARGETS[@]}"; do
  i=$((i+1)); d="$TMP/$i"; mkdir -p "$d"
  (cd "$d" && "$AR" x "$BUILD/$t")
  for o in "$d"/*.o; do
    [ -e "$o" ] && mv "$o" "$d/${i}_$(basename "$o")"
  done
done
find "$TMP" -name '*.o' -print0 | xargs -0 "$AR" rcs "$COMBINED"

# Panfrost-only archive (for linking alongside libmalum_mesa.a without duplicate NIR/util symbols)
PAN_ONLY="$OUTLIB/libpanfrost_only.a"
rm -f "$PAN_ONLY"
TMP_PAN="$(mktemp -d "$OUT/.arpan.XXXXXX")"
j=0
for t in \
  src/panfrost/compiler/libpanfrost_compiler.a \
  src/panfrost/compiler/bifrost/libpanfrost_bifrost.a \
  src/panfrost/compiler/midgard/libpanfrost_midgard.a \
  src/panfrost/compiler/midgard/libpanfrost_midgard_disasm.a \
  src/panfrost/model/libpanfrost_model_lib.a \
  src/panfrost/shared/libpanfrost_shared.a; do
  j=$((j+1)); d="$TMP_PAN/$j"; mkdir -p "$d"
  (cd "$d" && "$AR" x "$BUILD/$t")
  for o in "$d"/*.o; do
    [ -e "$o" ] && mv "$o" "$d/${j}_$(basename "$o")"
  done
done
find "$TMP_PAN" -name '*.o' -print0 | xargs -0 "$AR" rcs "$PAN_ONLY"
rm -rf "$TMP_PAN"

cat > "$OUT/panfrost.flags" <<EOF
-I$DEPS/compat/include -I$MESA/include -I$MESA/src -I$MESA/src/panfrost -I$MESA/src/panfrost/compiler
-I$MESA/src/panfrost/compiler/bifrost -I$MESA/src/panfrost/compiler/bifrost/valhall -I$MESA/src/panfrost/model
-I$MESA/src/compiler/nir -I$MESA/src/gallium/include
-I$BUILD/src -I$BUILD/src/panfrost -I$BUILD/src/panfrost/compiler -I$BUILD/src/panfrost/compiler/bifrost
-I$BUILD/src/panfrost/compiler/bifrost/valhall -I$BUILD/src/compiler -I$BUILD/src/compiler/nir
EOF
echo "-lexpat -lz -lc++" > "$OUT/panfrost.libs"
echo "OK: $COMBINED ($(du -h "$COMBINED" | cut -f1))"
