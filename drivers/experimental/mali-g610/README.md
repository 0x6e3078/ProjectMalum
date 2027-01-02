# Mali-G610 (experimental)

Kernel driver for the Arm Mali-G610 GPU on RK3588. Off unless `malum_mali=1` is passed in
boot-args and a verified arch10.8 `mali_csffw.bin` image is packed via `--mali-firmware`.

## What it does

Programs use the GPU through the IOKit service `MalumRk3588Accelerator`; `rk3588_mali_uapi.h` has its
calls. Each connection has its own page tables, buffers and tiler heap. The programs that use it are in `metal/`.

## Direct HDMI scanout

WindowServer (UID 0 or 88, exact process name, opening task) can poll or wait for an IOMFB desktop
swap, then acquire its back bank. The existing IOMFB BGRA copy still runs and provides the fallback.
The sequence identifies a particular swap even when the same surface is reused. A direct presenter
may pass zero instead. Cursor updates remain independent. The only supported timing is 1080p60.

Use the returned VA as a temporary linear BGRA8 render target on that connection. Submit the blit
synchronously, then finish with its sequence number before submitting other work. Cancel with zero
on any encoding or source error. A sequence proves stream completion, not the content of its draws.
There is no permanent plane BO or CPU mapping. The driver revokes the uncached GPU mapping before
loading the VOP address. If revocation fails, close the connection. Failed eviction quarantines
the bank along with the VM. Reconnection waits for any outstanding reservation to be returned.

`metal/drm/` is the part of libdrm that Mesa's Panfrost needs, on top of that service: Mesa's Panthor requests
become calls from `rk3588_mali_uapi.h`.
An Orange Pi 5 has run it with Mesa on top. What to know about it:

- The kernel takes one call at a time per connection, and streams beside them. An unmap waits while a stream runs.
- The registers of the command stream belong to the connection. Only one Mesa context at a time can use it.
- When a stream fails, everything queued behind it is lost too. The program replaces its Panthor group and then
  calls `malum_drm_clear_loss()`.


