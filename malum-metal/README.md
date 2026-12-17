# Malum Metal on VideoCore VII

This branch targets Raspberry Pi 5 (BCM2712, V3D 7.1) and the macOS 27.2.1
`26B131` vma2 kernel. Build the kernel, device tree and plug-in at the same
revision. A new plug-in checks the accelerator and the six-word queue reply
before opening the device. An older image can publish the same service name
but lack the queue or interpret framebuffer metadata differently.

## Build the plug-in

Use an Apple silicon Mac and a checkout path without whitespace. The build uses
Xcode's SDK, Metal and signing tools. The tested host versions are Xcode 27.2,
Homebrew LLVM and LLD 23.1.7, Meson 1.12.1 and Ninja 1.13.2. Install Mako,
packaging and PyYAML for Meson's Python or provide them under
`$MALUM_GRAPHICS_INPUTS/pydeps`. The build uses Homebrew's arm64 prefix by
default. Set `LLVM_CONFIG`, `MALUM_CLANG` and `MALUM_LD64_LLD` to the corresponding
executables for a different prefix.

From the repository root, put [Mesa 26.3.2](https://archive.mesa3d.org/mesa-26.3.2.tar.xz)
in `build/downloads/` or set the input directory below. [mesa/build.sh](mesa/build.sh)
checks its SHA-256 before extraction and applies the V3D patches under
`build/graphics/`. Check [the notices](../THIRD_PARTY_NOTICES.md) for provenance.

```bash
export MALUM_GRAPHICS_INPUTS="$PWD/build/downloads"
python3 malum-metal/build_malum_metal.py
bundle="$PWD/build/malum-metal/RavynV3DMetal.bundle"
binary="$bundle/Contents/MacOS/RavynV3DMetal"
codesign --verify --strict --all-architectures "$bundle"
xcrun lipo -archs "$binary"
```

The build links the AIR translator and Mesa into the plug-in. It prepares the
arm64e chained fixups from the arm64 image, signs the combined bundle including
its metadata and notices, and prints both final CDHashes. The target uses
Malum's translated arm64e environment. The linker's minimum deployment version
does not establish support for older macOS releases.

## Pair with the image

Follow [the kernel build](../malum-kext/README.md) and [packing steps](../malum-xlate/README.md).
The packer registers the V3D HUB and CORE interrupts. Use the plural
`--trustcaches` with `--extra-bins "$binary"` and check for both final CDHashes
in the packer output. Append the path to the comma-separated list when other
executables are already present. Repack after changing or re-signing the plug-in.

Stage the entire signed bundle at `/Library/GPUBundles/RavynV3DMetal.bundle`
on the target Data volume. Check for an older copy under
`/System/Library/Extensions` before testing. Keep a working image and its
matching bundle together for rollback. The historical Gallium experiments in
`air/`, `drm-xnu/` and `rwa/` are outside the build. Do not start `malum_gpud`.

## Render and display path

- [MalumV3DMetal.m](MalumV3DMetal.m) implements the device, resources, command
  buffers and encoders. [Runtime AIR](../malum-air2v3d/runtime/) lowers LLVM
  bitcode through Mesa NIR to V3D. [Fixed programs](shaders/) have 29 pinned
  hashes. The generator verifies each program before use.
- [The renderer](renderer/) and [compositor](compositor/) issue V3D commands
  through [the shared user-client ABI](../malum-kext/v3d_jobs.h). CPU image
  operations and specialized desktop draws remain in some paths. The original
  fixed-function application demo path is experimental and uses
  `MALUM_METAL_APP=1`. Binary archives, pipeline libraries and dynamic
  libraries are unsupported. Some QuartzCore effects can be missing when
  their kernels cannot execute. Unsupported private selectors may still fail.
- WindowServer negotiates display-directed swaps with `RavynV3DAccelerator`.
  [The display driver](../malum-kext/display_bcm2712.cpp) handles HDMI timing,
  hot-plug, independent outputs, scanout and the HVS cursor. Keep the default
  `malum_dual_hdmi=1` for this path even with one monitor. Selector 9 reports
  generation, width, height, pitch and size. Recheck the generation after
  mapping. A buffer snapshot can differ from the currently displayed plane.

## Verification

Run the following after building. The AIR and Metal tests need Metal compiler service
access. The final suite also needs the locally supplied Core Image stitchable shader fixture
`$MALUM_GRAPHICS_INPUTS/tests/fisheye_coreimage.ci.metal`. Keep that fixture
outside the repository.

```bash
python3 -m unittest discover -s tests -p test_graphics_drivers.py
bash tests/graphics.sh
xcrun clang++ -std=c++20 -Wall -Wextra -Werror tests/metal/test_slice.cpp -o build/test-slice
build/test-slice
bash tests/air.sh
bash tests/metal.sh "$binary"
```

The offline checks exercise command encoding, layout and error handling,
including cold and warm shader caches. The AIR checks use LLVM's `llvm-as`,
compile a fragment with two different resource layouts to V3D instructions,
compare reflection and function constants to Metal and compare copy and fill
kernels with blits on the Mac GPU. The signed-bundle tests load the arm64
slice on the Mac. Hardware execution and arm64e loading still need a Pi.
For an authorized bench target build the probes on the Mac and include their
signed executables in the target trust cache.

```bash
bash tests/pi/build-fixed.sh
xcrun clang -O2 -fobjc-arc -framework Metal -framework Foundation -framework IOKit \
    tests/pi/queue.m -o build/tests/queue
```

Run `probe` from `build/tests/fixed/`, then `queue` and `queue --dots` on
the target. Check returned pixels and compute results, completion status and
timeouts. Exercise mode changes, cursor clipping, unplug and reconnect on both
ports, and independent swaps on two displays. Record UART output and boot ID.

For desktop measurements, record `ioreg -r -c RavynV3DAccelerator -l` before
and after a timed window drag. Use the change in `MalumPrimaryFlipsConfirmed`
under `PerformanceStatistics` divided by elapsed seconds for the confirmed
primary flip rate. Record armed, uncertain and failed swaps separately. Check
the displayed content for stale frames, blur, color or cursor errors. Report
end-to-end application FPS separately. Compare the same board, firmware, clocks,
temperature, throttling, resolution, workload and warmup on each build.
Keep raw samples and record cold and warm runs separately.
