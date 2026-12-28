# Project Malum — Engineering Execution Ledger

This ledger tracks verified engineering milestones, reproducible validation evidence (explicitly separating host/CI checks from physical Raspberry Pi 5 silicon validation), prioritized security and architecture backlog items, and key Architecture Decision Records (ADRs).

---

## 1. Quality Infrastructure & Portability Audit (`qa/engineering-foundation`)

| Audit Item | Baseline State | Action Taken | Verification |
|---|---|---|---|
| Root engineering instructions | Missing | Added [`AGENTS.md`](../AGENTS.md) | Tracked |
| Governance & security disclosure | Missing | Added [`CONTRIBUTING.md`](../CONTRIBUTING.md), [`SECURITY.md`](../SECURITY.md), [`.github/CODEOWNERS`](../.github/CODEOWNERS), [`.github/PULL_REQUEST_TEMPLATE.md`](../.github/PULL_REQUEST_TEMPLATE.md), [`.github/FUNDING.yml`](../.github/FUNDING.yml) | Tracked |
| Shared formatting configs | Missing | Added `.editorconfig`, `.clang-format` (C/C++/ObjC), `pyproject.toml` (`ruff`) | Enforced in `./scripts/check.sh` |
| Hardcoded host/scratch paths | 15 active files contained personal host/build paths | Replaced with repo-relative paths and environment overrides (`MALUM_WORK_DIR`, `MALUM_KC_REF`, `MESA_BUILD_DIR`, `BUILD_DIR`); enforced by `scripts/audit_repo.py` | `./scripts/check.sh` (`[AUDIT] PASS`) |
| Stale pre-rename build refs | `malum_pack.py` & `boot_vma2_qemu.py` referenced `vma2_el2.{S,c}` | Updated to `malum_el2.{S,c}`; guarded in `scripts/audit_repo.py` | `./scripts/check.sh` |
| `NDEBUG`-elided C++ tests | `drivers/v3d71/air2v3d/tests/test_air2v3d.cpp` used bare `assert()` under `-DCMAKE_BUILD_TYPE=Release` | Replaced with always-active `MALUM_CHECK()`; guarded in `scripts/audit_repo.py` & `tests/test_repo_portability.py` | `./scripts/check.sh` |
| EL2 RWX linker segment warning | Default linker layout produced an RWX `PT_LOAD` segment | Added canonical `boards/raspberry-pi-5/boot/malum_el2.ld` separating `R E` / `RW` `PHDRS` + CPU0 `.bss` zero-loop + `-Wl,--fatal-warnings` + `readelf -lW` zero-RWX assertion | `./scripts/check.sh` & CI |
| Proprietary-free CI builds | `malum-kext` required Apple kernelcache to link | Added `--synthetic` mode in `core/kext/gen_vma2_kpi.py` and `--synthetic-kpi --compile-only` in `core/kext/build_malum_kext.py` (refuses to emit deployable `.bin`/`.elf`) | `clang++ --target=aarch64-none-elf -std=c++20 -Wall -Wextra -Werror` passes cleanly |
| Automated CI & host tests | Missing from tracked tree | Added `scripts/check.sh` (8 stages), `tests/` (host unit and mutation tests), and `.github/workflows/ci.yml` (`ubuntu-24.04`: `host-verify` + cached LLVM/Mesa `air2v3d-ctest`) | Live GitHub Actions CI green |

---

## 2. Verified Milestones & Evidence Boundary

### A. Host / CI Verified (No Proprietary Apple Binaries Required)

Command: `MESA_SRC_DIR=... MESA_BUILD_DIR=... ./scripts/check.sh`

