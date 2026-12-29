# Orange Pi 5 · RK3588S GMAC1 and YT8531 RGMII timing

## Who wrote what

An earlier version of the driver had its registers and sequences looked up in Linux and U-Boot. It was never in a pull request. It was replaced like this:

1. **The side that knew the earlier version** wrote the task: the functions the driver needs, the ring and buffer sizes, the board's pins and reset times, and the manual's section for the start order. It gave no register sequence. The only code it handed over was the part named in 3.
2. **The controller** (`rk3588_gmac_core.hpp`, `rk3588_gmac_proto.hpp`, `rk3588_power_proto.hpp` and their part of this document) was written by a new session of a different AI tool. It had a folder with that task, the TRM and the RGMII part below, and was told to use nothing else. The log of the session shows no access outside the folder and none to the network. That was an instruction, not a sandbox.
3. **Handed over as code:** `choose_mac()`, which picks the MAC address and touches no hardware, is from the earlier version. The RGMII delays and the PHY's status were written before that, by another new session without the earlier code. It worked from the RGMII part of this document, which the first side had written from the datasheets and the measurements.
4. **Afterwards** the first side changed error messages, comments, formatting and the interval of the MAC reset's polling. It also wrote the macOS side (`rk3588_gmac.cpp`, `rk3588_eth_registry.cpp`) and the tests, which call the controller's functions and only read its version and feature registers themselves.

Both writers are language models. Neither was shown Linux's or U-Boot's code, but it can't be ruled out that such code was in their training data.

The result was then compared with Linux v6.14 and U-Boot v2025.01: by a script that looks for the same run of code, also with other names, and function by function by a tool that may read them. Neither found copied code. What the two have in common is what the manual or the board demands, or common choices such as one queue that gets the whole FIFO.

## Scope and evidence

Independent specification for the interface selection and clock delays at both ends of the RGMII link. It also covers interpreting the PHY's resolved mode. The network stack, descriptor rings, address selection and PHY negotiation policy are outside this work. Keep board timing and wiring separate from the controller's capabilities.