`metal/build_mesa_panfrost.sh` builds Mesa 26.3.2's Gallium driver for this GPU as static libraries, on an Apple
silicon Mac. It needs what [the Pi's plug-in](../../v3d71/metal/README.md#building-the-plug-in) needs, and the same
Mesa archive in `build/downloads/`. LLVM needs its SPIR-V target, as Homebrew's has:

```sh
MALUM_LLVM_BIN="$(brew --prefix llvm)/bin" drivers/experimental/mali-g610/metal/build_mesa_panfrost.sh
```

Everything goes to `build/graphics/out-mali/`, about 850 MB. `metal/mesa-patches/` has what is changed in Mesa; each
patch says why at its top.

The other files in `metal/` implement the compute and render interface of `../../v3d71/air2v3d/runtime/mfcs.h` with
that driver. Metal shaders come as AIR, `air2nir.c` makes NIR of them, and `mali_air_nir.c` turns what is meant for V3D
into what Panfrost takes. `air.patch` has the changes that `air2nir.c` needs for this GPU. It's applied to a copy, so
the Pi's shaders stay as they are.

## Build the experimental Metal bundle

Build Panfrost as above. The shared plug-in still includes the Pi renderer, so it needs the generated shader
and packet headers from the Pi build. Run these commands from the repository root on the same Mac:

```sh
bash drivers/v3d71/metal/mesa/build.sh
bash drivers/v3d71/metal/build_graphics.sh
python3 drivers/experimental/mali-g610/metal/build_mali_metal.py
python3 -m unittest tests.test_mali_bundle
```

With existing Pi headers, set `MALUM_V3D_GRAPHICS` to that build's `build/graphics` directory and skip the
two shell scripts. The builder uses the Pi builder's `LLVM_CONFIG`, `MALUM_CLANG` and `MALUM_LD64_LLD`
overrides. The ad hoc signed arm64/arm64e bundle and CDHashes go to `build/mali-metal/` or `MALUM_OUT_DIR`.

Metal discovery requires the accelerator service to publish `MetalPluginName` as `MalumMaliMetal` and
`MetalPluginClassName` as `MalumMaliMTLDevice`. The host test loads the bundle and checks that the class
rejects an unrelated service. Starting WindowServer and checking the display still require the board.

The plug-in checks for an online G610 with Panthor VM support and ABI v3. Allocation and IOSurface import
return handles. Panfrost binds them later, so the plug-in passes BO-relative offsets and returns zero for
`MTLBuffer.gpuAddress`. Its argument encoder uses tokens resolved on the CPU. The kernel limits each BO to
256 MiB and each connection to at most 1 GiB of bindings. No-copy client memory still needs a GPU mirror.

WindowServer retains up to four pictures for matching by IOSurface ID on WAIT_SWAP. Only whole linear
single-plane RGBA8, BGRA8 (including their sRGB variants) and RGBA16Float sources with the display's aspect
ratio are candidates for the blit. The first fallback of each kind prints `Mali scanout:` to stderr.

What is known to be wrong or missing:

- `MTLPixelFormatBGR10_XR` (554) is refused.

The host tests run the libdrm layer and the Metal code against models of the kernel. They skip what isn't built:

```sh
LLVM_CONFIG="$(brew --prefix llvm)/bin/llvm-config" python3 -m unittest tests.test_rk3588_mali
```

## Where it comes from

The GPU's registers, its firmware's interface and the way to use them follow Linux v6.14's Panthor driver,
which is "GPL-2.0 or MIT" and used here under MIT. [`panthor.txt`](panthor.txt) has the copyright lines
and the license.

An early AI session took Arm's firmware apart. Two request bits came from that, and part of the idea that waiting
for the shader cores doesn't count against a job's time limit. Both are gone.

| File | Follows |
|---|---|
| `g610_gpu.hpp` | `panthor_gpu.c`, `panthor_regs.h`, `panthor_device.h` (Linux v6.14, MIT) |
| `g610_mcu.hpp` | `panthor_fw.c`, `panthor_fw.h`, `panthor_regs.h` (Linux v6.14, MIT) |
| `g610_as.hpp` | `panthor_mmu.c`, `panthor_regs.h` (Linux v6.14, MIT) |
| `g610_tables.hpp` | Arm DDI 0487B.a D4.3/D4.4; memory attributes from `panthor_mmu.c` (Linux v6.14, MIT) |
| `rk3588_mali_csf_proto.hpp` | `panthor_fw.h`, `panthor_sched.c` (Linux v6.14, MIT), Mesa 26.3.2 `v10.xml` (MIT), 0x6e3078 (`5322ce30`, MIT) |
| `rk3588_mali_queue.hpp` | `panthor_sched.c`, `panthor_mmu.c` (Linux v6.14, MIT): starting, suspending and ending groups and detaching the AS before the group on page fault; slot assignment differs (no run lists or tick) |
| `g610_stream.hpp`, `g610_queue.cpp` | `panthor_sched.c`, `panthor_fw.c`, `panthor_fw.h`, `panthor_regs.h` (Linux v6.14, MIT) |
| `rk3588_mali_heap.hpp` | Chunk header/link format from `panthor_heap.c`, growth condition from `panthor_sched.c` (`group_process_tiler_oom()`, Linux v6.14, MIT) |
| `g610_service.cpp` | Feature register reads from `panthor_gpu.c`, `panthor_regs.h`, `panthor_fw.c`, `panthor_fw.h` (Linux v6.14, MIT); IOKit service/user-client in Project Malum (MIT) |
| `rk3588_mali_uapi.h` | Project Malum v3 IOKit ABI, retaining parts of 0x6e3078 (`5322ce30`, MIT) |
| `g610_device.hpp`, `g610_interrupts.cpp`, `g610_boot.cpp`, `g610_queue.hpp`, `g610_selftest.hpp`, `g610_bind.hpp`, `g610_client.hpp`, `g610_vm.{hpp,cpp}`, `rk3588_mali_heap.cpp`, `rk3588_mali_sync.{hpp,cpp}`, `g610_firmware.py` | Project Malum kernel/IOKit integration (MIT) |
| `metal/drm/` without `malum_drm_chain.*` | `darwin-drm/drm_darwin.c` and `xf86drm.h` of [Ken-u/MaliMetal](https://github.com/Ken-u/MaliMetal/tree/ed4d549635fe993e3a24c85a63727399521c3ef6) (`ed4d549`) and `malum-metal/drm-mali/` of [MordorMinion/ProjectMalum](https://github.com/MordorMinion/ProjectMalum/tree/bfaf2dbff9d551a08de1004c9204b92cadab9e2e) (`bfaf2db`), BSD-2-Clause-Patent: [`bsd-2-clause-patent.txt`](metal/drm/bsd-2-clause-patent.txt) |
| `metal/mesa-patches/` | Mesa 26.3.2 (MIT). 0001 to 0003 adapt patches of [MordorMinion/ProjectMalum](https://github.com/MordorMinion/ProjectMalum/tree/bfaf2dbff9d551a08de1004c9204b92cadab9e2e/malum-metal/drm-mali/mesa-patches) (MIT), named in each |
| `metal/air.patch`, `metal/imageblock_flush.h` | Changes to, and functions from, `drivers/v3d71/air2v3d/runtime/` (Project Malum, MIT) |
| `metal/mali_*.{h,c}` | Project Malum (MIT), written for Mesa's Gallium interface |
| `metal/mesa_clc_llvm.py` | Options and extensions from Mesa 26.3.2 `src/compiler/clc/clc_helpers.cpp` (MIT) |
| `metal/drm/malum_drm_chain.{h,c}` | Instructions from Mesa 26.3.2 `v10.xml` (MIT); the rest is Project Malum (MIT) |
| `../rk3588/rk3588_gpu_power.hpp` | Rockchip RK3588 TRM Part 1 V1.0 (page numbers in code). Written by Codex, memory repair step by Gemini, without Linux's clock or power code |
| `../rk3588/rk3588_gpu.cpp`, `../rk3588/rk3588_graphics_kpi.hpp` | Project Malum RK3588 glue (MIT) |