- `scripts/audit_repo.py`: scans all tracked files for Mach-O/IPSW/DMG/metallib/kernelcache artifacts and secrets, plus generalized private workstation paths, misplaced shebangs, stale `vma2_el2` paths, and bare `assert()` in `drivers/v3d71/air2v3d/tests/`.
- `git diff --check`, `ruff check`, and `clang-format --dry-run --Werror`: enforce clean whitespace, Python linting, and C/C++/ObjC formatting on changed ranges.
- `python3 -m unittest discover -s tests -v`: host unit and mutation tests, including `core/kernel/malum_xlate.py`, `core/kext/gen_vma2_kpi.py`, `scripts/audit_repo.py` negative mutation checks, and active Python syntax compilation.
- Freestanding AArch64 EL2 build (`aarch64-linux-gnu-gcc -ffreestanding -nostdlib -Os -Wall -Wextra -Werror -mcpu=cortex-a76 -Wl,--build-id=none -Wl,--fatal-warnings`): verifies Pi 5 (`-DTARGET_PI5`, `8,296 B <= 10,944 B`) and QEMU (`7,720 B <= 10,944 B`) with zero RWX `PT_LOAD` segments.
- Freestanding C++20 `malum-kext` cross-compile (`clang++ --target=aarch64-none-elf -std=c++20 -Wall -Wextra -Werror --synthetic-kpi --compile-only`): verifies the freestanding drivers compile cleanly.
- `malum-air2v3d` CMake + CTest (`test_air2v3d`): validates AIR -> NIR -> V3D 7.1.7 QPU lowering and negative IR diagnostics across LLVM 18–23.

### B. Physical Raspberry Pi 5 Silicon Verified (`BCM2712` + `RP1`, macOS 27.2.1 `26B131`)

> Note: Physical hardware tests require a user-supplied macOS 27.2.1 (`26B131`) root volume and physical Raspberry Pi 5 (8 GB) attached to the `malum-bmc` harness. These runs are not executed in GitHub Actions CI.

