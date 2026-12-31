# RK3588 microSD controller (SDMMC / DesignWare `dw_mmc`)

References below are to Rockchip's RK3588 TRM V1.0 (Part 1 for memory map and PMU power domains; Part 2 for the SDMMC controller), the Synopsys DesignWare Mobile Storage Host Databook (v2.70a+), the SD Physical Layer Simplified Specification v3.01, and Linux's `rk3588-base.dtsi` ("GPL-2.0+ or MIT", used under MIT).

## Who wrote what

- `rk3588_dwmmc_proto.hpp`, `rk3588_dwmmc.cpp`, `rk3588_dwmmc.hpp`, and `tests/rk3588_dwmmc_host_test.cpp` were written for the Radxa ROCK 5B (`0xfe2c0000`) by `@0x6e3078` with AI assistance (Claude/Gemini) using the manuals and board measurements listed below.
- An earlier draft (from PR #57) included a `0x240a` `VERID` FIFO-offset check and a `FIFOTH` heuristic informed by general familiarity with `dw_mmc` implementations. Neither was copied from Linux or U-Boot; both were replaced in this PR with direct TRM/databook definitions (`kRegFifoData = 0x200` on RK3588 SDMMC, `fifoth_value(depth)` computed as `((depth / 2 - 1) << 16) | (depth / 2)`).
- Card R1 error checking (SD v3.01 Table 4-42, including the last-block Auto-CMD12 `OUT_OF_RANGE` rule), default read-only mode (`malum_sdhci_rw=1` opt-in), PMU `PD_SDIO` power check (`PMU_BISR_STS4[26]`), and post-error controller/FIFO reset + clock restore + `CMD12`/`CMD13` recovery were added from the SD v3.01 specification, RK3588 TRM, review feedback, and real ROCK 5B testing (`VERID=0x5342270a`, `HCON=0x4c434c1`).

## Bases, power domain, and registers

| Block | Base | Size | Source |
|---|---|---|---|
| `SDMMC` (`mmc@fe2c0000`) | `0xFE2C0000` | 16 KiB | TRM Part 1 Table 1-1; `rk3588-base.dtsi` (MIT) |
| `PMU` | `0xFD8D0000` | 64 KiB | TRM Part 1 Table 1-1 p. 18 |

- **Power domain**: Before touching `0xFE2C0000`, `register_service()` checks `PMU_BISR_STS4` (`+0x8290`, bit 26 = `PD_SDIO`, TRM Part 1 p. 1264) via `rk3588_power::reachable(kSdio, ...)`.
- **FIFO PIO**: `HCON` (`+0x070`) bits `[9:7]` select 16/32/64-bit FIFO width; `SDMMC_FIFO` sits at `+0x200` (TRM Part 2 SDMMC register map). FIFO PIO avoids 32-bit IDMAC limits when macOS runs in high RAM (`dynamic_ram`).
- **Clock and rails**: U-Boot leaves the 3.3 V slot rail and CIU clock active; the driver records `CLKDIV` (`+0x008`), drops to <= 400 kHz (`div=250`) for SD identification (`CMD0`, `CMD8`, `ACMD41`, `CMD2`, `CMD3`, `CMD9`, `CMD7`, `ACMD6`, `CMD6`), then restores the data divider.
- **Error recovery**: On a data error (`RINTSTS` CRC/timeout/`FRUN`/`HTO`/start-bit/end-bit), `recover_transfer_locked()` resets controller + FIFO (`CTRL[1:0]`), re-applies `TMOUT`/`FIFOTH`/`CTYPE`/`CLKDIV`/`CLKENA` + `CMD_UPD_CLK` (because controller reset clears CIU clock state), issues `CMD12` with `STOP_ABORT` (`bit 14`), polls `CMD13` up to twice to clear any sticky `ILLEGAL_COMMAND` and confirm `READY_FOR_DATA` + `tran` state, resets the FIFO, and retries up to 3 times.

## Limitations

- Single-slot, polling FIFO PIO only (no SDMMC interrupt or IDMAC DMA).
- Starts read-only (`ro=1`); writes require `malum_sdhci_rw=1` in boot-args.
- Assumes U-Boot has already powered the card slot and enabled the SDMMC CRU clock.
