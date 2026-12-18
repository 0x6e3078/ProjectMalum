# Wi-Fi Throughput Analysis & Optimization Plan (`WIFI_PERF.md`)

**Target:** Raspberry Pi 5 onboard CYW43455 (BCM43455) SDIO2 Wi-Fi (`malum-kext/sdio_bcm2712.cpp` + `malum-kext/wifi_bcm43455.cpp`, contrasted with the `malum_wifi=native` path in `wifi_sdio_bcm2712.cpp`, `wifi_sdio_dat1.cpp`, and `cyw43455_link.cpp`).
**Baseline:** ~2 MB/s observed on Pi 5 vs >25 MB/s over RP1 Ethernet (see `GEMINI_ROUND3.md` §1.F).
**Goal:** >= 8 MB/s on Pi 5 via incremental `wifiexp/<name>` experiment branches.

> **Verification honesty note:** This analysis and the `wifiexp/sdio-perf` changes were audited against the source tree and verified on the Linux host (`scripts/check.sh`, including freestanding AArch64 kext cross-compile and `tests/test_wifi_sdio_perf.py`). **No physical Pi 5 bench has been run yet**; all throughput figures below are analytical/host-verified and await `scripts/pi_bench.sh` run IDs on hardware.

---

## 1. SDIO Clock & Bus Width (Actual vs. Hardware Maximum)

| Parameter | `sdio_bcm2712.cpp` (default BSD `en1`) | `wifi_sdio_bcm2712.cpp` (`malum_wifi=native`) | Hardware Max (RPi 5 CYW43455) |
| :--- | :--- | :--- | :--- |
| Host controller | BCM2712 SDIO2 (`0x10_0110_0000`) | BCM2712 SDIO2 (`0x10_0110_0000`) | BCM2712 SDHCI v3.0 |
| Bus width | **4-bit** (`CCCR 0x07 = 0x82`, `HOST_CTL1 DTW = 1`) | **4-bit** (`CCCR 0x07 \|= 0x02`, `HOST_CTL1 = 0x0f06`) | **4-bit** |
| Clock mode | **50 MHz High-Speed** (`CCCR 0x13 = 0x02`, `HSE = 1`, `HostCtl2 = 0`) | **50 MHz High-Speed** (`CCCR 0x13 = 0x02`, `HostCtl2 = 1` SDR25) | **50 MHz HS (3.3 V)** — Pi 5 CYW43455 rail has no 1.8 V UHS switch |
| Raw wire ceiling | **200 Mbps (25.0 MB/s)** | **200 Mbps (25.0 MB/s)** | 25.0 MB/s raw (~16–19 MB/s practical wire ceiling) |
| Function block sizes | F1 = 64 B, **F2 = 512 B** | F1 = 64 B, **F2 = 512 B** | F1 = 64 B, F2 = 512 B (per CIS) |
| Transfer engine | **CPU PIO** (32-bit `DATA_PORT`) | **CPU PIO** (32-bit `DATA_PORT`) | 64-bit ADMA2 capable (`sdhci_bcm2712.cpp` proves BCM2712 ADMA2) |

**Conclusion:** Bus width (4-bit) and clock (50 MHz HS) are already at the Pi 5 CYW43455 hardware maximum. At ~2 MB/s, the default driver is using **~8% of raw wire bandwidth**. The bottleneck is entirely in software/protocol overhead, PIO barriers, polling cadence, and lack of bus aggregation.

---

## 2. IRQ vs. Polling Path & Per-Packet Overhead (Copies & Cache/Barrier Ops)

### 2.1 Interrupt vs. Polling Architecture

* **Default BSD `en1` driver (`sdio_bcm2712.cpp` + `wifi_bcm43455.cpp`):**
  * `sdio_bcm2712.cpp:523` writes `kRegIntSigEn = 0` — **no GIC interrupt is wired** for SDIO2 DAT1.
  * `wifi_rx_worker` (`wifi_bcm43455.cpp:1074-1115`) is a polling RT thread (`2 ms` period, `0.5 ms` budget) that previously drained at most **`kRxFramesPerWake = 16`** frames and then unconditionally called **`kpi_IOSleep(2u)`** — even when `frames == 16` (FIFO still full!).
  * Every wake also unconditionally executed two F1 backplane CMD53 transactions (`bp_read32_locked` + `bp_write32_locked` on `kSdRegIntStatus`) regardless of whether `sdio::card_irq_pending()` was asserted.
  * When TX ran out of SDPCM credits (`send_sdpcm_frame_locked`), it spun with `udelay(1000u)` (1 ms per empty poll) while holding `bus_lock`.