| Milestone | Hardware Target & Conditions | Observed Measurements |
|---|---|---|
| Pure-EL1 Boot & Aqua Desktop (Boot 65) | Pi 5 8 GB, `BCM2712` 4× Cortex-A76, `V3D 7.1.7` @ 1.0 GHz, `1920×1080` swapchain | `WindowServer`, `Finder`, `Dock`, `WallpaperAgent` live with `0` crashes in capture run; `sel=8` & `sel=11` HW GPU active |
| V3D 7.1.7 3D / Compute / TFU (Boots 65 & 77) | Pi 5 8 GB, `V3D 7.1.7` 16-QPU @ 1.0 GHz, 3,276 tris/frame indexed + 16× aniso TMU | `226.3 FPS` (`314.5 HW-FPS`) @ 720p; `115.8 FPS` (`139.0 HW-FPS`) @ 1080p; `123.2 GFLOPS` FP32 CSD (96.25% of `128.0 GFLOPS` silicon peak); `2,998–3,435 MB/s` TFU blit |
| SDHCI UHS-I SDR104 (Boots 66–78) | BCM2712 SDHCI, 200 MHz + `CMD19` tuning + 64-bit ADMA2 `512 KiB` + Auto-`CMD23` | `82–83 MiB/s` sustained APFS root reads |
| RP1 Cadence GEM Gigabit `en0` (Boots 74 & 77) | RP1 `0x1c00100000`, `BCM54213PE PHY@1`, 512/512 uncached rings, `RC_BAR4` 64 GiB DMA, HW TX/RX CSUM | `920.5 Mbps` RX / `864.9 Mbps` TX; `117.8 µs` min / `127.8 µs` p50 TCP RTT; `0.000%` loss (`0` retransmits over `134.3 MB`); `509 MB` CLT packages transferred to APFS in `14.4 s` (`~35.3 MB/s`) |
| EL2 `WFE` Fast-Path (Boot 74) | `malum_el2.c`: `0 µs` EL0/IRQ-enabled `WFE`, `5 µs` cap on EL1 IRQ-masked `WFE` | Cross-process `pipe` ping-pong reduced from `560.8 µs/rt` to `17.2 µs/rt` (`32.6×` speedup) |
| Stage 1 & Milestone B v2 Single-User + SAXPY (Boot 77, `feat/milestone-b-v2`) | Pi 5 8 GB, AMFI strictly enforcing (TrustCache CDHash `76686e5f...`), all 10 Milestone B v2 drivers | Single-user shell in `82.5 s`, `0` panics; `pi5_v3d_3d_game_saxpy` `exit 0`, `0/262,144` mismatches (`474.0 µs`, `csd_job_delta=1`, `amfi_lines=[]`; the trust-cached binary `76686e5f...` predates the bit-exact check, so this run compared with a `1e-3` tolerance); `en0` `<1 ms` RTT / `0%` loss; `xHCI0`+`xHCI1` online; `[PI5-DISP]` EDID probe OK; `[PI5-NVME]` clean link-down exit (`status=0x0001e08f`, no SSD attached) |
| Milestone B v2 Multi-User Aqua Desktop (Boots 78 & 79, `feat/milestone-b-v2`) | Pi 5 8 GB, `kernel_2712.malum_b2_multi.img`, headless `1280×720` capture | Live Aqua Desktop in `98.9–119.0 s`, `0` panics; `WindowServer` (`sel=8/9/10`), `Finder`, `Dock`, `WallpaperAgent` active; `MalumPi5EtherCtrl` advertises `IOLinkStatus=3` / `IOLinkSpeed=1000000000` |
| Native On-Device Apple macOS 27 Toolchain & App Build (Boot 79) | Official Apple Command Line Tools (`142-50405`: `Apple clang 21.0.0`, `Apple Swift 6.4.2`, `MacOSX27.2.sdk`) on Pi 5 APFS | Compiled, ad-hoc signed, and ran native ARM64 Swift (`SWIFT_EXIT=0`, `sum(1..1000)=500500`) and Objective-C (`METAL_INFO_EXIT=0`) binaries directly on Pi 5; compiled, bundled, ad-hoc signed, and launched `/Applications/MalumStudio.app` (PID 751, UID 501) on live Aqua Desktop |
| USB Mass Storage 3.2× Speedup & Native FSKit Mount (Boots 80–81, `feat/usb-perf-and-mount`) | Pi 5 8 GB, physical 64 GB USB 2.0 stick (`VID:PID=9129:1583`, GPT `disk5s1` 17.2 GB FAT32 + `disk5s2` 44.7 GB exFAT) | Multi-TRB 256 KiB cacheable DMA (`120 KiB` USB 2.0 / `256 KiB` USB 3.0 BOT chunks, SuperSpeed `MaxBurstSize`, adaptive event polling): raw read throughput increased **3.2×** from `9.49 MB/s` to **`30.34 MB/s`** (`64 MiB` in `2.21 s`), **SHA-256 bit-exact read determinism PASS** (`MATCH=1`), `0` panics; multi-user macOS 27.2.1 **auto-mounted `disk5s2` (`/Volumes/GRAMKIT`, 44.7 GB exFAT)** natively via Apple **FSKit (`com.apple.fskit.exfat.appex` + `lifs.kext`)** with live file listing verified |

### C. Hardware-Blocked / Not Yet Verified on Silicon

- **BCM2712 PCIe1 NVMe 1.4+ (`drivers/bcm2712/nvme_bcm2712.cpp`):** Implemented with proven `configure_bcm2712_inbound_dma()`, cache coherency sync around `IOMemoryDescriptor` DMA, `CSTS.CFS`/timeout reset recovery, HMB, SMART, and TRIM/DSM; host `-Werror` compiled and link-down path verified on Pi 5 (Boots 77–79), but live NVMe read/write I/O and APFS boot remain **hardware-blocked** until an M.2 PCIe HAT + NVMe SSD is physically attached to the test bench.
- **Physical HDMI Monitor EDID & Hot-Plug:** `vc_mailbox` EDID Block 0 DTD parser, `wait_vsync()`, and DPMS blanking are compiled and exercised on headless fallback; live EDID DTD negotiation and dual-HDMI hot-plug require a physical HDMI display attached to the bench Pi 5.
- **Physical USB Hub / Mass Storage / HID Peripherals:** `xhci_rp1.cpp` (`hc.lock` around Event Ring use, per-`(slot_id, ep_dci)` event matching, downstream Hub `EVALUATE_CONTEXT` + Route String enumeration, Stop/Reset Endpoint + Set TR Dequeue recovery, hot-unplug teardown including devices behind hubs) and `usb_storage_rp1.cpp` (64-bit `READ_CAPACITY_16`/`READ_16`/`WRITE_16`) are host-compiled and controller-verified (`xHCI0`+`xHCI1` online on Boots 77–79); sustained peripheral stress testing requires physical USB HID/hub/mass-storage devices plugged into the bench Pi 5.

