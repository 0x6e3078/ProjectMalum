# RK3588 HDMI PHY (HDPTX PHY0)

Page numbers are in Rockchip's RK3588 TRM V1.0, Part 1 and Part 2. The order of the steps is in the code,
`drivers/experimental/rk3588/hdptx_rk3588.hpp`, with a page for each.

## Who wrote what

- Gemini, an AI model, wrote the driver, its test and these notes. [The task](rk3588-hdptx-task.md) gave it the TRM and a style example
  and allowed no other source: not Linux, U-Boot or edk2, and not our earlier driver.
- That earlier driver had its register sequences from Linux. It is not in this repository.
- A script compared the driver with Linux v6.14's `phy-rockchip-samsung-hdptx.c` and found nothing copied.

## Addresses, clocks, resets and power

| Block | Base Address | Size | TRM Reference |
|---|---|---|---|
| `HDPTX Combo PHY0` | `0xFED60000` | 64 KB | Part 1 Table 1-1 p. 19 |
| `HDPTXPHY0_GRF` | `0xFD5E0000` | 16 KB | Part 1 Table 1-1 p. 17, Table 6-1 p. 685 |
| `CRU_NS` (`CRU`) | `0xFD7C0000` | 32 KB | Part 1 Table 1-1 p. 18, Section 2.1 p. 29 |
| `PMU1_CRU` (`PMU1CRU`) | `0xFD7F0000` | 64 KB | Part 1 Table 1-1 p. 18, Section 2.1 p. 29 |

- **Power domain (Part 1 Table 7-1 pp. 1095, 1097)**: `HDMI_DP_PHY0~HDMI_DP_PHY1` sit in `VD_LOGIC -> ALIVE(PD_BUS)`, not in `PD_VO1` (which holds the `HDMITX0`/`HDMITX1` controllers). `PMU1_CRU` sits in `VD_PMU -> PD_PMU1`. Neither requires PMU power-gating bring-up during normal operation.
- **PHY register byte offset (Part 2 Section 27.4.2, pp. 3164–3167)**: Register index `N` maps to byte offset `4 * N` (e.g. `HDPTXPHY_CMN_REG0051` is `0x0051 * 4 = 0x0144`, `HDPTXPHY_LANE_REG0303` is `0x0303 * 4 = 0x0C0C`).
- **Write-enable registers**: All `CRU`, `PMU1CRU`, and `HDPTXPHY0_GRF` control registers use upper-16-bit per-bit write masks (`[31:16]`, Part 1 pp. 165, 200, 346, 353, 953). PHY APB registers are plain 32-bit RW registers without write-enable masks.

## The PLL

Chapter 27 does not print a symbolic ROPLL formula, but gives three concrete Chapter 27 ROPLL register sets (reset values pp. 3172–3176; Table 27-9 RBR/HBR/HBR2 pp. 3246–3247) and three more for the same ROPLL block in Chapter 14 (USBDP PHY, pp. 2242–2248, Table 14-2 p. 2277). All six match the exact phase-interpolator fractional-N equation to **0.000000 MHz**:

```
bit_rate = 10 * f_tmds                  (8 bpc TMDS)
f_pll    = sdiv * (bit_rate / 2)        = 5 * sdiv * f_tmds   (half-rate DDR serializer)
div_sdc  = N - sdc_num / sdc_den        (dual-modulus /N and /(N-1), N = sdc_n_code + 4 for code 0..2)
f_pll    = f_ref * (M + (M / div_sdc) * (signed_k / (16 * sdm_den)))
```