* **Native Pectin-ported path (`wifi_sdio_dat1.cpp` + `cyw43455_link.cpp`):**
  * Wires BCM2712 SDIO2 GIC SPI 274 (`INTID = 306`) via the EL2 SPI relay (`hvc #0`, `x0 = 0x77770008`) to wake the single owner thread on DAT1 assertion (`Dat1Interrupt::wait()`).
  * This proves GIC SPI 274 DAT1 wakeups are viable for a future `wifiexp/dat1-irq` branch on the BSD `en1` driver as well.

### 2.2 Per-Packet Overhead Breakdown (1500 B Ethernet Frame, Before vs. After `wifiexp/sdio-perf`)

| Metric (per 1500 B Ethernet frame) | Baseline (`wip/pectin-next` `c36d45e`) | After `wifiexp/sdio-perf` | Delta |
| :--- | :--- | :--- | :--- |
| **RX CMD53 transactions** | **3** (`12 B` hdr + `2x512 B` blk + `480 B` byte) | **2** (`64 B` first read + `3x512 B` blk) | **-33% CMD53s** (small <=64 B frames: **2 -> 1**) |
| **TX CMD53 transactions** | **1** (`3x512 B` blk) | **1** (`3x512 B` blk) | Same (already block-rounded) |
| **RX host memory copies** | **1** (byte-by-byte `rx_buf -> mbuf`) | **1** (`fast_copy` 8 B word loop) | 8x fewer loop iterations |
| **TX host memory copies** | **2** (`mbuf -> stack pkt[1540] -> tx_buf`) | **1** (`mbuf -> tx_buf` direct via `fast_copy`) | **-50% host copies**, -1540 B stack |
| **PIO FIFO barriers (`dmb`/`dsb`) per 1536 B** | **384 `dmb ld`** (RX) / **384 `dmb st` + 384 `dsb sy`** (TX) | **3 `dsb sy`** (1 per 512 B block) | **-99.2% memory barriers** |
| **SDHCI poll loop latency** | `udelay(1u)`/`udelay(2u)` on 1st miss | `yield` spin (512 cmd / 2048 blk), then `udelay(1u)` | Eliminates spurious 1–2 us stalls per block |
| **Explicit cache ops (`DC CVAC`/`CIVAC`)** | **0** (CPU PIO is cache-coherent) | **0** (CPU PIO is cache-coherent) | 0 (ADMA2 will add 1 clean/inval per burst) |
| **RX burst cap before sleep** | **16 frames** + forced `2 ms` sleep | **64 frames** x up to **4 zero-sleep bursts** (256 frames) | **16x burst ceiling** before yielding |

---

## 3. Frame Aggregation State (A-MPDU / A-MSDU / SDPCM Glom)

| Aggregation Layer | Default BSD `en1` (`wifi_bcm43455.cpp`) | Native (`cyw43455_link.cpp`) | Notes & Headroom |
| :--- | :--- | :--- | :--- |
| **802.11n/ac A-MPDU** | Firmware default (no explicit `ampdu`/`ampdu_ba_wsize`/`ampdu_mpdu` iovars set) | Firmware default | Firmware enables A-MPDU under WME; verify live `ampdu_ba_wsize` & `ampdu_mpdu` via `malum-wifi` iovar query on Pi |
| **802.11n/ac A-MSDU** | Firmware default (not configured) | Firmware default | Secondary to bus-level glom on 50 MHz SDIO |
| **SDPCM RX Glom (chan 3)** | **Not implemented** (`poll_one_rx_frame_locked` only handles chans 0/1/2) | **Implemented** (`ControlLink::receive_glom`, up to 32 KiB / 64 subframes) | High impact next step (`wifiexp/rx-glom`): collapses up to 16–32 RX frames into a single multi-block CMD53 |
| **SDPCM TX Glom** | **Explicitly disabled** (`iovar_set_u32_locked("bus:txglom", 0u)` at line 1264) | Disabled | Future step (`wifiexp/tx-glom`): batch queued BSD TX mbufs into one glommed CMD53 |

---

## 4. Where the Time Goes: Perf Counter Breakdown

`wifi_bcm43455.cpp` already exposes live RX profiling counters via `WifiInfoOut` (`kSelGetInfo`, printed by `malum-wifi status` and the 5-second `[PI5-WIFI] beat` UART log):