---

## 3. Prioritized Security & Architecture Backlog

Tracked explicitly per `AGENTS.md §4` and `§2`:

### Completed in Stage 1 & Milestone B v2
- **Resolved — `IOAccelV3DUserClient` BO ownership, isolation, and 64-bit job validation (`drivers/v3d71/malum_v3d_service.cpp`, `v3d71_hw.cpp`):** Enforced per-client BO ownership, protected kernel OOM/framebuffer BOs from userspace free/use, freed client BOs on close, reset V3D SMS after failed/timed-out jobs, enforced 64-bit overflow-safe VA span validation and strict sync handle/count checks, and stopped leaking raw `fb.phys_addr` in `GET_FB_INFO`.
- **Resolved — EL1 shim page-table validation, corecrypto translation, and EL2 PSCI forwarding (`malum-xlate/`):** Added `AT S1E0R/W` translation checks before emulated user loads/stores, fixed `FJCVTZS` and GICv2 spurious IRQ handling, translated 11 previously missed corecrypto instructions, and forwarded PSCI `SYSTEM_OFF`/`SYSTEM_RESET` to firmware.
- **Resolved — Display teardown, `IOSurface` bounds, Clock bounds, Ethernet TX lock, and SD flasher safety:** Safe `IOLockFree` teardown and 64-bit `IOSurface` overflow checks in `display_bcm2712.cpp`; 64-bit clock clamping and thermal protection in `clock_bcm2712.cpp` (since removed); TX bounce lock in `eth_rp1_macb.cpp`; mandatory full-card `BLKZEROOUT` in `pi5_flash_apfs_to_sd.py`.

### Remaining Backlog
1. **P1 Compiler — Live on-device `malum-air2v3d` runtime pipeline (`drivers/v3d71/metal/` + `drivers/v3d71/air2v3d/`)**
   - Connect `malum-air2v3d` (`AIR -> NIR -> V3D 7.1.7 QPU`) into `malum-metal`'s runtime shader library loader so arbitrary third-party `.metallib` binaries compile on-device rather than relying on the built-in shader library.
2. **P1 Networking & Metal Polish — Multi-user `en0` auto-DHCP & third-party `MTLCreateSystemDefaultDevice()`**
   - Wire `IONetworkController` interface-up / `configd` activation so `en0` auto-acquires a DHCP lease on multi-user boot without requiring manual `ifconfig en0 up`.
   - Investigate why third-party ad-hoc CLI processes (`malum_swift_test` / `malum_metal_info`) see `MTLCreateSystemDefaultDevice() == nil` in multi-user mode while `WindowServer` and TrustCache binaries attach cleanly to `MalumV3DAccelerator`.
3. **P1 Bench Safety — `malum-bmc/host/` flashing & network helpers**
   - Add explicit target device identity checks and `--dry-run` support to `pi5_flash_apfs_to_sd.py`.
   - Keep `malum-bmc` HTTP/UDP bench scripts bound to explicit lab interfaces and documented as unauthenticated test tooling.
