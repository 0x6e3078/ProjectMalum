# malum-metal

The Metal driver plug-in, `MalumV3DMetal.bundle`, for the Pi 5's V3D 7.1 GPU (BCM2712) on the macOS 27.2.1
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
bundle="$PWD/build/malum-metal/MalumV3DMetal.bundle"
binary="$bundle/Contents/MacOS/MalumV3DMetal"
codesign --verify --strict --all-architectures "$bundle"
xcrun lipo -archs "$binary"
```

The build links the AIR translator and Mesa into the plug-in, prepares the arm64e chained fixups from the arm64
image, signs the whole bundle (metadata and notices included) and prints both final CDHashes. It's built for Malum's
translated arm64e environment. Don't read the linker's minimum deployment version as support for older macOS
releases.

## Pairing it with the image

Do the [kernel build](../drivers/README.md) and the [packing steps](../core/kernel/README.md). The packer
registers the V3D HUB and CORE interrupts. Pass the plural `--trustcaches` with `--extra-bins "$binary"`, and
check that both final CDHashes show up in the packer output. If other executables are already listed, append
the path to the comma-separated list. Repack every time you change or re-sign the plug-in.

The bundle belongs in `/System/Library/Extensions/MalumV3DMetal.bundle` on the target's System volume. The
installer's `--metal-bundle` puts it there on a new drive. On an installed one, the running system can't write its
own System volume: attach the drive to a Mac and run
`sudo boards/raspberry-pi-5/installer/update_metal_bundle.py /dev/diskN MalumV3DMetal.bundle` there. It replaces the copy on the System
volume first and only then removes `/Library/GPUBundles/MalumV3DMetal.bundle` from the Data volume. Drives set up by
hand often have an old build on the System volume, and that one loads as soon as the `/Library` copy is gone. Keep a
working image and its matching bundle together so you can roll back.

Without a Mac, run `sudo scripts/malum-plugin-install.sh MalumV3DMetal.bundle` on the Pi and restart. The System volume
stays as it is: a job mounts a RAM disk with the plug-in (about 80 MB) at that place at every start. A build the kernel
doesn't trust is not used, and `remove` undoes it.

Those install routes also copy `types/MalumTypes.bundle` (a picture of each board for About This Mac) to `/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/MalumTypes.bundle` on the Data volume.

Don't put a build older than the configuration folding (`mfrp_pipeline_config`) here. Safari loads the plug-in from
this location, and those builds leave its pages blank: the first accelerated draw compiles QuartzCore's generic
shader for longer than WebKit waits. `malum-plugin-try.sh` below tests a build in Safari without installing it.

Metal looks in `/Library/GPUBundles` first, so a copy there hides the other one.

Alternatively, when keeping `MalumV3DMetal.bundle` on the Data volume in `/Library/GPUBundles`, Safari's WebKit GPU process sandbox can still load the binary by moving `Contents/MacOS/MalumV3DMetal` into `/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/MalumV3DMetal.bundle/Contents/MacOS/` and symlinking it back (ported from Pectin `8be9ef18`; MIT license). Safari can't use that copy: the
sandbox of `com.apple.WebKit.GPU` lets the process read the directory and not map code from it. The log then says
`file system sandbox blocked mmap()`, Safari draws pages without a GPU, and CoreGraphics leaves out drop-shadowed
icons and clipped button backgrounds. To check what Safari loaded, open a page, wait until it's drawn, and run
`sudo vmmap $(pgrep -f com.apple.WebKit.GPU | head -1) | grep MalumV3DMetal`.

To try a build without installing it, run `sudo scripts/malum-plugin-try.sh on MalumV3DMetal.bundle` on the Pi. It
mounts RAM disks over both directories, so every new process loads that build, and a restart undoes it. No file on
disk and no sandbox rule changes. The kernel image still has to trust both CDHashes.

To see which copy WindowServer actually loaded, run
`sudo vmmap $(pgrep -x WindowServer) | grep MalumV3DMetal.bundle` and `md5` the path it prints. A stale bundle
from an older install shows up as a white, zoomed or wrong-colour desktop.

The old Gallium experiments in `air/`, `drm-xnu/` and `rwa/` aren't part of the build. Don't start `malum_gpud`.

### Updating from RavynV3DMetal (the pre-rename name)

The plug-in, the kernel classes and the `ravyn_*` boot-args (pre-rename spelling) are all called Malum now. The kernel
tells Metal which plug-in to load, so the image and the bundle have to change together:

1. Install `MalumV3DMetal.bundle` in the place described above. Leave the old bundle where it is for now.
2. Install the matching image and restart. Install the command-line tools from the same version too: they look up
   the drivers by class name.
3. Check the desktop, then run `sudo scripts/malum-rename-cleanup.sh -f`. It removes the old bundle once
   WindowServer runs on the new one, and lists tools that are still old.

To go back before step 3, boot the previous image. It loads the old bundle again. The packer accepts the old
boot-arg names and translates them. The first start after the update is slower, because the shader cache starts empty.

## Render and display path

- [plugin/](plugin/) has the device, resources, command buffers and encoders. [MalumV3DMetal.m](MalumV3DMetal.m)
  includes its parts in order and is compiled as one file, so the compiler can inline across them.
  [Runtime AIR](../malum-air2v3d/runtime/) lowers LLVM bitcode through Mesa NIR to V3D.
  [Fixed programs](shaders/): 29 pinned hashes, each checked by the generator before use.
- [The renderer](renderer/) and [compositor](compositor/) send V3D commands through
  [the shared user-client ABI](../drivers/v3d71/v3d_jobs.h). A few paths still fall back to CPU image operations
  and special-cased desktop draws. The original fixed-function app demo path is experimental and needs
  `MALUM_METAL_APP=1`. Binary archives, pipeline libraries and dynamic libraries aren't supported.
  QuartzCore effects whose kernels can't run go missing. Unsupported private selectors can still fail.
- WindowServer negotiates display-directed swaps with `MalumV3DAccelerator`.
  [The display driver](../drivers/bcm2712/display_bcm2712.cpp) handles HDMI timing, hot-plug, independent outputs,
  scanout and the HVS cursor. Leave `malum_dual_hdmi=1` (the default) for this path, even with one monitor.
  Selector 9 reports generation, width, height, pitch and size. Check the generation again after mapping: a
  buffer snapshot can differ from the plane on screen.

## Verification

Run these after building. The AIR and Metal tests need access to the Metal compiler service. The last suite's
`stitch` test also needs a Core Image stitchable shader fixture you have to provide yourself,
`$MALUM_GRAPHICS_INPUTS/tests/fisheye_coreimage.ci.metal`, and is skipped without it. Keep it out of the repo.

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

Grab `ioreg -r -c MalumV3DAccelerator -l` before and after a timed window drag. The confirmed primary flip
rate is the change in `MalumPrimaryFlipsConfirmed` (under `PerformanceStatistics`) divided by the elapsed
seconds. Count armed, uncertain and failed swaps separately, and look at the screen for stale frames, blur,
color or cursor errors. App FPS end to end is a separate number. When comparing builds, keep the board,
firmware, clocks, temperature, throttling, resolution, workload and warmup the same. Keep the raw samples, and
log cold and warm runs separately.

The same dictionary says why a flip rate is what it is. `MalumPrimaryScanoutBuffers` is how many buffers the display flips between. `MalumPrimaryFlipGap0` to `MalumPrimaryFlipGap3` count flips by how many display frames passed since the one before (`Gap1` is every refresh, `Gap2` every other one, `Gap3` three or more or unknown, `Gap0` a flip in the same frame). `MalumPrimaryAcquireWaits` and `MalumPrimaryAcquireWaitUs` count how often and how long a client waited for a free buffer, and `MalumPrimaryFlipsReplaced` counts flips that replaced one the display never showed. For frames drawn straight into a scanout buffer, `MalumPrimaryDirectEncodeUs` is the time from handing out the buffer to the conversion being submitted and `MalumPrimaryDirectGpuUs` the time from submission to the flip, both summed over `MalumPrimaryDirectFrames`.
