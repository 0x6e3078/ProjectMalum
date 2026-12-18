# malum-metal

The Metal driver plug-in, `RavynV3DMetal.bundle`, for the Pi 5's V3D 7.1 GPU (BCM2712) on the macOS 27.2.1
`26B131` vma2 kernel.

Build the kernel, device tree and plug-in from the same revision. An older image can publish the same service
name without the queue, or read framebuffer metadata differently. The plug-in checks for the accelerator and
the six-word queue reply before it opens the device.

## Building the plug-in

You need an Apple silicon Mac with Xcode (the build uses its SDK, Metal and signing tools) and a checkout path
with no spaces in it. It's tested with Xcode 27.2, Homebrew LLVM and LLD 23.1.7, Meson 1.12.1 and Ninja 1.13.2.
Meson's Python needs Mako, packaging and PyYAML, or you can put them under `$MALUM_GRAPHICS_INPUTS/pydeps`.
The build looks in Homebrew's arm64 prefix by default. If yours lives elsewhere, set `LLVM_CONFIG`,
`MALUM_CLANG` and `MALUM_LD64_LLD` to your `llvm-config`, `clang` and `ld64.lld`.

From the repo root, put [Mesa 26.3.2](https://archive.mesa3d.org/mesa-26.3.2.tar.xz) in `build/downloads/`,
or set the input directory below. [mesa/build.sh](mesa/build.sh) checks its SHA-256 before extracting it and
applies the V3D patches under `build/graphics/`. [The notices](../THIRD_PARTY_NOTICES.md) say where each piece comes from.

```bash
export MALUM_GRAPHICS_INPUTS="$PWD/build/downloads"
python3 malum-metal/build_malum_metal.py
bundle="$PWD/build/malum-metal/RavynV3DMetal.bundle"
binary="$bundle/Contents/MacOS/RavynV3DMetal"
codesign --verify --strict --all-architectures "$bundle"
xcrun lipo -archs "$binary"
```

The build links the AIR translator and Mesa into the plug-in, prepares the arm64e chained fixups from the arm64
image, signs the whole bundle (metadata and notices included) and prints both final CDHashes. It's built for Malum's
translated arm64e environment. Don't read the linker's minimum deployment version as support for older macOS
releases.

## Pairing it with the image

Do the [kernel build](../malum-kext/README.md) and the [packing steps](../malum-xlate/README.md). The packer
registers the V3D HUB and CORE interrupts. Pass the plural `--trustcaches` with `--extra-bins "$binary"`, and
check that both final CDHashes show up in the packer output. If other executables are already listed, append
the path to the comma-separated list. Repack every time you change or re-sign the plug-in.

Copy the whole signed bundle to `/Library/GPUBundles/RavynV3DMetal.bundle` on the target's Data volume. Before
testing, make sure there's no older copy under `/System/Library/Extensions`. Keep a working image and its
matching bundle together so you can roll back.

To see which copy WindowServer actually loaded, run
`sudo vmmap $(pgrep -x WindowServer) | grep RavynV3DMetal.bundle` and `md5` the path it prints. A stale bundle
from an older install shows up as a white, zoomed or wrong-colour desktop.

The old Gallium experiments in `air/`, `drm-xnu/` and `rwa/` aren't part of the build. Don't start `malum_gpud`.

## Render and display path

- [MalumV3DMetal.m](MalumV3DMetal.m) has the device, resources, command buffers and encoders.
  [Runtime AIR](../malum-air2v3d/runtime/) lowers LLVM bitcode through Mesa NIR to V3D.
  [Fixed programs](shaders/): 29 pinned hashes, each checked by the generator before use.
- [The renderer](renderer/) and [compositor](compositor/) send V3D commands through
  [the shared user-client ABI](../malum-kext/v3d_jobs.h). A few paths still fall back to CPU image operations
  and special-cased desktop draws. The original fixed-function app demo path is experimental and needs
  `MALUM_METAL_APP=1`. Binary archives, pipeline libraries and dynamic libraries aren't supported.
  QuartzCore effects whose kernels can't run go missing. Unsupported private selectors can still fail.
- WindowServer negotiates display-directed swaps with `RavynV3DAccelerator`.
  [The display driver](../malum-kext/display_bcm2712.cpp) handles HDMI timing, hot-plug, independent outputs,
  scanout and the HVS cursor. Leave `malum_dual_hdmi=1` (the default) for this path, even with one monitor.
  Selector 9 reports generation, width, height, pitch and size. Check the generation again after mapping: a
  buffer snapshot can differ from the plane on screen.

## Verification

Run these after building. The AIR and Metal tests need access to the Metal compiler service. The last suite
also needs a Core Image stitchable shader fixture you have to provide yourself,
`$MALUM_GRAPHICS_INPUTS/tests/fisheye_coreimage.ci.metal`. Keep it out of the repo.

```bash
python3 -m unittest discover -s tests -p test_graphics_drivers.py
bash tests/graphics.sh
xcrun clang++ -std=c++20 -Wall -Wextra -Werror tests/metal/test_slice.cpp -o build/test-slice
build/test-slice
bash tests/air.sh
bash tests/metal.sh "$binary"
```

The offline checks cover command encoding, layout and error handling, with cold and warm shader caches. The AIR
checks use LLVM's `llvm-as`, compile a fragment shader with two different resource layouts to V3D
instructions, compare reflection and function constants against Metal, and compare copy and fill kernels with
blits on the Mac GPU. The signed-bundle tests load the arm64 slice on the Mac. Running on the GPU and loading
the arm64e slice still need a Pi.

### On the Pi

For an authorized bench target, build the probes on the Mac and put their signed executables in the target's
trust cache.

```bash
bash tests/pi/build-fixed.sh
xcrun clang -O2 -fobjc-arc -framework Metal -framework Foundation -framework IOKit \
    tests/pi/queue.m -o build/tests/queue
```

On the target, run `probe` from `build/tests/fixed/`, then `queue` and `queue --dots`. Check the returned
pixels and compute results, completion status and timeouts. Try mode changes, cursor clipping, unplugging and
reconnecting on both ports, and independent swaps across two displays. Save the UART output and the boot ID.

### Desktop measurements

Grab `ioreg -r -c RavynV3DAccelerator -l` before and after a timed window drag. The confirmed primary flip
rate is the change in `MalumPrimaryFlipsConfirmed` (under `PerformanceStatistics`) divided by the elapsed
seconds. Count armed, uncertain and failed swaps separately, and look at the screen for stale frames, blur,
color or cursor errors. App FPS end to end is a separate number. When comparing builds, keep the board,
firmware, clocks, temperature, throttling, resolution, workload and warmup the same. Keep the raw samples, and
log cold and warm runs separately.
