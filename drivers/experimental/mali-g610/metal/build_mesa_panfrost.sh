#!/bin/bash
# SPDX-License-Identifier: MIT
# Native macOS arm64 build of Mesa 26.3.2 Gallium Panfrost (Panthor CSF kmod) for RK3588 Mali-G610.
# Writes only to build/graphics/out-mali/: the Raspberry Pi's Mesa has other patches and stays as it is.
set -euo pipefail

PROJECT="$(cd "$(dirname "$0")/../../../.." && pwd)"
ROOT="$PROJECT/build/graphics"
INPUTS="${MALUM_GRAPHICS_INPUTS:-$PROJECT/build/downloads}"
ARCHIVE="$INPUTS/mesa-26.3.2.tar.xz"
OUT="$ROOT/out-mali"
MESA="$OUT/mesa-src"
BUILD="$OUT/mesa-build"
OUTLIB="$OUT/lib"
DRM_INC="$PROJECT/drivers/experimental/mali-g610/metal/drm/include"
PATCH_DIR="$PROJECT/drivers/experimental/mali-g610/metal/mesa-patches"

SDK="$(xcrun --sdk macosx --show-sdk-path)"
CC="$(xcrun -f clang)"
CXX="$(xcrun -f clang++)"
AR="$(xcrun -f ar)"
MESON="${MESON:-meson}"
JOBS="${MALUM_BUILD_JOBS:-4}"
export SDKROOT="$SDK"
export PYTHONPATH="$INPUTS/pydeps${PYTHONPATH:+:$PYTHONPATH}"

mkdir -p "$OUT" "$OUTLIB"

# Pin the same release as the V3D build without sharing a patched source directory.
BASE_REV="$(shasum -a 256 "$ARCHIVE" | cut -d' ' -f1)"
if [[ "$BASE_REV" != a517285df253e605b5f5cb3ed600c2b2d44540e32ce46aa118d244bec89b103d ]]; then
    echo "Unexpected Mesa 26.3.2 archive" >&2
    exit 1
fi
PATCHES=(
  "$PATCH_DIR/0001-panfrost-macos-build.patch"
  "$PATCH_DIR/0002-panfrost-iosurface-import.patch"
  "$PATCH_DIR/0003-panfrost-valhall-macos-fixes.patch"
  "$PATCH_DIR/0004-panfrost-request-compute-for-xfb-only.patch"
  "$PATCH_DIR/0005-panfrost-import-linear-mip-chains.patch"
  "$PATCH_DIR/0006-panfrost-no-trace-jobs-when-off.patch"
  "$PATCH_DIR/0008-panfrost-keep-nir-packed.patch"
  "$PATCH_DIR/0009-panfrost-shader-states-from-any-thread.patch"
)
PATCH_REV="$( (echo "$BASE_REV"; cat "${PATCHES[@]}") | shasum -a 256 | cut -d' ' -f1 )"

if [[ ! -f "$MESA/.mali-revision" || "$(cat "$MESA/.mali-revision")" != "$PATCH_REV" ]]; then
    rm -rf "$MESA" "$BUILD"
    tmp="$(mktemp -d "$OUT/.mesa-src.XXXXXX")"
    trap 'rm -rf "$tmp"' EXIT
    tar -xf "$ARCHIVE" -C "$tmp" --strip-components 1
    for p in "${PATCHES[@]}"; do
        (cd "$tmp" && git apply --whitespace=nowarn -p1 < "$p")
    done
    echo "$PATCH_REV" > "$tmp/.mali-revision"
    mv "$tmp" "$MESA"
    trap - EXIT
fi

