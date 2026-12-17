# `malum-air2v3d` — Apple Metal AIR → Mesa NIR → Broadcom V3D 7.1.7 QPU Shader Compiler

`malum-air2v3d` translates Apple Intermediate Representation (**AIR** — LLVM bitcode inside macOS `.metallib` archives) into **Mesa NIR** and compiles it via Mesa's Broadcom **V3D 7.1.7** backend into native 64-bit **VideoCore VII QPU machine code**.

## Metal runtime

The active plug-in compiles AIR in process using [runtime/](runtime/). It shares the
Mesa 26.3.2 build, V3D hardware definitions and resources with the renderer. Use the
[Metal build and tests](../malum-metal/README.md) from the repository root.
The runtime contains the AIR translator, LLVM cleanup passes, stitch reflection
and compute pipeline code. Fixed render programs use the separate
[shader compiler and hash manifest](../malum-metal/shaders/).

The four `runtime/mfcs_*_air.h` arrays embed AIR for the corresponding copy, fill
and mip-generation Metal sources. Regenerate on an Apple silicon Mac with
`xcrun clang -framework Foundation -framework Metal tests/graphics/mfcs/mip_air_gen.m -o build/mip_air_gen`.
The generator header lists the source, output, kernel name and prefix for each invocation.
Review changes in emitted bitcode when changing Xcode versions.

## Historical offline compiler results

The following measurements and CMake instructions apply only to the standalone
`src/` experiment. They do not measure runtime shader coverage.


- **33 / 33 (100%)** stock macOS 27 `SkyLightShaders.air64.metallib` shaders compiled cleanly to V3D 7.1.7 QPU instructions at **4× thread occupancy** with **0 register spills**.
- Supports Vertex (`VS` + Coordinate Shader), Fragment (`FS` with `PIPE_LOGICOP_COPY` and `BGRA` R/B swap), and Compute (`CS` for CSD) stages.
- Supports AIR 2.9 function constants (`[[function_constant(N)]]`), TMU texture sampling (`air.sample_texture_2d`), UBO/SSBO buffer reflection, and full QPU disassembly output.

## Building & Testing

```bash
./malum-air2v3d/build_air2v3d.sh
./build/test_air2v3d
```
