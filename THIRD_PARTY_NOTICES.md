# Third-Party Notices and Attribution

Original tooling, build/verification scripts, and documentation authored in this lab repository are licensed under the MIT License (see `LICENSE`).
That license does not cover patches and source forks derived from other projects: they keep their own upstream
licenses, attribution and pinned source commits, listed below.

## Pectin graphics

The [pectin](https://github.com/Cosmo/pectin/tree/b428f5c76b7e488dc79ac4d1be0ee3519b90302e)
graphics sources, tests, GPU and HDMI drivers are copyright 2026 pectin contributors
under the [MIT license](licenses/pectin.txt). The same applies to every other file
whose header says it was ported from Pectin, at the commit it names (for example
the power button, NVMe host memory buffer, SD hot-plug, Wi-Fi and `tools/boot/`
ports). Ports into existing files that do not carry a header credit name the Pectin
commit in their commit message instead: the FairPlay text-crypter stub in
`core/kernel/inject_el1_shim.py` and the `/product/util`, `machine-timeouts` and `/pram`
device-tree changes in `boards/raspberry-pi-5/boot/malum_pack.py` (Pectin 967b21c). They include work derived from
[Cam396's original Project Malum](LICENSE).
The shared request definitions live in `drivers/v3d71/v3d_jobs.h`.
The port adapts kernel interfaces, display mailbox handling, boot device tree and packaging
to Malum. It omits the HEVC provider and its kernel calls.

The V3D renderer, NIR options and compiler patches derive from Mesa 26.3.2.
See the [Mesa](licenses/mesa.txt), [Mesa runtime](licenses/mesa-runtime.txt)
and [LLVM and compiler-rt](licenses/llvm.txt) notices. These notices ship
inside the signed bundle. The fixed shader recipes and manifest come from the same
pectin revision. The bundled AIR headers were generated from pectin's Metal kernels
by [mip_air_gen.m](tests/graphics/mfcs/mip_air_gen.m).

### Generated AIR headers in `drivers/v3d71/air2v3d/runtime/`

`mfcs_copy_bytes_air.h`, `mfcs_fill_buffer_air.h`, `mfcs_mip_air.h`,
`mfcs_mip3d_air.h`, `mfcs_ycbcr_store_air.h`, `mfcs_ycbcr_load_air.h`,
`mfcs_decode_bc_air.h`, `mfcs_resolve_air.h`, `mfcs_texels_air.h` and
`mfcs_pvrtc_air.h` hold byte arrays of AIR (LLVM bitcode). They are compiled
output of this repository's own Metal sources: `mfcs_copy_bytes.metal`,
`mfcs_fill_buffer.metal` and `mfcs_mip.metal` (MIT, from pectin),
`mfcs_decode_bc.metal` and `mfcs_resolve.metal` (MIT, from pectin 0235b232),
`mfcs_texels.metal` (MIT, from pectin 6932d9a9, compiled into
`mfcs_texels_air.h` and `mfcs_pvrtc_air.h`) and `mfcs_ycbcr.metal` (MIT,
written for this repository). They are not Apple-authored shaders and contain
no Apple source code. Apple's Metal front end only did the compilation, through
`-[MTLFunction bitcodeData]` in [mip_air_gen.m](tests/graphics/mfcs/mip_air_gen.m).
They are under the same MIT terms as their sources.

To regenerate them, build the generator on an Apple silicon Mac and run it once
per header from the repository root:

```sh
xcrun clang -framework Foundation -framework Metal tests/graphics/mfcs/mip_air_gen.m -o build/mip_air_gen
build/mip_air_gen drivers/v3d71/air2v3d/runtime/mfcs_mip.metal drivers/v3d71/air2v3d/runtime/mfcs_mip_air.h
build/mip_air_gen drivers/v3d71/air2v3d/runtime/mfcs_mip.metal drivers/v3d71/air2v3d/runtime/mfcs_mip3d_air.h pectin_generate_mip3d MFCS_MIP3D
build/mip_air_gen drivers/v3d71/air2v3d/runtime/mfcs_fill_buffer.metal drivers/v3d71/air2v3d/runtime/mfcs_fill_buffer_air.h pectin_fill_buffer MFCS_FILL
build/mip_air_gen drivers/v3d71/air2v3d/runtime/mfcs_copy_bytes.metal drivers/v3d71/air2v3d/runtime/mfcs_copy_bytes_air.h pectin_copy_bytes MFCS_COPY
build/mip_air_gen drivers/v3d71/air2v3d/runtime/mfcs_ycbcr.metal drivers/v3d71/air2v3d/runtime/mfcs_ycbcr_store_air.h malum_store_ycbcr MFCS_YCC_STORE
build/mip_air_gen drivers/v3d71/air2v3d/runtime/mfcs_ycbcr.metal drivers/v3d71/air2v3d/runtime/mfcs_ycbcr_load_air.h malum_load_ycbcr MFCS_YCC_LOAD
build/mip_air_gen drivers/v3d71/air2v3d/runtime/mfcs_decode_bc.metal drivers/v3d71/air2v3d/runtime/mfcs_decode_bc_air.h pectin_decode_bc MFCS_DECODE
build/mip_air_gen drivers/v3d71/air2v3d/runtime/mfcs_resolve.metal drivers/v3d71/air2v3d/runtime/mfcs_resolve_air.h pectin_resolve MFCS_RESOLVE
build/mip_air_gen drivers/v3d71/air2v3d/runtime/mfcs_texels.metal drivers/v3d71/air2v3d/runtime/mfcs_texels_air.h pectin_texels MFCS_TEXELS
build/mip_air_gen drivers/v3d71/air2v3d/runtime/mfcs_texels.metal drivers/v3d71/air2v3d/runtime/mfcs_pvrtc_air.h pectin_decode_pvrtc MFCS_PVRTC
```

The bytes depend on the macOS Metal compiler version, so review the diff after a
macOS or Xcode update.

## ggml test kernels

`tests/pi/ggml_mma.metal` holds `kernel_mul_mv_mma_blk` from llama.cpp's ggml Metal backend
(copyright 2023-2026 The ggml authors, [MIT](tests/pi/ggml_mma.LICENSE)), cut down to compile on its own by
Jeff Geerling. It is a test input and is not part of any Malum binary.

## Pectin installer

The guided installer (`malum-install`; `malum_install.py`, `install_media.py` and parts of
`build_nvme_image.py` in `boards/raspberry-pi-5/installer/`; `boards/raspberry-pi-5/config/cmdline.txt`; and
`install_drive.py`, `apfs_xart.py` and `macos_account.py` in `core/installer/`) follows Pectin's drive preparation tools at
[Pectin 093ac1c](https://github.com/Cosmo/pectin/tree/093ac1ca17d12e8eb33db763c7900bfa6a80cdea)
through efaf062, copyright 2026 pectin
contributors under the [MIT license](licenses/pectin.txt), used with permission. The pinned
26B131 release digests and device tree hashes come from the same tools.

## Raw block access for the NVRAM store

`core/kext/apple_block_raw.cpp` and `.hpp` come from
[Pectin pull request 22](https://github.com/Cosmo/pectin/pull/22) by Jeff Geerling, under the
[MIT license](licenses/pectin.txt). The NVRAM controller they serve is a port of Pectin 342ff47 by Cosmo,
who also suggested keeping NVRAM on the FAT partition. The store itself (`nvram_store.*`, `nvram_vars.hpp`,
`nvram_persist.*`) is Malum's own.

## NVMe MSI-X interrupt

`core/kext/nvme_msix.hpp`, the MIP1 wiring in `rp1_msi.hpp` and `rp1_interrupts.hpp`, and the `/arm-io/nvme-msi`
node in `boards/raspberry-pi-5/boot/malum_pack.py` are ported from
[Pectin b4afe8d](https://github.com/Cosmo/pectin/commit/b4afe8d39e1a793d5db9cbe1bb34adf363bde7c8) by Cosmo, under
the [MIT license](licenses/pectin.txt). Keeping the queues in write-combined memory (`platform_helpers.hpp`,
`nvme_drive_code.hpp`) follows
[Pectin 4174ba3](https://github.com/Cosmo/pectin/commit/4174ba3b) by Cosmo, under the same license.

## PCIe1 start-up

`drivers/bcm2712/pcie_bringup_bcm2712.cpp` and `.hpp` are a port of OpenBSD's `sys/dev/fdt/bcm2711_pcie.c`,
`bcmstbrescal.c` and `bcmstbreset.c`, Copyright (c) 2020, 2025 Mark Kettenis, under the
[ISC license](licenses/openbsd-pcie.txt). Parts are from `Bcm2712PciHostBridge.c`,
`Silicon/Broadcom/Bcm27xx/Include/IndustryStandard/Bcm2712Pcie.h` and `Bcm2712.h` in
[worproject/edk2-platforms](https://github.com/worproject/edk2-platforms/tree/8e1779b538bcc1e6dc68d7df625394f933651d7a),
Copyright (c) 2023-2024, Mario Bălănică, under the [BSD-2-Clause-Patent license](licenses/edk2-pcie.txt).
`Bcm2712Pcie.h` in `worproject/edk2-platforms` is also the source for the `RC_BAR7` inbound window offsets and
remap-enable bit in `drivers/rp1/rp1_msi.hpp`, and for the `RC_BAR5` and `RC_BAR6` inbound window offsets in
`drivers/bcm2712/malum_platform.hpp`.

## Pi 5 system counter

The EL3 armstub uses [Trusted Firmware-A v2.16.0](https://github.com/ARM-software/arm-trusted-firmware/tree/87cc230066271910096e025cf07376dba6c361d8)
with a Pi 5 counter calibration adapted from
[Pectin 0e524ef](https://github.com/Cosmo/pectin/tree/0e524ef320dfef59f156afc9498116176a9d281d/third_party/tf-a)
under the [MIT license](licenses/pectin.txt). The builder patches a temporary
source tree. Distribute `malum-24mhz-notices.txt` alongside `malum-24mhz.bin`.
It includes the [TF-A BSD-3-Clause license](boards/raspberry-pi-5/boot/rpi5/tf-a.txt),
[runtime notices](boards/raspberry-pi-5/boot/rpi5/tf-a-runtime.txt), [LLVM license](licenses/llvm.txt)
and both projects' MIT notices.

## RK3588 device addresses

The addresses of the devices in `drivers/experimental/rk3588/malum_platform.hpp`,
`drivers/experimental/rk3588/boot/rk3588_boot_data.py`, and `drivers/experimental/rk3588/rk3588_usb2_ohci_proto.hpp`
(and the UART's in `rk3588_uart.h`) are those of Linux's `rk3588-base.dtsi`, `rk3588-extra.dtsi`, and
`rk3588-rock-5b.dts`, Copyright (c) 2021-2022 Rockchip Electronics Co., Ltd. / Collabora Ltd., which are
"GPL-2.0+ OR MIT" and used here under the [MIT license](drivers/experimental/rk3588/rockchip.txt).

## Experimental Mali-G610 driver (Panthor)

The experimental Mali-G610 kernel driver in `drivers/experimental/mali-g610/` follows
Linux v6.14 Panthor files ("GPL-2.0 or MIT"), used here under the
[MIT license](drivers/experimental/mali-g610/panthor.txt):

- `g610_gpu.hpp` follows `panthor_gpu.c` (Copyright 2018 Marty E. Plummer, Copyright 2019
  Linaro, Ltd., Rob Herring, Copyright 2019 Collabora ltd.), `panthor_regs.h` and
  `panthor_device.h` (Copyright 2018 Marty E. Plummer, Copyright 2019 Linaro, Ltd, Rob Herring,
  Copyright 2023 Collabora ltd.; register definitions based on `mali_kbase_gpu_regmap.h` and
  `mali_kbase_gpu_regmap_csf.h`, (C) COPYRIGHT 2010-2022 ARM Limited. All rights reserved.).
- `g610_as.hpp` follows `panthor_mmu.c` (Copyright 2019 Linaro, Ltd, Rob Herring, Copyright
  2023 Collabora ltd.) and `panthor_regs.h`.
- `g610_tables.hpp` uses memory attributes from `panthor_mmu.c` alongside Arm DDI 0487B.a D4.
- `g610_mcu.hpp` follows `panthor_fw.c`, `panthor_fw.h` (Copyright 2023 Collabora ltd.) and
  `panthor_regs.h`.
- `rk3588_mali_csf_proto.hpp` follows `panthor_fw.h` and `panthor_sched.c` (Copyright 2023
  Collabora ltd.), Mesa 26.3.2 `v10.xml` (MIT), and retains parts of 0x6e3078's Project Malum
  work (`5322ce30`, MIT).
- `rk3588_mali_queue.hpp` follows `panthor_sched.c` and `panthor_mmu.c`.
- `g610_stream.hpp` and `g610_queue.cpp` follow `panthor_sched.c`, `panthor_fw.c`,
  `panthor_fw.h` and `panthor_regs.h`.
- `rk3588_mali_heap.hpp` follows `panthor_heap.c` (Copyright 2023 Collabora ltd.) for chunk
  header and link layout and `panthor_sched.c` (`group_process_tiler_oom()`) for growth limits.
- `g610_service.cpp` follows feature register reads from `panthor_gpu.c`, `panthor_regs.h`,
  `panthor_fw.c` and `panthor_fw.h`.
- `rk3588_mali_uapi.h` retains parts of 0x6e3078's Project Malum work (`5322ce30`, MIT).

The libdrm layer in `drivers/experimental/mali-g610/metal/drm/` is under
[BSD-2-Clause-Patent](drivers/experimental/mali-g610/metal/drm/bsd-2-clause-patent.txt), except for
`malum_drm_chain.c` and `.h` (MIT). It derives from
[Ken-u/MaliMetal](https://github.com/Ken-u/MaliMetal/blob/ed4d549635fe993e3a24c85a63727399521c3ef6/darwin-drm/drm_darwin.c)
at `ed4d549` (Copyright (c) 2026, Ken-u) and from
[MordorMinion/ProjectMalum](https://github.com/MordorMinion/ProjectMalum/blob/bfaf2dbff9d551a08de1004c9204b92cadab9e2e/malum-metal/drm-mali/malum_drm_mali.c)
at `bfaf2db`. A binary with this layer has to come with that notice. The Raspberry Pi 5's plug-in has nothing of it.

The patches in `drivers/experimental/mali-g610/metal/mesa-patches/` apply to Mesa 26.3.2 (MIT). `0001`, `0002` and
`0003` adapt patches from
[MordorMinion/ProjectMalum](https://github.com/MordorMinion/ProjectMalum/tree/bfaf2dbff9d551a08de1004c9204b92cadab9e2e/malum-metal/drm-mali/mesa-patches)
at `bfaf2db` (MIT), and each names its sources at the top. `mesa_clc_llvm.py` next to them takes its compiler options
and OpenCL extensions from Mesa's `src/compiler/clc/clc_helpers.cpp` (MIT, Copyright 2012-2016 Francisco Jerez,
2012-2016 Advanced Micro Devices, Inc., 2014-2016 Jan Vesely, 2014-2015 Serge Martin, 2015 Zoltan Gilian).

The arch10.8 Mali CSF firmware (`mali_csffw.bin`) is not tracked in this repository.
`drivers/experimental/mali-g610/g610_firmware.py` downloads it from `linux-firmware` under
`LICENCE.mali_csffw`, checks its SHA-256 and saves the license next to it. Any boot image packed with
`--mali-firmware` contains that binary and must follow its license terms.

## Raspberry Pi icons

`boards/raspberry-pi-5/types/MalumTypes.bundle/Contents/Resources/RaspberryPi5.icns` is a
render made for this project from Raspberry Pi's 3D model of the Raspberry Pi 5,
Copyright (c) 2026 Raspberry Pi Ltd, under the [MIT license](licenses/raspberry-pi.txt).
The other icons in that folder (`RaspberryPiCM5.icns`, `RaspberryPi500.icns` and
`RaspberryPi500Plus.icns`) are renders of our own models, built from Raspberry Pi's
published dimensions. The idea to pick one by board comes from
[Pectin](https://github.com/Cosmo/pectin) (MIT, by Cosmo).
Raspberry Pi is a trademark of Raspberry Pi Ltd.

## HakiOS / DarwinTV AIR front end (host tool, fetched)

[`drivers/v3d71/metal/air/build_air_host.sh`](drivers/v3d71/metal/air/build_air_host.sh) builds, on a
Linux host, the AIR-to-NIR front end of
[HakiOS](https://github.com/oosexgang/hakios-xnu-kernel) as imported and ported to
Mesa 27 by [DarwinTV](https://github.com/elkir0/darwintv/tree/14c2b4894156ecd74c9a6cb4854db53e2a293688/tools/gpu/air).
It fetches `tools/gpu/air/` at the pinned commit
`14c2b4894156ecd74c9a6cb4854db53e2a293688` into a scratch tree. Those files are
`Copyright © 2026 HakiOS contributors` under the MIT license
(`SPDX-License-Identifier: MIT`) and keep their notices. They are not committed here
and are not part of the Metal plug-in. DarwinTV's `tools/gpu/metal/` is APSL-2.0 and
is not used. `drivers/v3d71/metal/air/airspec.c` is Malum's own (MIT).

The experimental `drivers/v3d71/metal/rwa/` tree, which is outside the build, compiles the
same `tools/gpu/air/` files, including HakiOS's Metal-over-Gallium `air_metal.c`, into
`libmalum_rwa.a` and `malum_gpud`. `drivers/v3d71/metal/rwa/patches/0001-v3d-widen-half-outputs.txt`
modifies `air_metal.c` and stays under its MIT license. Anyone who distributes those
binaries must include the HakiOS MIT notice with them.

## Wi-Fi and Bluetooth firmware (not distributed)

Parts of the CYW43455 Wi-Fi drivers follow Linux's `brcmfmac`, copyright 2010-2014
Broadcom Corporation, under the [ISC license](licenses/broadcom-isc.txt): the core reset
and RAM-size steps in `drivers/cyw43455/cyw43455_firmware.cpp`, and the core reset, core
scan and RAM-size functions in `drivers/cyw43455/wifi_bcm43455.cpp`. Frame layouts and
command, event and structure numbers in the other `drivers/cyw43455/cyw43455_*` files are
published there too. Copies of a kernel image that contains the kext must carry this
notice.

The CYW43455 drivers need Infineon (Cypress) / Broadcom firmware. No firmware is in
this repository. `malum-install` downloads it to the user's machine from the
Raspberry Pi repositories below, at pinned commits and SHA-256s
(`drivers/cyw43455/radio_firmware.py`), and writes it into that user's kernel image.
`--radio-firmware <dir>` takes the user's own copy and `--no-radio-firmware`
leaves it out.

- Wi-Fi: `brcmfmac43455-sdio.bin`, `.txt` (NVRAM) and `.clm_blob`.
  `malum_pack.py --wifi-firmware-dir <dir>` also puts them in an image. The
  `malum-wifi` tool of the older `en1` driver (`malum_wifi=legacy`) loads them from a
  directory on the running system.
- Bluetooth: `BCM4345C0.hcd`. `malum_pack.py --bt-hcd <file>` also puts it in an
  image.

Raspberry Pi OS ships these files in
[RPi-Distro/firmware-nonfree](https://github.com/RPi-Distro/firmware-nonfree)
(`debian/added-firmware/cypress` and `brcm`) and
[RPi-Distro/bluez-firmware](https://github.com/RPi-Distro/bluez-firmware)
(`broadcom/BCM4345C0.hcd`). Their redistribution terms are in those
packages' `debian/copyright` and licence files, and in
[linux-firmware](https://git.kernel.org/pub/scm/linux/kernel/git/firmware/linux-firmware.git)'s
`LICENCE.cypress` and `LICENCE.broadcom_bcm43xx`. The firmware is not covered by
this repository's MIT license. An installed drive, a base image from `malum-install`,
or a boot image packed with `--wifi-firmware-dir` or `--bt-hcd` contains the firmware,
so anyone who shares one must follow those terms.

## Companion Source Forks

1. **ravynOS / XNU / IOKit / Darwin (`src/ravynos`, branch `macos-bringup`)**
   - Upstream repository: `https://github.com/ravynsoft/ravynos.git`
   - Pinned base commit: `60aa4ff4b16a54ef8cc1a9ea656b8a827b3419b7` (`darwin`)
   - License: Apple Public Source License 2.0 (`APSL-2.0`) and component open-source licenses present in the upstream tree (`bsd/`, `osfmk/`, `iokit/`, `libkern/`, `Kernel/Extensions/`, `Developer/`).
   - Exported x86-64/ARM64 patches in `patches/` and `arm64/docs/` derived from this tree remain subject to those upstream component licenses.
   - `tools/prepare-mac-v80-backport.py` is a legacy x86-64 Monterey generator that is not used by the Pi 5 build. It embeds a header template and source fragments derived from XNU `security/mac_policy.h`, `mac_base.c` and `mac_internal.h` (Copyright Apple Inc., with FreeBSD TrustedBSD MAC Framework portions). The script and its output, `patches/monterey-mac-v80-initial.patch`, are under `APSL-2.0`, as its header states.

2. **ravynOS EFI Loader / EDK2 (`src/efiloader`, branch `macos-bringup`)**
   - Upstream repository: `https://github.com/ravynsoft/efiloader.git`
   - Pinned base commit: `05c194f2a59f582f0ffcf3c68bcd86a982de80c5` (`main`)
   - License: `BSD-2-Clause-Patent` (see `License.txt` in `src/efiloader`), with host unit tests (`MdeModulePkg/Application/Loader/tests/`) carrying SPDX/MIT notices where noted.
   - Restored Python build tools (`BaseTools/Source/Python/build/{__init__.py,build.py,buildoptions.py,BuildReport.py}`) were sourced from `https://github.com/tianocore/edk2` tag `edk2-stable202602` under EDK2's `BSD-2-Clause-Patent` license; exact git blob SHAs are recorded in `src/efiloader/BaseTools/Source/Python/build/EDK2_PROVENANCE.json` (copied from `logs/edk2-build-source.json`).
   - Exported `patches/efiloader-vmware.patch` remains subject to the upstream EFI loader / EDK2 license.

## Upstream Patches Exported in This Repository

3. **QEMU (`arm64/docs/qemu-*.patch`, including `arm64/docs/qemu-pi5-core-recovery-disk.patch`)**
   - Upstream repository: `https://github.com/qemu/qemu.git`
   - Pinned base commit: `4fc49f46dc95d4a27de2509e7fceb2931e91faeb` (`Update version for 11.1.2 release`)
   - License: GNU General Public License, version 2 or later (`GPL-2.0-or-later`) / QEMU `COPYING` (`GPL-2.0`). Specifically:
     - `hw/arm/virt.c` (Copyright Linaro Limited): GNU General Public License, version 2 or later (`GPL-2.0-or-later`).
     - `hw/display/ramfb.c` (Copyright Red Hat, Inc. 2017, Gerd Hoffmann): GNU GPL, version 2 or later (`GPL-2.0-or-later`).
     - `hw/display/ramfb-standalone.c` and `include/hw/display/ramfb.h`: governed by QEMU's top-level `COPYING` (`GPL-2.0`).

4. **hfsprogs (`arm64/docs/hfsprogs-host-source.patch`)**
   - Upstream repository: `https://github.com/Artoria2e5/hfsprogs.git` (derived from Apple `diskdev_cmds-332.14` and Debian/Gentoo patches)
   - Pinned base commit: `8caed30fc3609537ecf5f5ebcccf10509ac7d8f2` (`Update README`)
   - License: Apple Public Source License Version 2.0 (`APSL-2.0`, per `debian/copyright`; Copyright Apple Computer Inc.).
   - `arm64/docs/hfsprogs-host-source.patch` is tracked in this repository under `APSL-2.0`, while the full `arm64/src/hfsprogs/` source checkout remains excluded locally.

## Local-Only Excluded Checkouts & Proprietary Assets

5. **Untracked Third-Party Checkouts & Apple Media (Kept Local Only)**
   - The full source/vendor checkouts under `arm64/src/` (`corecrypto-apple`, `hfsprogs`, `libdmg-hfsplus`, `libtomcrypt`, `lzfse-apple`) and `tools/vendor/` (`ipsw`, `neoaa`), as well as `arm64/tools/qemu-source/`, are kept locally outside Git history under their own upstream licenses (`arm64/docs/libdmg-hfsplus-host-source.patch` and `arm64/docs/libtomcrypt-host-source.patch` are 0-byte placeholders).
   - All compiled probe binaries (`build/*probe*`), generated kernels, disk images (`*.raw`, `*.img`, `*.vmdk`, `*.qcow2`), and extracted/downloaded Apple macOS media (Catalina `19H2`, Monterey `21H1320`, Big Sur `20G165` IPSW/DMG/kexts/dyld caches) are strictly excluded from Git and remain governed locally by Apple's macOS Software License Agreements.

6. **Mesa 3D Graphics Library (`drivers/v3d71/metal/v3d_packet_v71_pack.h`, `drivers/v3d71/metal/cle/v3d_packet_helpers.h`, and `malum-air2v3d` Broadcom V3D/NIR backend linkage)**
   - Upstream repository: `https://gitlab.freedesktop.org/mesa/mesa`
   - License: MIT License (Copyright Broadcom / Intel / Mesa contributors).
   - Generated V3D 7.1 CLE packet packing headers (`v3d_packet_v71_pack.h`, `v3d_packet_helpers.h`) and offline QPU shader generation (`drivers/v3d71/metal/shaders/compile.cpp`, `malum-air2v3d`) use Mesa's MIT-licensed Broadcom V3D 7.1 compiler and CLE definitions.

## Realtek RTL8125 register definitions (OpenBSD `rge`)

`drivers/experimental/rk3588/rk3588_rtl8125_proto.hpp` and `drivers/experimental/rk3588/rk3588_rtl8125.cpp`
use Realtek RTL8125 MMIO register offsets, CSI/OCP indirect access definitions, and descriptor bit layouts
from OpenBSD's `sys/dev/pci/if_rgereg.h` and `sys/dev/pci/if_rge.c` under the ISC license:

> Copyright (c) 2019, 2020, 2025, 2026 Kevin Lo `<kevlo@openbsd.org>`
>
> Permission to use, copy, modify, and distribute this software for any purpose with or without fee is hereby
> granted, provided that the above copyright notice and this permission notice appear in all copies.
>
> THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES WITH REGARD TO THIS SOFTWARE
> INCLUDING ALL IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
> ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES WHATSOEVER RESULTING FROM LOSS OF
> USE, DATA OR PROFITS, WHETHER IN AN ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
> OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.

The legacy 16-byte DMA descriptor layout (`struct rl_desc`) and RX/TX command/status bit definitions
in `drivers/experimental/rk3588/rk3588_rtl8125_proto.hpp` match OpenBSD's `sys/dev/ic/rtl81x9reg.h`
(SHA-256 `a3191a36010626ce26befa1faedc622d6d42b4fc3cc051b4fa03796c1b8c9f61`) and `sys/dev/ic/re.c`
(SHA-256 `33f61206e33a76dbf7677ff92547f9fabe6d33e73bcd87565626fd5466b7a036`) under Bill Paul's
four-clause BSD license:

> Copyright (c) 1997, 1998-2003 Bill Paul `<wpaul@windriver.com>`. All rights reserved.
>
> Redistribution and use in source and binary forms, with or without modification, are permitted provided
> that the following conditions are met:
> 1. Redistributions of source code must retain the above copyright notice, this list of conditions and
>    the following disclaimer.
> 2. Redistributions in binary form must reproduce the above copyright notice, this list of conditions and
>    the following disclaimer in the documentation and/or other materials provided with the distribution.
> 3. All advertising materials mentioning features or use of this software must display the following
>    acknowledgement: This product includes software developed by Bill Paul.
> 4. Neither the name of the author nor the names of any co-contributors may be used to endorse or promote
>    products derived from this software without specific prior written permission.
>
> THIS SOFTWARE IS PROVIDED BY Bill Paul AND CONTRIBUTORS ``AS IS'' AND ANY EXPRESS OR IMPLIED WARRANTIES,
> INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
> PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL Bill Paul OR THE VOICES IN HIS HEAD BE LIABLE FOR ANY DIRECT,
> INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
> PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA OR PROFITS; OR BUSINESS INTERRUPTION)
> HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING
> NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
> POSSIBILITY OF SUCH DAMAGE.

## License map for scanners

[`REUSE.toml`](REUSE.toml) records the license of every tracked file that is not
MIT, in the [REUSE](https://reuse.software/spec-3.3/) format, so that license
scanners can tell those files apart from the MIT sources. Its entries use
`precedence = "override"`, so the license and copyright notices quoted inside a
patch's context lines do not change the result. Summary:

| Files | SPDX license expression |
|---|---|
| `patches/*.patch`, `arm64/docs/*.patch` (ravynOS / XNU / Apple kexts / plktool / hfs / `kcdata.py`), unless listed below | `APSL-2.0` |
| `patches/ravynos-drivers-build.patch` | `APSL-2.0 AND APSL-1.1` |
| `patches/ravynos-macos-bringup-xnu.patch` | `APSL-2.0 AND APSL-1.1 AND MIT` |
| `patches/shared-region-fixes-and-attribution.patch` | `APSL-2.0 AND MIT` |
| `arm64/docs/qemu-pi5-core.patch`, `arm64/docs/qemu-recovery-pl050.patch` | `GPL-2.0-or-later` |
| `arm64/docs/qemu-pi5-ramfb.patch`, `arm64/docs/qemu-pi5-core-recovery-disk.patch` | `GPL-2.0-or-later AND GPL-2.0-only` |
| `arm64/docs/hfsprogs-host-source.patch` | `APSL-2.0` |
| `patches/efi-native-nvram-20261025.patch` | `BSD-2-Clause-Patent` |
| `patches/efiloader-vmware.patch` | `BSD-2-Clause-Patent AND MIT` |
| Patches to this repository's own probe kext and tools, and the two empty host-source placeholders | `MIT` |
| `tools/prepare-mac-v80-backport.py` | `APSL-2.0` |
| `drivers/v3d71/metal/mesa/patches/*.patch`, `drivers/v3d71/metal/drm-xnu/mesa-patches/*.patch` (Mesa, applied at build time) | `MIT` |
| `drivers/experimental/mali-g610/metal/mesa-patches/*.patch` (Mesa, applied at build time), `drivers/experimental/mali-g610/metal/air.patch` | `MIT` |
| `drivers/experimental/mali-g610/metal/drm/` without `malum_drm_chain.c` and `.h` | `BSD-2-Clause-Patent` |
| `boards/raspberry-pi-5/boot/rpi5/syscnt.patch` (TF-A, applied at build time) | `BSD-3-Clause AND MIT` |
| `boards/raspberry-pi-5/types/MalumTypes.bundle/Contents/Resources/RaspberryPi5.icns` (render from Raspberry Pi 5 3D model) | `MIT` |
| `malum-bmc/wiring-diagram.png`, `malum-bmc/wiring-diagram-basic.png`, `malum-bmc/j2-power-button.png` (renders of the same model and of a Pico WH built from Raspberry Pi's Pico W design files, whose datasheet permits use, copying and modification for any purpose; desk texture and light from Poly Haven, CC0; wires and labels are ours) | `MIT` |
| `drivers/bcm2712/pcie_bringup_bcm2712.cpp`, `.hpp` (built into the Pi 5 kext) | `MIT AND ISC AND BSD-2-Clause-Patent` |

Of these, only the Mesa and TF-A patches and the PCIe start-up feed a Pi 5 build. The rest are legacy
x86-64 and QEMU bring-up records.

Files with their own `SPDX-License-Identifier` header, such as
`boards/raspberry-pi-5/boot/rpi5/rpi5_setup.c` (`BSD-3-Clause AND MIT`), keep it. Everything else
is MIT under `LICENSE`. The repository does not carry a `LICENSES/` directory, so it
is not yet fully REUSE-compliant. `tests/test_notices.py` checks that `REUSE.toml`
covers every tracked patch and names only files that exist.

## RK3588 display

`drivers/experimental/rk3588/rk3588_hdmi_hw.hpp` adapts display setup and DDC from
edk2-rk3588 under [BSD-2-Clause-Patent](licenses/experimental/BSD-2-Clause-Patent.txt).
Malum additions are MIT. The combined file is marked `BSD-2-Clause-Patent AND MIT`.
The source files are from commit `bc21dd8f263bf053d5eca18894767fd27966637d` of
https://github.com/edk2-porting/edk2-rk3588 and have these SHA-256 digests.

    4b4ff13ad889f3946aa320a7c07568cb5768ac6f0a7310c8c3f04e949321a8db  DwHdmiQpLib.c
    f3d9bc3990f00bedbd5ddff7439ac6f4ae4ef6e46852c4c6d1391f6fa70e0d37  Vop2Dxe.c
    c9ac1c257497f99d21a53f161b126b6900e410701099593310bb5af087539f84  DwHdmiQpLib.h
    6565c721d33026569440f6e80df4a30cbb6eb003d54605b45d7173b3c8667156  Vop2Dxe.h
    d3a9458e1ca4f442692c745122f47916214b8161287bbe2db9be8d2d2ea0d94a  Vop2Regs.h

## RK3588 DWC3 USB 3.0 register definitions

`drivers/experimental/rk3588/rk3588_usb3_proto.hpp` takes its DWC3 global register offsets and
bit fields (`DWC3_IP_ID`, `DWC3_1_IP_ID`, `DWC3_GCTL`, `DWC3_GUCTL1`, `DWC3_GSNPSID`,
`DWC3_GUSB2PHYCFG0`, `DWC3_GUSB3PIPECTL0`) from FreeBSD's `sys/dev/usb/controller/dwc3/dwc3.h`
(BSD-2-Clause, SHA-256 `af4532925e8721558927764e0ee0e7acea71c85ebadb64f3faebf2cacd23e5b3`).
Malum additions are MIT; the combined file is marked `MIT AND BSD-2-Clause`.

```text
Copyright (c) 2019 Emmanuel Vadot <manu@FreeBSD.Org>

Redistribution and use in source and binary forms, with or without
modification, are permitted provided that the following conditions
are met:
1. Redistributions of source code must retain the above copyright
   notice, this list of conditions and the following disclaimer.
2. Redistributions in binary form must reproduce the above copyright
   notice, this list of conditions and the following disclaimer in the
   documentation and/or other materials provided with the distribution.

THIS SOFTWARE IS PROVIDED BY THE AUTHOR AND CONTRIBUTORS ``AS IS'' AND
ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
ARE DISCLAIMED.  IN NO EVENT SHALL THE AUTHOR OR CONTRIBUTORS BE LIABLE
FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
SUCH DAMAGE.
```
