# AIR tools: reading macOS's Metal shaders offline

These are old offline tools and aren't part of the build (the plug-in now compiles AIR through
[`drivers/v3d71/air2v3d/runtime/`](../../air2v3d/runtime/)). They read the Metal
libraries WindowServer actually uses on macOS 27 and translate them to Mesa NIR, which Mesa's V3D compiler
can take.

- `build_air_host.sh` builds, on Linux, the **AIR front end of HakiOS** (`oosexgang/hakios-xnu-kernel`,
  MIT, `Copyright © 2026 HakiOS contributors`) as ported to Mesa 27 by **DarwinTV** (`elkir0/darwintv`,
  `tools/gpu/air/`, pinned commit in the script), plus `air2nir`. The front end is fetched, not vendored.
  Only DarwinTV's `tools/gpu/air/` is MIT; its `tools/gpu/metal/` is APSL-2.0 and is not used here.
- `airspec.c` (Malum, MIT): translate one function of a `.metallib` with given function constants.
- `spec_batch.py`: run `airspec` over every specialization the capture plug-in logged
  (`/private/tmp/malum_shaders/index.txt`, `spec`/`c` lines), mapping named constants to indices from
  `air2nir --ll` output (`ll_<function>.txt`).

## What WindowServer uses (macOS 27.2.1, measured on the Pi, 2026-12-10)

WindowServer loads three libraries by path: QuartzCore `Resources/default.metallib` (188 MB fat file; the
AIR slice is what the front end reads), `SkyLightShaders.air64.metallib` and MPSImage's `default.metallib`.
It builds ~105 render pipelines. CoreAnimation's ordinary compositing shaders are two uber-shaders,
`fixed_vert_lph_{spc,gen}` and `fixed_frag_lph_{cpf,cph}`, specialized by name with up to 60 function
constants (`fc_blend_function`, `fc_color_opcodes0`, ...); names like `TimgXhfcu_Isrc` are only labels.
Liquid Glass is `glass_background_*_lph` with the `variable_blur_*` / `downsample_*` / `narrow_blur_*` chain.

Result: all 33 distinct specializations WindowServer asked for, with their captured constants, translate
(21-103 NIR instructions for the uber-shader variants, 600-2,600 for the glass shaders), and all four
SkyLight shaders translate.
