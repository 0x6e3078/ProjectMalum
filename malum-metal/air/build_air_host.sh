#!/bin/bash
# Host (Linux) build of the AIR front end of HakiOS (MIT; ported to Mesa 27 by DarwinTV) on a copy of our Mesa
# tree, plus Malum's airspec. For reading macOS's Metal libraries offline: air2nir --report / --ll, and airspec
# (one function specialized with the function constants the capture plug-in logged).
#   MESA_SRC=<mesa 27 checkout>  WORK=<scratch dir>  ./build_air_host.sh
# The front end is fetched from DarwinTV at a pinned commit and never committed here.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
: "${MESA_SRC:?set MESA_SRC}" "${WORK:?set WORK}"
DTV_COMMIT=14c2b4894156ecd74c9a6cb4854db53e2a293688
mkdir -p "$WORK"
[ -d "$WORK/src" ] || rsync -a --exclude .git "$MESA_SRC/" "$WORK/src/"
A="$WORK/src/src/compiler/air"
mkdir -p "$A"
if [ ! -f "$A/air_to_nir.c" ]; then
  for f in README.md air2nir.c air_bitcode.c air_bitcode.h air_intrinsics.c air_layout.c air_metallib.c air_module.c \
           air_module.h air_print.c air_private.h air_to_nir.c meson.build nir_air.h; do
    curl -fsS "https://raw.githubusercontent.com/elkir0/darwintv/$DTV_COMMIT/tools/gpu/air/$f" -o "$A/$f"
  done
fi
cp "$HERE/airspec.c" "$A/airspec.c"
grep -q "'airspec'" "$A/meson.build" || cat >> "$A/meson.build" <<'MES'

# Project Malum: one function, specialized with captured function constants.
airspec = executable(
  'airspec',
  files('airspec.c'),
  dependencies : [dep_m, idep_air],
  include_directories : [inc_include, inc_src],
  build_by_default : false,
  install : false,
)
MES
M="$WORK/src/src/compiler/meson.build"
grep -q "subdir('air')" "$M" || sed -i "s#^subdir('spirv')#subdir('spirv')\n\nif fs.is_dir(meson.project_source_root() / 'src/compiler/air')\n  subdir('air')\nendif#" "$M"
cd "$WORK"
[ -d build ] || meson setup build src -Dbuildtype=debugoptimized -Dgallium-drivers=softpipe -Dvulkan-drivers= \
   -Dplatforms= -Dglx=disabled -Degl=disabled -Dgles1=disabled -Dgles2=disabled -Dllvm=disabled \
   -Dgbm=disabled -Dzstd=disabled -Dvalgrind=disabled -Dlibunwind=disabled
ninja -C build src/compiler/air/air2nir src/compiler/air/airspec
echo "built $WORK/build/src/compiler/air/{air2nir,airspec}"
