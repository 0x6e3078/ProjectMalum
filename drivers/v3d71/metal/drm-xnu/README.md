# libdrm-xnu: Mesa's V3D driver on Project Malum

Mesa's Gallium `v3d` driver expects a Linux DRM render node. Malum's GPU is driven by the
`MalumV3DAccelerator` IOKit user client (`drivers/v3d71/malum_v3d_service.cpp`). `libdrm-xnu` is the small
slice of libdrm that Mesa's v3d code calls (`drmIoctl`, `drmSyncobj*`, `drmPrime*`, `drmGetVersion`,
`drmGetCap`), implemented on top of that user client.

| DRM ioctl | Kernel selector |
|---|---|
| `V3D_GET_PARAM` | sel 0 `GET_INFO` (hub/core ident registers); feature flags answered locally |
| `V3D_CREATE_BO` / `GEM_CLOSE` | sel 2 `CREATE_BO` / sel 3 `FREE_BO` |
| `V3D_MMAP_BO` + `mmap` | fake offset `handle << 16` → `IOConnectMapMemory64(type = handle)` |
| `V3D_SUBMIT_CL` / `_TFU` / `_CSD` | sel 5 / 4 / 6 (synchronous) |
| `V3D_WAIT_BO`, syncobjs | always signaled: every submit has finished when it returns |

Two details matter:

- **Cache maintenance.** BOs are CPU-cacheable here (Linux maps v3d BOs write-combined), and V3D is not
  coherent with the ARM caches. Every BO a job lists in `bo_handles` is cleaned and invalidated (sel 7
  `CACHE_SYNC`) before and after the job, and on `WAIT_BO`.
- **The fd.** Mesa `dup()`s the fd it is handed, so the "DRM fd" is one end of a private pipe, and calls
  are matched by the pipe's dev/inode rather than by fd number.

Not provided yet: perf counters, the CPU job queue, multisync, timeline syncobjs, and buffer sharing
(prime/flink; this will go through IOSurface, kernel sel 8).

## Files

- `malum_drm_xnu.{c,h}`: the shim. `include/xf86drm.h` and `include/xf86drmMode.h` stand in for libdrm's headers.
- `mesa-patches/0001`: `v3d_bufmgr.c` maps BOs through `malum_drm_mmap` on Apple platforms.
- `mesa-patches/0002`: meson looks up libdrm on darwin when v3d is built, and counts darwin + v3d as a
  graphics frontend (otherwise NIR and cso are built as stubs).
- `mesa-patches/0003`: Gallium V3D selects the view and sampler independently for Metal shaders.
  The texture format controls return packing and the sampler slot supplies filtering and addressing.
- `build_mesa_macos.sh`: cross-builds the driver for arm64 macOS on Linux (clang + ld64.lld + meson)
  and links `gallium_tri`.
- `drm_selftest.c`: exercises the shim without Mesa (idents, BO create/map, a TFU copy, syncobjs, handle churn).
- `gallium_tri.c`: clears a render target and draws one triangle through Gallium, then checks pixels.

The macOS SDK used by the build is extracted from Apple's Command Line Tools. It is a local build input
only and is never committed.

## Licensing

The shim and tests here are original Project Malum code. Mesa (MIT) is not vendored: the build script
applies the patches to a checkout you supply. The patches modify MIT-licensed files and are MIT as well.
The DRM uapi headers it compiles against are Mesa's copies (MIT).

## Status

- Mesa 27.0-devel Gallium v3d, the V3D compiler, NIR and the Gallium auxiliary code all build for
  arm64-apple-macos, and `gallium_tri` links.
- On the Pi 5, both the plain and split-sampler triangle pass on V3D 7.1.7.0.