In all three Chapter 27 configurations (Reset 26 MHz, RBR 24 MHz, HBR 24 MHz), `M / div_sdc = 24` (`f_SDC = 24 * f_ref = 576 MHz`), giving `f_pll = 24 MHz * (M + 1.5 * k / lc)`:
- **Chapter 27 RBR** (1.62 Gbps, `sdiv=/4`, 3240 MHz): `M=135`, `k=0`, `N=6`, `sdc=3/8` -> `3240.000 MHz` (matches p. 3246 `0x87`, `0x03`, `0x08`).
- **Chapter 27 HBR/HBR2** (2.70/5.40 Gbps, `sdiv=/2, /1`, 2700 MHz): `M=113`, `k=-13, lc=39`, `N=5`, `sdc=7/24` -> `2700.000 MHz` (matches pp. 3246–3247 `0x71`, `0x27`, `0x0d`, `0x07`, `0x18`).
- **Chapter 27 Reset** (26 MHz ref, 3240 MHz): `M=125`, `k=-20, lc=78`, `N=6`, `sdc=19/24` -> `3240.000 MHz` (matches pp. 3172–3176 reset values).
- **Target HDMI TMDS rates** (`f_pll = 2970 MHz`, centered in `[2700, 3240] MHz`):
  - **74.25 MHz (720p60)**: `sdiv=/8` (`code=7`), `M=124`, `k=-1`, `lc=6`, `N=6` (`code=2`), `sdc=5/6` -> `2970.000 MHz` (0 ppm).
  - **148.5 MHz (1080p60)**: `sdiv=/4` (`code=3`), same `M/k/lc/sdc` -> `2970.000 MHz` (0 ppm).
  - **297.0 MHz (4K30)**: `sdiv=/2` (`code=1`), same `M/k/lc/sdc` -> `2970.000 MHz` (0 ppm).
  - **594.0 MHz (4K60)**: `sdiv=/1` (`code=0`), same `M/k/lc/sdc` -> `2970.000 MHz` (0 ppm, 1:40 clock pattern).
- **25.175 MHz and 27 MHz**: Rejected (`Error::kNoValidPll`). With the maximum documented post-divider `/8` (p. 3173), `5 * 8 * 27 MHz = 1080 MHz` and `5 * 8 * 25.175 MHz = 1007 MHz`, far below the manual's proven ROPLL band (`2700..3240 MHz` in Ch. 27; `2025..4050 MHz` in Ch. 14).

## Left out of the manual's example, or corrected

1. **Port 0 vs Port 1 resets (Table 27-7 p. 3238)**: Table 27-7 lists `PMU1CRU_SOFTRST_CON03[15]` and `CON04[1:0]`, which Part 1 pp. 353–354 assign to **HDPTX1**. Corrected to Port 0's `PMU1CRU_SOFTRST_CON03[13:11]`.
2. **Typos in Table 27-5 (pp. 3223, 3226)**:
   - `ln2_ana_tx_reserved` / `ln3_ana_tx_reserved` were printed as `0x014C` / `0x018C` (which collide with CMN ROPLL registers `CMN_REG0053` / `CMN_REG0063`). Corrected to `0x146C` (`LANE_REG051B`, p. 3211) and `0x186C` (`LANE_REG061B`, p. 3218).
   - `0x130C[7:4]` (p. 3223, typo for `0x1030[7:4]`) and `0x0C38..0x1838[7:4]` (p. 3224, contradicts `[6:3]` on pp. 3196/3203/3209/3216) belong to `*_hbr3`.
3. **Omitted `*_hbr`, `*_hbr2`, `*_hbr3` duplicates**: Because `dp_tx_link_bw` (`0x0254[1:0]`) is `0x0` ("RBR register settings applied to analog", p. 3225), only the `*_rbr` bank of `jeq_even`, `jeq_odd`, `ser_40bit_en`, and `ser_rate_sel` is programmed; `*_hbr/hbr2/hbr3` duplicates are left out.
4. **Omitted undocumented lane 0..2 `0x0C78/1078/1478` writes (p. 3229)**: Not listed in Section 27.4.2/27.4.3 and default to `0x0` after APB reset; only `LANE_REG061E` (`0x1878`, p. 3218) is written.
5. **Omitted eARC sideband (27.6.2) and eDP AUX/training/SSC (27.6.3.2, 27.6.3.6)**: Out of scope for HDMI TMDS.
6. **Table 27-10 bit-range typo (p. 3252)**: Printed `0x027C[7:6] = 0xaa`; written to full `[7:0]` of `CMN_REG009F` (p. 3181).
7. **Replaced fixed `ana_pll_pcg_postdiv_sel = 0x1` (p. 3229)**: Set dynamically to `pll.sdiv_code` per p. 3178.

## Not settled

On the board only 148.5 MHz (1080p60) was run. There the PLL locks, all lanes get ready and the monitor shows the
picture, which also answers the manual's contradictions below for this rate.

- **Other rates**: 74.25, 297 and 594 MHz are only calculated. 594 MHz also needs scrambling in the transmitter.
- **25.175 and 27 MHz**: the manual documents no post-divider above `/8`, so they are refused.
- **`dig_clk_sel` (`0x025C[1]`)**: p. 3179 says 0 is ROPLL, Tables 27-5, 27-6 and 27-9 say 1. The driver writes 1.
- **`tx_drv_lvl_ctrl`**: Table 27-5 has `0x0C`, p. 3193 gives `0x0A` as the maximum. The signal was not measured
  with a scope.
