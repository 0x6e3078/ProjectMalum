# malum-air2v3d

Turns Apple's AIR shaders (LLVM bitcode inside macOS `.metallib` archives) into 64-bit VideoCore VII QPU code.
AIR goes to Mesa NIR first, and Mesa's Broadcom V3D 7.1.7 backend does the rest.

## Metal runtime

The plug-in compiles AIR in process with [runtime/](runtime/): the AIR translator, LLVM cleanup passes, stitch
reflection and compute pipeline code. It shares the Mesa 26.3.2 build, the V3D hardware definitions and
resources with the renderer. Build and test it with [malum-metal](../metal/README.md), from the repo root.
Fixed render programs go through a separate [shader compiler and hash manifest](../metal/shaders/).

The four `runtime/mfcs_*_air.h` arrays embed AIR for the matching copy, fill and mip-generation Metal sources.
Regenerate them on an Apple silicon Mac with:

```bash
xcrun clang -framework Foundation -framework Metal tests/graphics/mfcs/mip_air_gen.m -o build/mip_air_gen
```

The generator's header lists the source, output, kernel name and prefix for each run. If you switch Xcode
versions, look over what changed in the emitted bitcode.

## Old offline compiler results

The standalone `src/` experiment compiled all 33 of the stock macOS 27 `SkyLightShaders.air64.metallib`
shaders to V3D 7.1.7 QPU instructions, at 4× thread occupancy and with 0 register spills. That's the
offline compiler only, and it says nothing about shader coverage in the runtime. The build steps below are for
that experiment too.

It handles vertex shaders (`VS` plus the coordinate shader), fragment shaders (`FS` with `PIPE_LOGICOP_COPY` and
the `BGRA` R/B swap) and compute for CSD (`CS`). AIR 2.9 function constants (`[[function_constant(N)]]`) work, as
do TMU texture sampling through `air.sample_texture_2d` and UBO/SSBO buffer reflection. It can also dump full QPU
disassembly.

## Building and testing

```bash
./drivers/v3d71/air2v3d/build_air2v3d.sh
./drivers/v3d71/air2v3d/build/test_air2v3d
```
