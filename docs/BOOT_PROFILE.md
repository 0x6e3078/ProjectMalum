# Raspberry Pi 5 Boot Profile & < 200 s Plan (`BOOT_PROFILE.md`)

Phase 1.E host-side boot waterfall, Top 15 stalls by time, and 3-boot median stacking plan
targeting `boot2_s < 200 s` on Raspberry Pi 5 (macOS 27.2.1 `26B131`).

> **Honesty / Status Notice:** All figures below come from existing 2026-12-16 Pi 5 UART logs
> (`desk-uart-20261216-*.log`) and host-side code analysis. Stacked 3-boot median Pi runs on
> `perf/boot-200s` are **PENDING** hardware execution by the Pi driver via `scripts/pi_bench.sh`.

## 1. End-to-End Timestamp Waterfall (Firmware -> Kernel -> launchd -> loginwindow -> Desktop)

Parsed with `scripts/boot_timeline.py` and `scripts/boot_profile.py` across four representative
2026-12-16 Pi 5 multi-user desktop boots:

| Run Log | Image | `boot2_s` | FW last | `vpks` first (loginwindow/swap #0) | `hook_s` (`m0->m1`) | APFS unclean | Eth autoneg TO |
|---|---|---:|---:|---:|---:|---:|---|
| `desk-uart-20261216-020310.log` | `adopt_1_multi` | 305.0 s | 27.35 s | 73.95 s | 209 s | 6 | True |
| `desk-uart-20261216-162034.log` | `p2_gpu` | 289.6 s | 27.19 s | 74.26 s | 190 s | 6 | True |
| `desk-uart-20261216-141649.log` | `space_p5_bootcuts` | 245.4 s | 27.19 s | 73.87 s | 146 s | 6 | False |
| `desk-uart-20261216-121552.log` | `part1_p16` (PSCI reboot) | 229.8 s | 34.08 s | 74.49 s | N/A | 8 (6 -> 2 on reboot) | True |

### Detailed Waterfall (`desk-uart-20261216-141649.log`, `boot2_s = 245.4 s`)

| # | Phase | Time Window | Duration | % of `boot2_s` | Anchors / Evidence |
|---:|---|---|---:|---:|---|
| 1 | Pi 5 EEPROM + DHCP/TFTP discovery | `0.00 -> 16.35 s` | 16.35 s | 6.7% | L13: `16.35 MESS: boardrev d04170` |
| 2 | Firmware config/DTB/EDID fetch | `16.35 -> 17.32 s` | 0.97 s | 0.4% | L14–L97: `config.txt`, `bcm2712-rpi-5-b.dtb`, `cmdline.txt`, `armstub8-2712.bin` |
| 3 | TFTP 24.19 MiB kernel image transfer | `17.32 -> 24.59 s` | 7.27 s | 3.0% | L97–L101: `24186959` B @ `3.17 MiB/s` |
| 4 | Firmware network teardown & OS handoff | `24.59 -> 27.19 s` | 2.60 s | 1.1% | L105: `27.05 Stopping network` -> `27.19` handoff |
| 5 | Stage-1 relocator + EL2 + early XNU + `malum-kext` | `27.19 -> ~29.0 s` | ~1.8 s | 0.7% | L156 `pmap_startup=20511 us`, L364–L520 Stages 1..8c -> `IOFindBSDRoot` |
| 6 | `IOFindBSDRoot` + APFS + `launchd` -> `loginwindow` / `swap #0` | `~29.0 -> ~101.1 s` (`up_sec=69..74 s`) | ~72.1 s | 29.4% | L565 `Macintosh HD`, L571 `/sbin/launchd`, L1415 `loginwindow`, L1430 `[MALUM-IOMFB] swap #0`, `vpks=73.87 s` |
| 7 | Desktop startup, daemon contention, GPU warmup & bench hook | `up_sec=69 -> 215 s` | 146.0 s | 59.5% | `m0_start` (`load 26.39`) -> `m1_end` (`load 476.97 181.24 72.29`), 6 IOMFB windows |

> Note: On baseline `020310.log` (`305.0 s`) and `162034.log` (`289.6 s`), Phase 7 alone
> consumed `190–209 s` (65–68% of `boot2_s`), and on worst-case runs (`085114.log`, `120343.log`,
> `135225.log`) runaway daemon contention pushed `hook_s` to `526–568 s` (`boot2_s = 660–669 s`).

## 2. Top 15 Stalls by Time

Ranked from highest to lowest wall-clock impact across existing Pi 5 logs and kext/userspace
audits:

| Rank | Stall | Measured / Est. Cost | Phase | Evidence / Root Cause | Owning Branch / Mitigation |
|---:|---|---:|---|---|---|
| 1 | `imagent` runnable-thread storm (386–396 `R` threads, ~240% CPU) | **60–350 s** (drives `boot2_s` variance 245->669 s) | Desktop / Userspace | `desk-20261215-153618-load.txt` (`loadavg 663.47`, `r 396 imagent`); starves `hook.sh` and desktop | `feat/daemon-diet` (`imagent` in tier 1) |
| 2 | `malum_gpud` cold GPU pipeline warmup (AIR->NIR + V3D QPU compile for 155 pipelines) | **~49.0 s** (cold first desktop) | Desktop / GPU | `GEMINI_ROUND3.md` 1.C `warm-cache` & `docs/GPU-PIPELINE-CACHE.md` | `perf/pipeline-cache` (warm disk cache / prebuilt cache in image) |
| 3 | `VTDecoderXPCService` / `WallpaperAerialsExtension` animated wallpaper decode (~85–115% CPU) | **20–45 s** (CPU contention) | Desktop / Userspace | `desk-20261215-153618-load.txt` (`VTDecoderXPCService` 109.4% CPU) | `feat/daemon-diet` + static wallpaper / disable aerials |
| 4 | Apple Silicon ML / Continuity / iCloud background daemons (`rapportd`, `duetexpertd`, `intelligenceflowd`, `mediaanalysisd`, `photoanalysisd`, `hybridsearchd`) | **15–40 s** (CPU & I/O contention) | Desktop / Userspace | `docs/DAEMON-DIET.md` & `desk-20261215-154356-load.txt` (`hybridsearchd 49.8%`) | `feat/daemon-diet` (`malum-quiet.sh` / image-time `IDLE_DAEMONS`) |
| 5 | Pi 5 EEPROM + DHCP/TFTP netboot discovery | **16.3–23.1 s** | Firmware | `16.35 MESS: boardrev d04170` (every netboot) | Bench-only (local SD/NVMe boot avoids all ~27 s netboot) |
| 6 | APFS + `launchd` cold root/cryptex/BaseSystem mount & service fan-out | **~15–25 s** (within 72 s `up_sec`) | APFS / launchd | 10 APFS mounts (`Macintosh HD`, `Preboot`, `VM`, `Update`, `xART`, `iSCPreboot`, `Hardware`, `Data`, `SystemCryptex`, `Base System`) | Image-time daemon pruning + NVMe root (when attached) |
| 7 | TFTP 24.2 MiB kernel transfer (~3.17 MiB/s) | **7.1–7.5 s** | Firmware | `17.32 -> 24.59 s` (`24186959` B) | Bench-only (local boot eliminates; TFTP blocksize/windowsize in EEPROM) |
| 8 | APFS unclean-unmount journal replays (6x per hard BMC power-cycle) | **~3.0–6.0 s** | APFS / Storage | 6x `nx_mount:1508: reloading after unclean unmount` on `disk0s{3,4,5}` + synthesized containers | `fix/psci-shutdown` (reduces 6 -> 2) + SDHCI `blk_doSynchronizeCache` barrier |
| 9 | Firmware post-TFTP network teardown & handoff | **2.60 s** | Firmware | `24.59 TFTP complete -> 27.05 Stopping network -> 27.19` | Pi 5 EEPROM firmware |
| 10 | Serial UART log churn (`219–345` AMFI LCV + `234–738` AppleVPKeyStore errors) | **~1.2–2.0 s** | Userspace / UART | 115200 baud synchronous serial output during early userspace | Non-enforcing; quiet serial / reduce verbose boot-args when not debugging |
| 11 | Ethernet PHY synchronous auto-negotiation timeout spin | **1.00 s** | `malum-kext` (Stage 5) | `eth_rp1_macb.cpp`: `wait_us_until(1000000u)` timed out 100% of boots | **Fixed** on `perf/boot-cuts`, `perf/boot-time`, and `perf/boot-200s` (`423251c`) |
| 12 | Post-Stage-8 `ravyn::udelay(300000u)` busy-spin | **0.30 s** | `malum-kext` (entry) | `malum_pi5_entry.cpp`: obsolete holdover before `IOFindBSDRoot` | **Fixed** on `perf/boot-time` and `perf/boot-200s` (`be00c07`) |
| 13 | PCIe1 empty-slot link training wait | **0.20 s** | `malum-kext` (Stage 2b) | `pcie_bcm2712.cpp`: blind 100 ms sleep + 100 ms poll when no NVMe HAT present | **Fixed** on `perf/boot-cuts` and `perf/boot-200s` (`b93eb88`: 200->100 ms default, 0 ms with `malum_nvme=0`) |
| 14 | `sdio_bcm2712.cpp` `WL_REG_ON` + `eth_rp1_macb.cpp` GPIO32 reset busy-spins | **0.325 s** CPU-0 stall (`170 ms + 155 ms`) | `malum-kext` (Stages 5 & 7) | `udelay()` stalled CPU 0 while APFS/USB/IOMFB threads were runnable | **Fixed** on `perf/boot-time` and `perf/boot-200s` (converted to cooperative `kpi_IOSleep`) |
| 15 | SDHCI 8 MiB sequential read boot self-benchmark | **~0.096 s** (higher on slower cards) | `malum-kext` (Stage 2) | `sdhci_bcm2712.cpp`: 16x512 KiB ADMA2 reads every boot | **Fixed** on `perf/boot-time` and `perf/boot-200s` (`malum_sd_bench=0` default) |

## 3. Host-Side Stacked Kext Branch (`perf/boot-200s`)

Branch `perf/boot-200s` (worktree `/mnt/build/ProjectMalum/wt-r3-boot200`, branched from `origin/main`
`1bdb015`) stacks all host-side kext boot cuts and timing instrumentation cleanly in atomic commits:

1. `perf(eth)`: drop 1 s synchronous PHY auto-neg spin, yield 155 ms GPIO32 reset to `kpi_IOSleep`,
   poll PHY at 200 ms while negotiating (`link::poll_interval_us()`).
2. `perf(pcie)`: shorten empty-slot PCIe1 link wait (`200 ms -> 100 ms`, preserving 100 ms CEM
   `T_pvperl` when a device trains) and add `malum_nvme=0` opt-out.
3. `perf(boot)`: drop obsolete 300 ms post-Stage-8 `udelay`, default `malum_sd_bench=0` (~96 ms),
   convert 170 ms `WL_REG_ON` `udelay` to `kpi_IOSleep`, add `[RAVYN-PI5] Boot timings (ms): ...`
   UART telemetry and `BootInitMs` on `RavynPi5Status`.
4. `scripts/boot_timeline.py` + `scripts/boot_profile.py` + `docs/BOOT_PROFILE.md`: waterfall,
   stall ranking, and 3-boot median comparison table generator.

## 4. Pi Driver 3-Boot Median Bench Plan (Target: `boot2_s < 200 s`)

Run **3 cold boots per configuration** via `scripts/pi_bench.sh` (reporting median `boot2_s` and
run IDs). Parse all groups together with `scripts/boot_profile.py --group ...`:

| Step | Configuration / Branch | Expected Delta vs `main` (245–290 s) | 3-Boot Run IDs | Median `boot2_s` | Status |
|---:|---|---:|---|---|---|
| 0 | `main` (`1bdb015`) baseline | 0 s (reference) | *PENDING* | *PENDING* | PENDING |
| 1 | `perf/boot-cuts` alone | -1.1 to -1.2 s kext (+ faster link-up) | *PENDING* | *PENDING* | PENDING |
| 2 | `perf/boot-time` alone | -1.4 s kext + stage timing telemetry | *PENDING* | *PENDING* | PENDING |
| 3 | `perf/boot-200s` alone (stacked kext cuts) | -1.5 to -1.6 s kext (or -1.7 s with `malum_nvme=0`) | *PENDING* | *PENDING* | PENDING |
| 4 | `feat/daemon-diet` alone (with `imagent` in tier 1) | -50 to -120 s (eliminates 400–660 loadavg storm) | *PENDING* | *PENDING* | PENDING |
| 5 | `perf/pipeline-cache` alone (warm boot #2/#3) | -35 to -45 s (skips ~49 s cold GPU pipeline warmup) | *PENDING* | *PENDING* | PENDING |
| 6 | **Full Stack** (`perf/boot-200s` + `feat/daemon-diet` + warm `perf/pipeline-cache` + clean PSCI reboot) | **-90 to -160 s -> target ~130–185 s (< 200 s)** | *PENDING* | *PENDING* | PENDING |

### Exact Analysis Command After Pi Runs

```bash
python3 scripts/boot_profile.py \
  --group main=run_main_1.log,run_main_2.log,run_main_3.log \
  --group boot-cuts=run_bc_1.log,run_bc_2.log,run_bc_3.log \
  --group boot-time=run_bt_1.log,run_bt_2.log,run_bt_3.log \
  --group boot-200s=run_b200_1.log,run_b200_2.log,run_b200_3.log \
  --group daemon-diet=run_dd_1.log,run_dd_2.log,run_dd_3.log \
  --group pipeline-cache=run_pc_1.log,run_pc_2.log,run_pc_3.log \
  --group stacked=run_stk_1.log,run_stk_2.log,run_stk_3.log
```