- [R] [Rockchip RK3588 TRM, Part 1, v1.0, March 2022](https://raw.githubusercontent.com/FanX-Tek/rk3588-TRM-and-Datasheet/master/Rockchip%20RK3588%20TRM%20V1.0-Part1-20220309.pdf). Printed page numbers. Register addresses below are physical byte addresses or offsets in the named block.
- [Y] [Motorcomm YT8531(D)H-CA / YT8531(D)C-CA / YT8531P-CA, v1.00](https://atta.szlcsc.com/upload/public/pdf/source/20240701/89ED89F64E460858AD7E0BBA760D7C71.pdf). The exact package and suffix on the board have not been confirmed. Check them before assuming electrical limits.
- [B] Serial log of an Orange Pi 5 with the vendor's boot firmware: no Ethernet device found by the boot loader; the controller, PHY, interface and link after host setup.

## What the measurements establish

The observed PHY identifier is 0x4F51E91B [B]. Its halves agree with [Y] tables 32 and 33. A link at 1000 Mbit/s full duplex was reported [B]. This does not measure signal timing or packet error rate. The trace has no initial pad settings, delay fields or PHY strap readings. A firmware-supplied station address says nothing about the state of the clocks.

## Required electrical state

The MAC transmits data toward the PHY on TX. The PHY transmits data toward the MAC on RX. At each receiving end the sampling edge must have adequate separation from the data transitions. Account for the board traces, the SoC delay line and the PHY together. Enabling delay at both ends of the same path can move the clock too far.

| Link property | Documented constraint |
|---|---|
| Clock rates | 1000, 100 and 10 Mbit/s use 125, 25 and 2.5 MHz respectively [R §25.3.1.5 p.1580, Y §5.3]. A fixed startup divider cannot support all negotiated rates. |
| Timing budget | [Y] tables 94–95 distinguish external skew from integrated delay. In the integrated case the specified setup and hold times each have a 1 ns minimum and a 2 ns typical value. Typical timing is not a board calibration. |
| Initial PHY state | The board straps can add delay on TX and RX. The RX strap specifies 2 ns at 125 MHz and 8 ns at the lower rates [Y table 6]. A PHY reset can change the observed configuration [Y §5.1]. |

## SoC fields, grouped by function

[R §1.1 and chapter 6] place the system register block at 0xFD58C000 and the peripheral register block at 0xFD5B0000. In the registers below, each high-half bit authorizes a change to its corresponding low-half bit [R pp.723–724, 821, 836–837]. Unrelated fields include another Ethernet port. Compare only the relevant low-half bits.

| Property | Location and meaning |
|---|---|
| SoC delay length | System +0x0324, bits 15:8 for RX and 7:0 for TX [R p.724]. The paths each have 200 delay elements [R §25.6.11 p.1822]. The manual does not give a calibrated time per element. |
| SoC delay path | System +0x031C, bit 5 enables RX delay and bit 4 enables TX delay [R p.723]. An enabled path with a zero setting has no documented equivalence to bypass. |
| RGMII selection | Peripheral +0x0008 bits 11:9 encode RGMII as binary 001 [R p.821]. Peripheral +0x0070 bit 5 is clear for RGMII [R pp.836–837]. |
| TX clock | Peripheral +0x0070 bit 9 selects the internal clock when set. Bits 8:7 encode 2.5 MHz as binary 10, 25 MHz as 11 and 125 MHz as 00 or 01. Bit 6 gates the RMII clock and is not the RGMII mode selector [R pp.836–837]. Use the internal source described in [R §25.6.11 p.1822]. The external-source figure on p.1823 is insufficient evidence for board wiring. |

## PHY fields, grouped by function

The management address is strap-dependent. Address 0 can also receive a response regardless of the straps [Y §5.2]. The indirect register selector and data port are 0x1E and 0x1F [Y tables 50–51]. They share mutable state across accesses. Keep the selector and data access under one owner, including diagnostic reads. Preserve fields outside the intended change.

| Property | Location and meaning |
|---|---|
| PHY fine adjustment | Extended 0xA003 bits 13:10 affect RX. Bits 3:0 affect gigabit TX and 7:4 affect lower-speed TX. The nominal step is about 150 ps. Bit 14 is a debug clock inversion control [Y table 15]. The fields are independent. |
| PHY coarse adjustment | Extended 0xA001 bit 8 controls the strap-dependent RX delay [Y table 14 and table 6]. Its effect must be included in the RX timing budget. The same register contains reset and supply controls. |
| Current mode | Standard-space 0x11 bit 10 reports current link and bit 11 validates resolution. With a resolved mode, bits 15:14 encode 10, 100 and 1000 Mbit/s as binary 00, 01 and 10. Binary 11 is reserved. Bit 13 set means full duplex. Bits 9:7 are reserved [Y table 45]. |
| Link history | Basic status 0x01 bit 2 can retain a previous link loss. Bit 5 denotes completion of negotiation [Y table 31]. Distinguish a historical loss from the current link. Reject a failed management transaction. |

## Information still needed

There is no defensible numerical SoC TX setting or PHY fine delay for this board in [R], [Y] or [B]. Neither a PHY default nor a conversion of typical timing into taps establishes the required value. No fixed order between the independent delay fields was found. Keep the data path inactive while changing timing. Preserve an already verified configuration where possible.

Obtain pre-driver and known-working snapshots of the fields above after power removal and after a warm restart. Record whether a reset occurred between snapshots. For a PHY reset also capture the state after the straps have been sampled. A successful link alone cannot establish whether the MAC-facing timing is usable.

Compare sustained traffic in both directions, payload integrity, receive errors including FCS, drops and renegotiation at each supported rate. Repeat with the cable absent at startup and after reconnecting it. A setting is suitable for a board profile only with a documented measurement and tested conditions. Missing clocks, inaccessible registers or unresolved timing must not be reported as a working link.

## Measured on the board, 28 December 2026 [M]

Made with a temporary driver that stepped through the settings on a running 1000 Mbit/s link, warm start, one board, one cable. At each setting for one second about 5000 frames of 1400 random bytes went each way; the PHY settings took effect without a PHY reset.

| Fact | Measurement |
|---|---|
| Left by the boot loader | All pins of the port are on function 0, SoC delay length is 0, both SoC delay paths are off. RGMII isn't selected and the transmit clock source isn't set. Nothing can be taken over from it. |
| PHY after its reset | Extended 0xA001 reads 0x8120: the strap switches the coarse RX delay on. Extended 0xA003 reads 0x00F1: fine RX delay 0, gigabit TX fine delay 1. |
| RX window, SoC RX path delay enabled with length 0 | Without the coarse delay all 16 fine steps work. With it steps 0 to 6 work without loss, step 7 loses about 4 % and steps 8 to 15 receive nothing. The PHY's own setting after reset (coarse on, fine 0) therefore works and is 7 steps from the upper edge; the lower edge wasn't reached. |
| TX window, PHY TX delay as after reset | SoC TX lengths 0 to 112 work without loss, 120 loses nearly all, 128 and more everything. With the SoC TX path off (length 66 set) it works too. The middle of the working range is about 58. The lower edge wasn't reached. |
| Board's device tree | The node ethernet@fe1c0000 has phy-mode "rgmii-rxid" and tx_delay 0x42 (66), 46 taps below the last working step. |

Not measured: 100 and 10 Mbit/s, a cold start, other boards, temperature.

---

## Hardware driver specification (GMAC1, CRU, IOC, GPIO3, PMU)

All register references below are to [R] (RK3588 TRM Part 1 V1.0) printed page numbers unless explicitly marked otherwise.

### MMIO base addresses

| Block | Physical base | Size | Source |
|---|---:|---:|---|
| `SYS_GRF` | `0xFD58C000` | 16 KB | [R Table 1-1 p.17] |
| `PHP_GRF` | `0xFD5B0000` | 16 KB | [R Table 1-1 p.17] |
| `BUS_IOC` | `0xFD5F8000` | 4 KB | [R Table 1-1 p.17] |
| `VCCIO3_5_IOC` | `0xFD5FA000` | 4 KB | [R Table 1-1 p.17] |
| `CRU` (`CRU_NS`) | `0xFD7C0000` | 32 KB | [R Table 1-1 p.18, §2.1 p.29] |
| `PMU` | `0xFD8D0000` | 64 KB | [R Table 1-1 p.18] |
| `GMAC1` | `0xFE1C0000` | 64 KB | [R Table 1-1 p.17] |
| `GPIO3` | `0xFEC40000` | 64 KB | [R Table 1-1 p.19] |

### Power domains (PMU)

`PD_GMAC` (`GMAC_0`, `GMAC_1`) is an internal power domain nested inside external domain `PD_PHP` (`BIU_PHP`, `MMU600_PHP`, `PHP_GRF`, etc.) [R Table 7-1 p.1096, Table 7-2 p.1268]. `PD_GMAC` has no separate BIU idle bit; both `PD_PHP` and `PD_GMAC` sit behind `BIU_PHP`.

| Register | Offset | Bits | Meaning / Value used | Page |
|---|---:|---|---|---|
| `PMU_BIU_IDLE_STS0` | `0x8120` | `[21]` `idle_php` | `0` = `BIU_PHP` not idle (reachable), `1` = idle | [R pp.1185–1186] |
| `PMU_BISR_STS4` | `0x8290` | `[20]` `pd_php_dwn_pwr_repair_stat` | `1` = `PD_PHP` powered up and memory repair complete | [R pp.1264–1265, 1269] |
| `PMU_BISR_STS4` | `0x8290` | `[21]` `pd_gmac_dwn_pwr_repair_stat` | `1` = `PD_GMAC` powered up and memory repair complete | [R pp.1264–1265, 1269] |

Reachability: `kPhp` checks `BISR_STS4[20] == 1 && IDLE_STS0[21] == 0`; `kGmac` checks `BISR_STS4[21:20] == 2'b11 && IDLE_STS0[21] == 0`.

### Clocks, gates, and resets (CRU)

All CRU `CON*` registers below except `CRU_CPLL_CON2` use high-half write-enable masks (`bits[31:16]`). In `CRU_GATE_CON*`, bit `0` enables the clock and `1` disables it. In `CRU_SOFTRST_CON*`, bit `1` asserts reset and `0` releases it.

All PLLs take the 24 MHz oscillator as `FIN` [R §2.3.1 p.30]. CPLL is a FRACPLL whose output rate is `FOUT = ((m + k / 65536) * 24 MHz) / (p * 2^s)`, with `1 <= p <= 63`, `64 <= m <= 1023`, `0 <= s <= 6`, and signed two's-complement `k[15:0]` [R §2.17.1.4 pp.359–360].

| Register | Offset | Bits | Value / Meaning | Page |
|---|---:|---|---|---|
| `CRU_CPLL_CON0` | `0x01A0` | `[15]` `cpll_bp`, `[9:0]` `cpll_m` | Read: require `bp == 0`, `m >= 64` | [R p.54] |
| `CRU_CPLL_CON1` | `0x01A4` | `[8:6]` `cpll_s`, `[5:0]` `cpll_p` | Read: require `s <= 6`, `p >= 1` | [R pp.54–55] |
| `CRU_CPLL_CON2` | `0x01A8` | `[15:0]` `cpll_k` | Read: signed 16-bit fractional numerator | [R p.55] |
| `CRU_CPLL_CON6` | `0x01B8` | `[15]` `cpll_lock` | Read: require `1` (PLL locked) | [R p.56] |
| `CRU_MODE_CON00` | `0x0280` | `[9:8]` `clk_cpll_mode` | Read: require `2'b01` (`clk_cpll`) | [R pp.60–61] |
| `CRU_CLKSEL_CON81` | `0x0444` | `[13]` `clk_gmac1_ptp_ref_sel` | Write `0` (`clk_cpll_mux`, internal) | [R p.85] |
| `CRU_CLKSEL_CON83` | `0x044C` | `[15]` `clk_gmac_125m_cru_i_sel`, `[14:8]` `_div` | Write `sel = 1` (`clk_cpll_mux`), `div = (cpll_hz / 125 MHz) - 1` | [R p.85] |
| `CRU_CLKSEL_CON85` | `0x0454` | `[11:6]` `clk_gmac1_tx_125m_o_div` | Write `0` (divide by 1) | [R p.86] |
| `CRU_GATE_CON17` | `0x0844` | `[3]` `dbclk_gpio3_en`, `[2]` `pclk_gpio3_en` | Write `0` (enable GPIO3 clocks) | [R pp.126–127] |
| `CRU_GATE_CON32` | `0x0880` | `[11]` `aclk_gmac1`, `[9]` `aclk_php_biu`, `[7]` `aclk_php_root`, `[5]` `pclk_php_biu`, `[4]` `pclk_gmac1`, `[1]` `pclk_grf`, `[0]` `pclk_php_root` | Write `0` (enable clocks) | [R pp.137–138] |
| `CRU_GATE_CON34` | `0x0888` | `[11]` `clk_gmac1_ptp_ref_en` | Write `0` (enable PTP clock) | [R pp.139–140] |
| `CRU_GATE_CON35` | `0x088C` | `[5]` `clk_gmac_125m_cru_en` | Write `0` (enable 125 MHz GMAC clock) | [R pp.140–141] |
| `CRU_SOFTRST_CON17` | `0x0A44` | `[3]` `dbresetn_gpio3`, `[2]` `presetn_gpio3` | Write `0` (release GPIO3 reset) | [R pp.176–177] |
| `CRU_SOFTRST_CON32` | `0x0A80` | `[11]` `aresetn_gmac1` | Write `1` to hold GMAC1 in reset, `0` to release | [R p.184] |

### Pin mux, pulls, and PHY reset (BUS_IOC, VCCIO3_5_IOC, GPIO3)

All registers below use high-half write-enable masks (`bits[31:16]`). RGMII + MDIO pins (Orange Pi 5 board facts, verified against [R Table 25-4 p.1799]): GPIO3 A0–A5, A7, B0, B1, B3–B5, C2, C3 are set to function `4'h1` with pulls disabled (`pe = 0, ps = 0`). `GPIO3_B2` (`gpio3_port[10]`, [R Table 20-1 p.1486]) is set to function `4'h0` (GPIO) for active-low PHY reset.

| Register | Offset | Mask / Value | Pins | Page |
|---|---:|---|---|---|
| `BUS_IOC_GPIO3A_IOMUX_SEL_L` | `0x0060` | `0xFFFF` / `0x1111` | A0 `TXD2`, A1 `TXD3`, A2 `RXD2`, A3 `RXD3` | [R pp.996–997] |
| `BUS_IOC_GPIO3A_IOMUX_SEL_H` | `0x0064` | `0xF0FF` / `0x1011` | A4 `TXCLK`, A5 `RXCLK`, A7 `RXD0` (A6 untouched) | [R pp.997–998] |
| `BUS_IOC_GPIO3B_IOMUX_SEL_L` | `0x0068` | `0xF0FF` / `0x1011` (RGMII); `0x0F00` / `0x0000` (PHY reset) | B0 `RXD1`, B1 `RXDV_CRS`, B3 `TXD0`; B2 `GPIO` | [R p.998] |
| `BUS_IOC_GPIO3B_IOMUX_SEL_H` | `0x006C` | `0x00FF` / `0x0011` | B4 `TXD1`, B5 `TXEN` | [R pp.998–999] |
| `BUS_IOC_GPIO3C_IOMUX_SEL_L` | `0x0070` | `0xFF00` / `0x1100` | C2 `MDC`, C3 `MDIO` | [R p.999] |
| `VCCIO3_5_IOC_GPIO3A_P` | `0x0130` | `0xCFFF` / `0x0000` | Disable pulls on A0–A5, A7 (A6 untouched) | [R pp.1045–1047] |
| `VCCIO3_5_IOC_GPIO3B_P` | `0x0134` | `0x0FCF` / `0x0000` | Disable pulls on B0, B1, B3–B5 (B2 untouched) | [R pp.1047–1048] |
| `VCCIO3_5_IOC_GPIO3C_P` | `0x0138` | `0x00F0` / `0x0000` | Disable pulls on C2, C3 | [R pp.1049–1050] |
| `GPIO_SWPORT_DR_L` (`GPIO3`) | `0x0000` | `1<<10` / `0` then `1<<10` | Drive `GPIO3_B2` low (20 ms), then high (100 ms) | [R pp.1470–1471] |
| `GPIO_SWPORT_DDR_L` (`GPIO3`) | `0x0008` | `1<<10` / `1<<10` | Configure `GPIO3_B2` as output | [R p.1471] |

### GMAC1 registers (`0xFE1C0000`)

| Register | Offset | Bits / Values used | Page |
|---|---:|---|---|
| `GMAC_MAC_Configuration` | `0x0000` | `[15]` `PS` (`0`=1000M, `1`=10/100M), `[14]` `FES` (`0`=10/1000M, `1`=100M), `[13]` `DM` (`1`=FD, `0`=HD), `[10]` `DO` (`1` in HD), `[1]` `TE`, `[0]` `RE`; `CST=0, ACS=0` | [R pp.1602–1608] |
| `GMAC_MAC_Packet_Filter` | `0x0008` | Normal: `[4]` `PM=1` (own DA + broadcast + all multicast). Promiscuous: `[31]` `RA=1` \| `[0]` `PR=1` | [R pp.1610–1613] |
| `GMAC_MAC_Q0_Tx_Flow_Ctrl` | `0x0070` | `0` (TX flow control / pause disabled) | [R pp.1624–1625] |
| `GMAC_MAC_Rx_Flow_Ctrl` | `0x0090` | `0` (RX flow control / pause disabled) | [R p.1626] |
| `GMAC_MAC_RxQ_Ctrl0` | `0x00A0` | `[1:0]` `RXQ0EN = 2'b10` (`EN_DCB_GEN`; multi-queue resets all Rx queues disabled) | [R pp.1627–1628] |
| `GMAC_MAC_Interrupt_Enable` | `0x00B4` | `0` (all MAC interrupts disabled; driver polls) | [R p.1635] |
| `GMAC_MAC_Version` | `0x0110` | Read-only identification (`kVersion`; reset `0x00003051`) | [R p.1651] |
| `GMAC_MAC_HW_Feature0` | `0x011C` | Read-only features (`kHwFeature0`; `[31:28]` `ACTPHYSEL` latches `phy_intf_sel` on reset release) | [R pp.1652–1654] |
| `GMAC_MAC_HW_Feature1` | `0x0120` | Read `[10:6]` `TXFIFOSIZE` (reset `0x07` = 16 KB), `[4:0]` `RXFIFOSIZE` (reset `0x08` = 32 KB); `[15:14]` `ADDR64 = 2'b00` (32-bit) | [R pp.1655–1658] |
| `GMAC_MAC_MDIO_Address` | `0x0200` | `[25:21]` `PA=1`, `[20:16]` `RDA=reg`, `[11:8]` `CR=4'b0100` (150–250 MHz, /102), `[3:2]` `GOC` (`2'b01` write, `2'b11` read), `[1]` `C45E=0`, `[0]` `GB=1` | [R pp.1662–1665] |
| `GMAC_MAC_MDIO_Data` | `0x0204` | `[15:0]` `GD` (16-bit Clause 22 read/write data) | [R p.1665] |
| `GMAC_MAC_Address0_High` | `0x0300` | `[31]` `AE=1`, `[15:0]` `ADDRHI` (`mac[4] \| mac[5]<<8`) | [R pp.1668–1669] |
| `GMAC_MAC_Address0_Low` | `0x0304` | `[31:0]` `ADDRLO` (`mac[0] \| mac[1]<<8 \| mac[2]<<16 \| mac[3]<<24`) | [R p.1669] |
| `GMAC_MMC_Control` | `0x0700` | `[3]` `CNTFREEZ=1` (freeze MMC counters so unmasked `MMCIS` never fires) | [R pp.1670–1671] |
| `GMAC_MTL_Operation_Mode` | `0x0C00` | `0` (`SCHALG=0`, `RAA=0`, `DTXSTS=0`) | [R pp.1713–1714] |
| `GMAC_MTL_RxQ_DMA_Map0` | `0x0C30` | `0` (`Q0MDMACH=0`, `Q0DDMACH=0`: RxQ0 -> DMA Ch0) | [R pp.1719–1720] |
| `GMAC_MTL_TxQ0_Operation_Mode` | `0x0D00` | `[21:16]` `TQS` (256 B blocks - 1, `0x3F` for 16 KB), `[3:2]` `TXQEN=2'b10`, `[1]` `TSF=1` | [R pp.1730–1731] |
| `GMAC_MTL_RxQ0_Operation_Mode` | `0x0D30` | `[26:20]` `RQS` (256 B blocks - 1, `0x7F` for 32 KB), `[5]` `RSF=1`, `EHFC=0`, `FEP=0`, `FUP=0` | [R pp.1735–1737] |
| `GMAC_DMA_Mode` | `0x1000` | `[0]` `SWR=1` (self-clearing software reset; poll after >= 4 CSR clocks) | [R pp.1740–1741] |
| `GMAC_DMA_SysBus_Mode` | `0x1004` | `[18:16]` `RD_OSR_LMT=1`, `[12]` `AAL=1`, `[3:1]` `BLEN16\|8\|4`, `[0]` `FB=1` (`0x0001100F`) | [R pp.1742–1744] |
| `GMAC_DMA_CH0_Control` | `0x1100` | `0` (`DSL=0` contiguous descriptors, `PBLx8=0`, `MSS=0`) | [R pp.1746–1747] |
| `GMAC_DMA_CH0_Tx_Control` | `0x1104` | `[21:16]` `TxPBL=16`, `[4]` `OSF=1`, `[0]` `ST` (start/stop TX DMA) | [R pp.1747–1749] |
| `GMAC_DMA_CH0_Rx_Control` | `0x1108` | `[21:16]` `RxPBL=16`, `[14:1]` `RBSZ=2048<<1` (`0x1000`), `[0]` `SR` (start/stop RX DMA) | [R pp.1749–1751] |
| `GMAC_DMA_CH0_TxDesc_List_Address` | `0x1114` | `[31:3]` physical base of TX ring (8-byte aligned for 64-bit bus) | [R p.1751] |
| `GMAC_DMA_CH0_RxDesc_List_Address` | `0x111C` | `[31:3]` physical base of RX ring (8-byte aligned for 64-bit bus) | [R pp.1751–1752] |
| `GMAC_DMA_CH0_TxDesc_Tail_Pointer` | `0x1120` | `[31:3]` TX doorbell (one slot past last queued descriptor) | [R pp.1752, 1801] |
| `GMAC_DMA_CH0_RxDesc_Tail_Pointer` | `0x1128` | `[31:3]` RX doorbell (last released descriptor; starts at `ring[255]`) | [R pp.1752, 1801] |
| `GMAC_DMA_CH0_TxDesc_Ring_Length` | `0x112C` | `[9:0]` `TDRL = 255` (256 descriptors; min 4) | [R pp.1752, 1807] |
| `GMAC_DMA_CH0_RxDesc_Ring_Length` | `0x1130` | `[9:0]` `RDRL = 255` (256 descriptors; min 4) | [R pp.1753, 1807] |
| `GMAC_DMA_CH0_Interrupt_Enable` | `0x1134` | `0` (all DMA interrupts disabled; driver polls) | [R pp.1753–1755] |
| `GMAC_DMA_CH0_Status` | `0x1160` | W1C: init clears `0xFFC7` (valid W1C bits; reserved `[5:3]`=0); `bus_error()` checks `[12]` `FBE` and clears `FBE` \| `[14]` `AIS` | [R pp.1757–1761] |

### Descriptors (Normal format, 16 bytes each)

- **TX Read format** [R §25.6.3 pp.1801–1804]: `TDES0` = `BUF1AP` (buffer physical address), `TDES1` = `0`, `TDES2` = `B1L[13:0]` (`IOC=0`, `TTSE=0`), `TDES3` = `OWN[31] | FD[29] | LD[28] | FL[14:0]` (`CTXT=0`, `CPC[27:26]=2'b00` for automatic CRC and pad insertion, `TSE=0`, `CIC=0`).
- **TX Write-back format** [R §25.6.4 pp.1804–1807]: `TDES3[31]` `OWN==0` when done; errors reported by `TDES3[15]` `ES` or `TDES3[23]` `DE`.
- **RX Read format** [R §25.6.8 pp.1814–1815]: `RDES0` = `BUF1AP`, `RDES1` = `0`, `RDES2` = `0`, `RDES3` = `OWN[31] | BUF1V[24]` (`IOC=0`, `BUF2V=0`).
- **RX Write-back format** [R §25.6.9 pp.1815–1820]: `RDES3[31]` `OWN==0` when done; reject if `CTXT[30]`, missing `FD[29]` or `LD[28]`, `ES[15]`, or (`!promiscuous && RS2V[27] && RDES2[17] DAF`). Packet length `RDES3[14:0]` `PL` includes the 4-byte FCS (`CST=0, ACS=0`); driver checks `18 <= PL <= 1522` and returns `PL - 4`.

### Start and stop order

1. **Clocks, RGMII, pins, and CRU reset (`start_clocks`)**:
   1. Validate `tx_delay <= 112` and read `CRU_CPLL_CON0/1/2/6` + `CRU_MODE_CON00` to verify CPLL is locked in normal mode and divides to 125 MHz within 50 ppm [R pp.30, 54–56, 60–61, 359–360].
   2. Assert `CRU_SOFTRST_CON32.aresetn_gmac1 = 1` [R p.184] so `phy_intf_sel` is latched on reset release [R p.1652].
   3. Set `CRU_CLKSEL_CON83` (125 MHz from CPLL), `CON85` (TX div /1), `CON81` (PTP from CPLL), and clear gate bits in `CRU_GATE_CON32/34/35` [R pp.85–86, 137–141].
   4. Call `select_rgmii(sys_grf, php_grf, tx_delay)` and `set_tx_clock(php_grf, 1000)` [R pp.723–724, 821, 836–837].
   5. Mux GPIO3 RGMII/MDIO pins to function 1 in `BUS_IOC` and disable pulls in `VCCIO3_5_IOC` [R pp.996–999, 1045–1050, 1799].
   6. Wait 10 us, release `aresetn_gmac1 = 0`, wait 10 us.
2. **PHY reset (`reset_phy`)**: Enable GPIO3 clocks (`CRU_GATE_CON17`) and release GPIO3 reset (`CRU_SOFTRST_CON17`), mux `GPIO3_B2` to GPIO (`BUS_IOC_GPIO3B_IOMUX_SEL_L[11:8]=0`), drive low (`GPIO_SWPORT_DR_L[10]=0`), enable output (`GPIO_SWPORT_DDR_L[10]=1`), wait 20 ms, drive high, wait 100 ms [R pp.126–127, 176–177, 998, 1470–1471, 1486]. The pin, the times and the PHY's MDIO address are the board's, from its device tree: `snps,reset-gpio`, `snps,reset-delays-us = <0 20000 100000>` and `reg = <1>` of `mdio/phy@1`, all under `/ethernet@fe1c0000`.
3. **MAC/MTL/DMA start (`Core::start`)** — follows [R §25.6.5 pp.1807–1809]:
   1. **DMA (§25.6.5.1 pp.1807–1808)**: Set `DMA_Mode.SWR=1`, poll every 1000 us (satisfies >= 4 CSR clocks [R p.1741]) up to 100 ms; write `DMA_SysBus_Mode`; initialize TX descriptors (`OWN=0`) and RX descriptors (`OWN=1 | BUF1V=1`) followed by write barrier; program `Tx/RxDesc_Ring_Length`, `Tx/RxDesc_List_Address`, `Tx/RxDesc_Tail_Pointer`; program `DMA_CH0_Control`, `Tx_Control`, `Rx_Control`; disable `DMA_CH0_Interrupt_Enable` and clear `DMA_CH0_Status`; start `SR` and `ST`.
   2. **MTL (§25.6.5.2 p.1808)**: Write `MTL_Operation_Mode`, `MTL_RxQ_DMA_Map0`, `MTL_TxQ0_Operation_Mode` (`TSF=1`, `TXQEN=2'b10`, `TQS` from `HW_Feature1`), `MTL_RxQ0_Operation_Mode` (`RSF=1`, `RQS` from `HW_Feature1`).
   3. **MAC (§25.6.5.3 pp.1808–1809)**: Program `MAC_Address0_High` then `Low`, `MAC_Packet_Filter`, disable `MAC_Q0_Tx_Flow_Ctrl` and `MAC_Rx_Flow_Ctrl`, enable `MAC_RxQ_Ctrl0.RXQ0EN=2'b10` [R p.1628], disable `MAC_Interrupt_Enable`, freeze MMC counters (`MMC_Control.CNTFREEZ=1` [R p.1670]), write `MAC_Configuration` speed/duplex, then set `TE | RE` last.
4. **Immediate stop (`Core::stop`)**: Follows [R §25.6.5.5 p.1809] register order — clear `DMA_CH0_Tx_Control.ST`, clear `MAC_Configuration.TE | RE`, clear `DMA_CH0_Rx_Control.SR` — omitting the FIFO-drain polling steps (steps 2, 4, 5) so `stop()` returns immediately; callers needing DMA completely quiesced before freeing memory call `hold_in_reset(cru)`.

### Choices left open by the manual

- **`aresetn_gmac1` reset timing**: 10 us asserted / 10 us after release (manual gives no minimum hold/settle time).
- **CPLL divider accuracy**: nearest integer divider in `1..128` accepted if within 50 ppm of 125 MHz (IEEE 802.3 tolerance); `clk_gmac1_ptp_ref` kept on internal CPLL mux so all GMAC clock domains run during `SWR`.
- **MDIO clock & timeout**: `CR = 4'b0100` (CSR/102 = 1.47 MHz at 150 MHz `pclk_php_root`); bounded wait of 200 x 10 us = 2 ms per transaction; `0xFFFF` treated as silent PHY in `read_link()`.
- **SWR poll cadence**: 1000 us poll interval up to 100 ms, long enough for the thread to sleep.
- **DMA burst parameters**: `DMA_SysBus_Mode = 0x0001100F` (`RD_OSR_LMT=1` reset default, `WR_OSR_LMT=0`, `AAL=1`, `FB=1`, `BLEN16|8|4`); `TxPBL = RxPBL = 16` beats (`PBLx8 = 0`, 128 B << half FIFO); `OSF = 1`; `DSL = 0`.
- **MTL queue allocation**: full TX FIFO (16 KB) and RX FIFO (32 KB) assigned to Queue 0 since only one queue per direction is used; sizes read from `GMAC_MAC_HW_Feature1` with TRM reset defaults as fallback.
- **RX FCS stripping**: `CST = 0, ACS = 0` so every received frame carries its 4-byte FCS and `decode_rx()` strips 4 bytes uniformly, avoiding the missing CST/ACS table.
- **Half-duplex self-reception**: `MAC_Configuration.DO = 1` when `!link.full_duplex`.
- **Promiscuous filtering**: `MAC_Packet_Filter` uses `PR | RA` for promiscuous and `PM` (with `DBF=0, HUC=0`) for own address + broadcast + all multicast; `decode_rx()` rejects `RS2V && DAF` when `!promiscuous`.
- **MMC interrupts**: `MMC_Control.CNTFREEZ = 1` prevents counter rollover from raising unmasked `MMCIS`.
- **Ring tail convention**: TX caps occupancy at `kRing - 1` (255) so `Current == Tail` unambiguously means empty; RX initializes `Tail` to `ring[255]` and advances `Tail` to each released descriptor on `rx_resume()` so `Tail` always stays inside the ring and DMA has 255 active buffers.

### Gaps, typos, and contradictions in the manual

- **Contradiction — `CRU_CPLL_CON1[13]` (`cpll_resetb`)**: [R p.54] states `1'b0` = normal operation and `1'b1` = power-down/reset, whereas [R §2.17.1.6 p.360] states `RESETB = 0` enters power-down. The driver ignores `cpll_resetb` and checks `CRU_CPLL_CON6[15]` (`cpll_lock`) instead.
- **Contradiction — `GMAC_MAC_Address0_High[31]` (`AE`)**: Listed as `RO` with reset `0x0` [R p.1587, p.1668] while its description says *"This bit is always set to 1"* / *"This bit must be always set to 1"*. The driver writes bit 31 as `1`.
- **Missing — IEEE 802.3 Clause 22/40 PHY registers**: [R] only describes the SoC MDIO master, not PHY registers `0x00` (BMCR), `0x04` (ANAR), or `0x09` (1000BASE-T Control); those addresses and bit positions come from IEEE 802.3 (`0x02`/`0x03` and `0x11` are covered by `[Y]` in the given spec).
- **Missing — `MAC_Address0_Low`/`High` byte order**: [R pp.1668–1669] specify `ADDRLO = [31:0]` and `ADDRHI = [47:32]` without explicitly stating whether the first wire octet (`address[0]`) occupies bits `[7:0]` (used here, standard little-endian wire order) or `[47:40]`.
- **Missing — `CST`/`ACS` packet length table**: [R p.1604] cites *"Table, Packet Length based on the CST and ACS Bits"*, which is absent from the TRM.
- **Missing — `clk_csr_i` clock wiring and AXI OSR limits**: [R] does not explicitly state that `clk_csr_i` is `pclk_gmac1` (inferred from APB slave interface [R p.1577] and `pclk_php_root = clk_matrix_150m_src` [R pp.62, 84]), nor does it document the synthesized `GMAC_AXI_MAX_WR_REQ` / `GMAC_AXI_MAX_RD_REQ` limits for `DMA_SysBus_Mode` [R pp.1742–1743].
- **Missing — Reset hold/timeout durations**: [R] gives no minimum assertion/settle time for `CRU_SOFTRST_CON32.aresetn_gmac1` [R p.184] and no upper bound for `DMA_Mode.SWR` [R p.1741].
- **Missing — Pad drive strength / Schmitt trigger**: [R] specifies no RGMII drive-strength (`VCCIO3_5_IOC_GPIO3*_DS_*`) or `SMT` values; defaults are left untouched.
- **Omission in §25.6.5.3**: The MAC init guide [R pp.1808–1809] omits setting `GMAC_MAC_RxQ_Ctrl0.RXQ0EN = 2'b10`, even though `HW_Feature2.RXQCNT = 1` (2 Rx queues, [R p.1659]) leaves all Rx queues disabled at reset [R p.1628].
- **TRM Chapter 25 typos**: §25.6.5.1 step 4 [R p.1807] tells init to set `OWN=1` on TX descriptors too (empty TX ring must keep `OWN=0`); §25.6.5.1 step 7 [R p.1808] writes `OSP` instead of `OSF` (`DMA_CH0_Tx_Control[4]`, [R p.1749]); §25.6.5.5 step 4 [R p.1809] puts `PRXQ`/`RXQSTS` in `MTL_TxQ0_Debug` instead of `MTL_RxQ0_Debug` [R p.1739]; `DMA_CH0_Rx_Control[3:1]` [R p.1751] is named `RBSZ_3_0` though it is 3 bits wide (`RBSZ[2:0]`) for a 64-bit bus; Tables 25-17–25-28 [R pp.1814–1821] mislabel RX descriptors `TDES*`, Table 25-20 `BUF1V` [R p.1815] says `RDES1` instead of `RDES0`, Table 25-24 `PL` [R p.1820] prints bit `14` instead of `14:0`, and Table 25-12 [R p.1805] is titled `TDES2` instead of `TDES3`.