# Meson needs the libdrm API level targeted by the in-tree subset. The host link
# supplies the implementation. Take the zlib version from the selected SDK.
ZLIB_VERSION=$(awk '/^#define ZLIB_VERSION / {gsub(/"/, "", $3); print $3}' "$SDK/usr/include/zlib.h")
test -n "$ZLIB_VERSION"
PKG_SHIM="$OUT/panfrost-pkg-config.sh"
cat > "$PKG_SHIM" <<EOF
#!/bin/bash
set -euo pipefail
mode=""
pkg=""
for arg in "\$@"; do
  case "\$arg" in
    --version) echo "0.29.2"; exit 0 ;;
    --modversion) mode="modversion" ;;
    --cflags|--cflags-only-I|--cflags-only-other) mode="cflags" ;;
    --libs|--libs-only-l|--libs-only-L|--libs-only-other) mode="libs" ;;
    --exists|--atleast-version=*|--exact-version=*|--max-version=*|--validate|--static|--short-errors|--print-errors|--silence-errors) ;;
    --variable=*) exit 1 ;;
    -*) ;;
    *)
      if [[ -z "\$pkg" ]]; then pkg="\$arg"; fi
      ;;
  esac
done
case "\$pkg" in
  libdrm)
    case "\$mode" in
      modversion) echo "2.4.131" ;;
      cflags) echo "-I$DRM_INC -I$MESA/include -I$MESA/src/util" ;;
      libs) echo "" ;;
    esac
    exit 0
    ;;
  zlib)
    case "\$mode" in
      modversion) echo "$ZLIB_VERSION" ;;
      cflags) echo "" ;;
      libs) echo "-lz" ;;
    esac
    exit 0
    ;;
  *)
    exit 1
    ;;
esac
EOF
chmod +x "$PKG_SHIM"

NATIVE="$OUT/macos-arm64.native"
cat > "$NATIVE" <<EOF
[binaries]
c = '$CC'
cpp = '$CXX'
objc = '$CC'
ar = '$AR'
pkg-config = '$PKG_SHIM'
mesa_clc = '$PROJECT/drivers/experimental/mali-g610/metal/mesa_clc_llvm.py'
[built-in options]
c_args = ['-arch', 'arm64', '-mcpu=cortex-a76', '-mmacosx-version-min=15.0', '-isysroot', '$SDK', '-I$DRM_INC']
cpp_args = ['-arch', 'arm64', '-mcpu=cortex-a76', '-mmacosx-version-min=15.0', '-isysroot', '$SDK', '-I$DRM_INC']
c_link_args = ['-arch', 'arm64', '-mmacosx-version-min=15.0', '-isysroot', '$SDK']
cpp_link_args = ['-arch', 'arm64', '-mmacosx-version-min=15.0', '-isysroot', '$SDK']
objc_args = ['-arch', 'arm64', '-mmacosx-version-min=15.0', '-isysroot', '$SDK']
objc_link_args = ['-arch', 'arm64', '-mmacosx-version-min=15.0', '-isysroot', '$SDK']
EOF

if [[ ! -f "$BUILD/build.ninja" || "${1:-}" = "--reconfigure" ]]; then
    rm -rf "$BUILD"
    "$MESON" setup "$BUILD" "$MESA" --native-file "$NATIVE" --wrap-mode=nodownload \
      -Dbuildtype=debugoptimized -Db_ndebug=true \
      -Dgallium-drivers=panfrost -Dvulkan-drivers= -Dtools=panfrost -Dpanfrost-disassemble=false \
      -Dpanfrost-rust=false -Dmesa-clc=system -Dprecomp-compiler=enabled \
      -Dllvm=disabled -Dplatforms= \
      -Dglx=disabled -Degl=disabled -Dgbm=disabled -Dopengl=false -Dgles1=disabled -Dgles2=disabled \
      -Dvulkan-layers= -Dzstd=disabled -Dexpat=enabled -Dxmlconfig=enabled -Dshader-cache=enabled \
      -Dlibunwind=disabled -Dlmsensors=disabled -Dvalgrind=disabled -Dbuild-tests=false \
      -Dvideo-codecs= -Dperfetto=false
fi

# Discover all Panfrost + Gallium + NIR + util + xmlconfig static archives built by Meson.
RUNTIME_TARGETS=()
while IFS= read -r target; do
    RUNTIME_TARGETS+=("$target")