* `rx_cycles`: total RX worker wakes while associated or scanning.
* `rx_cap_hits`: wakes where `drained == kRxFramesPerWake` (indicating the CYW43455 F2 FIFO still had queued packets when the worker went to sleep).
* `rx_read_us` and `rx_read_bytes`: cumulative time spent inside the SDIO RX frame read loop and total bytes transferred — `rx_read_bytes / rx_read_us` gives the **effective SDIO bus read rate (MB/s)** isolated from worker sleep time.
* `tx_credit_waits`: TX sends that stalled waiting for `tx_max` credit updates from the dongle.
* `rx_drop_qfull`, `rx_bad_hdr`, `rx_read_fail`: RX drop/error breakdown.

### Analytical Time Budget per 1500 B RX Frame (Baseline vs. `wifiexp/sdio-perf`)

At 50 MHz 4-bit SDIO (25.0 MB/s raw wire rate):
* **Wire serialization time** for 1536 B = `1536 / 25 = 61.4 us` (~16.3k frames/s = 24.4 MB/s wire ceiling).
* **Baseline software overhead per frame:**
  1. **3 separate CMD53 handshakes** (`12 B` + `1024 B` + `480 B`) with `udelay(1u)`/`udelay(2u)` polling on every command, block-ready, and transfer-complete edge (~30–60 us).
  2. **384 `MmioRegion::rd32` calls** with a `dmb ld` barrier + inner 4-byte shift loop on every 32-bit word (~15–30 us CPU PIO overhead).
  3. **Forced 2 ms sleep every 16 frames** (`2000 us / 16 = 125 us/frame` amortized dead time during sustained downloads!).
  4. **Unconditional F1 backplane `IntStatus` read+write** on every wake.
  * Sum: `~61 us wire + ~45–90 us CMD53/PIO/barriers + 125 us sleep = ~230–275 us/frame` → **~5.4–6.5 MB/s raw ceiling**, further reduced to **~2–3 MB/s** under TCP ACK turnaround (`bus_lock` contention + 1 ms TX credit wait stalls).
* **After `wifiexp/sdio-perf`:**
  * Removes forced 2 ms sleeps during bursts (`0 us` for up to 256 frames), removes 1 of 3 CMD53s per RX frame, removes 381 of 384 barriers per frame, removes 1 of 2 host copies per TX frame, and cuts TX credit backoff from `1000 us` to `100 us`.

---

## 5. Experiment Branch Roadmap (`wifiexp/<name>`)

1. **`wifiexp/sdio-perf` (implemented & host-verified in this branch; pending Pi bench):**
   * Direct 32-bit `DATA_PORT` PIO streaming with 1 `dsb sy`/block + `yield`-before-`udelay` polling in `sdio_bcm2712.cpp`.
   * Coalesced 64-byte SDPCM first read + 512 B block-rounded tail read in `wifi_bcm43455.cpp` (3 -> 2 CMD53s per 1500 B RX frame; 2 -> 1 for <= 64 B frames).
   * Zero-intermediate-copy TX (`mbuf -> tx_buf` direct via 8-byte `fast_copy`, eliminating 1540 B stack buffer) + 100 us TX credit backoff.
   * Adaptive RX worker (`kRxFramesPerWake = 64`, up to 4 zero-sleep consecutive bursts, 1 ms active / 2 ms idle sleep, conditional F1 `IntStatus` read only when `card_irq_pending()`).
   * Differential backplane window register writes (`compute_bp_window_diff`).
2. **`wifiexp/rx-glom` (next — requires Pi verification):**
   * Port `ControlLink::receive_glom()` (channel 3 superframes, up to 32 KiB / 64 subframes) from `cyw43455_link.cpp` into `wifi_bcm43455.cpp`. Expected largest single jump toward >= 8–12 MB/s.
3. **`wifiexp/sdio-adma2` (follow-up — requires Pi verification):**
   * Add 64-bit ADMA2 DMA to `sdio_bcm2712.cpp` (reusing the proven `sdhci_bcm2712.cpp` descriptor/cache-maintenance pattern) for multi-block F2 transfers (especially glommed bursts >= 2 KiB).
4. **`wifiexp/dat1-irq` (follow-up — requires Pi verification):**
   * Wire GIC SPI 274 (`INTID = 306`, EL2 relay `0x77770008`, matching `wifi_sdio_dat1.cpp`) into `wifi_bcm43455.cpp` to eliminate 1–2 ms idle/turnaround polling latency completely.