4. **P2 Maintainability — Incremental decomposition of >1,000-line handwritten files**
   - Current oversized handwritten files (tracked; do not split without functional motivation per `AGENTS.md §2`):
     - `drivers/v3d71/metal/plugin/` (split by responsibility; `desktop_encoder.inc`, `device.inc`, `command_buffer.inc`,
       `app_encoder.inc` and `desktop_air.inc` are still over 1,000 lines)
     - `drivers/bcm2712/sdhci_bcm2712.cpp`
     - `drivers/rp1/eth_rp1_macb.cpp`
     - `drivers/v3d71/v3d71_hw.cpp`
   - Exempt Mesa-generated file: `drivers/v3d71/metal/v3d_packet_v71_pack.h`.

---

## 4. Architecture Decision Records (ADRs)

### ADR-001: Pure-EL1 Execution (`HCR_EL2.VM = 0`)
- **Context:** Standard hypervisors incur Stage-2 page-table walk overhead and MMIO trap latency on every memory access and page fault.
- **Decision:** Keep Stage-2 translation permanently disabled (`HCR_EL2.VM = 0`) and run translated XNU and unmodified macOS userspace natively at EL1/EL0, using EL2 strictly as a minimal SMP/IRQ/WFE/PSCI trampoline (`<= 10,944 B`).
- **Consequences:** Native CPU/memory throughput; requires static `arm64e` -> ARMv8.2-A translation (`malum-xlate`) and explicit documentation that PAC rewriting is architectural compatibility rather than cryptographic pointer integrity.

### ADR-002: Differentiated EL2 `WFE` Fast-Path (`0 µs` / `5 µs`)
- **Context:** Trapping every `WFE` unconditionally caused `560.8 µs` IPC stalls, while disabling `HCR_EL2.TWE` completely hung XNU's `machine_idle()` (which executes `WFE` in EL1 with `SPSR.I = 1` expecting GIC-400 virtual IRQ wakeup).
- **Decision:** Return in `0 µs` for EL0 or IRQ-enabled `WFE` spinlocks, and cap EL1 IRQ-masked `WFE` waits at `5 µs` with GIC-400 relay check.
- **Consequences:** `32.6×` faster cross-process IPC (`17.2 µs/rt`) while preserving idle wakeup correctness.

### ADR-003: Consolidated BCM2712 Hole-Free 64 GiB `RC_BAR4` Inbound DMA (`malum_platform.hpp`)
- **Context:** Default PCIe inbound windows fragmented RAM above 4 GiB, and duplicating `RC_BAR4`/`UBUS_BAR4_REMAP` programming across PCIe2 (RP1 Ethernet/USB) and PCIe1 (NVMe) caused subtle size/remap divergences.
- **Decision:** Consolidate proven `configure_bcm2712_inbound_dma()` (`RC_BAR4=0x15` 64 GiB @ `0x10_0000_0000 -> Host 0x0`, `UBUS_BAR4_REMAP`, `SCB_ACCESS_EN`), `ScopedIoLock`, `UncachedDmaRegion`, `wait_us_until`, and overflow-checked 64-bit arithmetic in `drivers/bcm2712/malum_platform.hpp`.
- **Consequences:** Consistent, hole-free 64-bit DMA across RP1 Ethernet (`920.5 Mbps` RX / `864.9 Mbps` TX, `0.000%` loss) and PCIe1 NVMe without speculative abstraction layers.

### ADR-004: Synthetic KPI Mode for Proprietary-Free Host/CI Builds
- **Context:** Linking `malum-kext` normally extracts symbol addresses and IOKit vtable slots from a user-supplied macOS kernelcache, which cannot exist in CI or open-source checkouts.
- **Decision:** Provide `gen_vma2_kpi.py --synthetic` and `build_malum_kext.py --synthetic-kpi --compile-only` to emit deterministic stub addresses and verified macOS 27.2.1 slot indices for `-Wall -Wextra -Werror` cross-compilation while refusing to emit deployable binary artifacts.
- **Consequences:** Every PR and contributor can verify freestanding C++20 compilation without proprietary Apple files; real hardware images still require extracting KPIs from the user's own kernelcache.