done < <(ninja -C "$BUILD" -t targets all |
    grep -oE '^[^:]*lib(panfrost[-_a-z0-9]*|pan[-_a-z0-9]*|pandecode[-_a-z0-9]*|pankmod_lib|gallium|nir|compiler|mesa_util[_a-z0-9]*|blake3|xmlconfig)[^:]*\.a' |
    grep -vE 'galliumvl' |
    sort -u)

DECODE_TARGETS=(
    src/panfrost/genxml/libpanfrost_decode.a
    src/panfrost/genxml/libpandecode-arch-v10.a
    src/panfrost/compiler/midgard/libpanfrost_midgard_disasm.a
)

ninja -j "$JOBS" -C "$BUILD" "${RUNTIME_TARGETS[@]}" "${DECODE_TARGETS[@]}"

pack_archive() {
    local out_a="$1"; shift
    rm -f "$out_a"
    local tmp
    tmp="$(mktemp -d "$OUT/.ar.XXXXXX")"
    local idx=0
    for t in "$@"; do
        idx=$((idx + 1)); local d="$tmp/$idx"; mkdir -p "$d"
        (cd "$d" && "$AR" x "$BUILD/$t")
        for o in "$d"/*.o; do
            [[ -e "$o" ]] || continue
            mv "$o" "$d/${idx}_$(basename "$o")"
        done
    done
    find "$tmp" -name '*.o' -print0 | xargs -0 "$AR" rcs "$out_a"
    rm -rf "$tmp"
}

COMBINED="$OUTLIB/libmalum_panfrost.a"
pack_archive "$COMBINED" "${RUNTIME_TARGETS[@]}"

PAN_DECODE="$OUTLIB/libpanfrost_decode_v10.a"
pack_archive "$PAN_DECODE" "${DECODE_TARGETS[@]}"

# Extract exact Mesa feature defines from pan_context.c compile command so consumers match NIR/Gallium ABI.
MESA_DEFS="$(ninja -C "$BUILD" -t commands src/gallium/drivers/panfrost/libpanfrost.a.p/pan_context.c.o |
    tail -n 1 | tr ' ' '\n' | grep -E '^-D' | grep -vE 'PACKAGE_VERSION|GALLIUM_PANFROST' | sort -u | tr '\n' ' ')"

cat > "$OUT/panfrost.flags" <<EOF
-I$DRM_INC -I$MESA/include -I$MESA/src -I$MESA/src/panfrost -I$MESA/src/panfrost/compiler
-I$MESA/src/panfrost/compiler/bifrost -I$MESA/src/panfrost/compiler/bifrost/valhall -I$MESA/src/panfrost/model
-I$MESA/src/panfrost/lib -I$MESA/src/panfrost/lib/kmod -I$MESA/src/panfrost/genxml
-I$MESA/src/compiler/nir -I$MESA/src/gallium/include -I$MESA/src/gallium/auxiliary
-I$MESA/src/gallium/drivers -I$MESA/src/gallium/winsys
-I$BUILD/src -I$BUILD/src/util -I$BUILD/src/panfrost -I$BUILD/src/panfrost/compiler
-I$BUILD/src/panfrost/compiler/bifrost -I$BUILD/src/panfrost/compiler/bifrost/valhall
-I$BUILD/src/panfrost/lib -I$BUILD/src/panfrost/genxml
-I$BUILD/src/compiler -I$BUILD/src/compiler/nir -I$BUILD/src/gallium/auxiliary
-I$BUILD/src/gallium/drivers/panfrost
EOF
echo "$MESA_DEFS" > "$OUT/panfrost.defs"
echo "-lexpat -lz -lc++" > "$OUT/panfrost.libs"
echo "OK: $COMBINED ($(du -h "$COMBINED" | cut -f1)), $PAN_DECODE ($(du -h "$PAN_DECODE" | cut -f1))"
