# RK3588

What the boards with Rockchip's RK3588 share. So far it is enough for a kernel that prints to the serial console, on one core, for Ethernet and a clock on the Orange Pi 5, and for reading an NVMe drive on
the Orange Pi 5 Plus.

| File | What it does |
|---|---|
| `malum_platform.hpp` | Where the devices are |
| `rk3588_entry.cpp`, `rk3588_board.hpp` | Where our code starts in the kernel. It calls the board's own file in `kext/`, which starts and stops the drivers |
| `nvme_rk3588.cpp` | The chip's part of core's NVMe driver, read-only. It uses the PCIe link as the boot loader leaves it, and asks the drive instead of waiting for an interrupt |
| `pcie_link_rk3588.hpp` | Speed and width of the link, from the controller's own configuration space |
| `boot_device_rk3588.cpp` | Tells core's driver that the kernel may start from the drive |
| `boot/rk3588_pack.py` | Makes the boot image, one file for U-Boot's `booti`. Each board has a small script that calls it |
| `boot/rk3588_start.S`, `rk3588_loader.c` | The first code in the image: copies the parts to where they belong |
| `boot/rk3588_el2.S`, `rk3588_el2.c` | The EL2 stub: answers what Apple's kernel asks of a hypervisor, and passes PSCI on to TF-A |
| `boot/rk3588_boot_data.py` | Where everything goes in memory, Apple's device tree and `boot_args` |
| `boot/rk3588_console.py` | Lets the kernel's console use the chip's 16550 instead of a PL011 (7 instructions) |
| `boot/rk3588_timer_irq.py` | Lets the kernel take the timer as an IRQ |
| `rk3588_gmac*.?pp`, `rk3588_eth*.?pp` | Ethernet: GMAC1 with a YT8531, as `en0`. The pins and the PHY's reset are the Orange Pi 5's |
| `rtc_*.?pp`, `i2c_rk3588.hpp` | Read the HYM8563 on I2C6 at boot (`I2C6_M3` on Orange Pi 5, `I2C6_M0` on Radxa ROCK 5B) and save calendar corrections |
| `rk3588_gpu.cpp`, `rk3588_gpu_power.hpp` | Optional Orange Pi 5 Mali-G610 power, clocks, reset, ID and IRQ probe (off unless `malum_mali=1`) |
| `rk3588_display.cpp`, `rk3588_hdmi_*`, `hdptx_rk3588.hpp` | TX0, DDC and VP0 on the Orange Pi 5. [Board test](../../../boards/experimental/orange-pi-5/README.md#hdmi) |
| `rk3588_usb2*.?pp` | USB 2.0: companion OHCI (`0xfc840000`/`0xfc8c0000`) + native `IOHIDDevice` bridge for keyboards, mice, and 1-level hubs |
| `rk3588_dwmmc*.?pp` | Storage: Synopsys DesignWare `dw_mmc` microSD (`0xfe2c0000`) `IOBlockStorageDevice` using FIFO PIO |
| `rk3588_fan*.?pp` | Thermal & fan: 7-channel TSADC (`0xfec00000`, 120 °C CRU shutdown) and 20 kHz PWM1 fan controller (`0xfd8b0010`, `GPIO0_C0` / `PWM1_M0`) |
| `rk3588_apple_usb*.cpp`, `rk3588_usb3_proto.hpp`, `boot/rk3588_usb3_patches.py` | USB 3.0: Synopsys DWC3 xHCI (`0xfc400000`/`0xfcd00000`) through Apple's `AppleUSBXHCIPCI` stack |
| `rk3588_power_proto.hpp` | Tells whether a part of the chip has power, before a driver touches it |

**Interrupts.** The chip has a GICv3 (a GIC-600), and Apple's own driver for one is in the kernel, so there is no driver for it here. Two things are
different from Apple's virtual machine. TF-A keeps the GIC's security on, so the timer cannot be moved to Group 0 and comes as an IRQ and not
as an FIQ. The kernel then acknowledges it and does nothing, over and over; `rk3588_timer_irq.py` has it call the clock's handler. And the cores are
numbered in Aff1, the four Cortex-A76 from 4 on, which Apple's driver does not expect. With the one core that the boot loader runs on, number 0, that makes no
difference yet.

Because of that security Group 0 is not the kernel's. The kernel still writes two of its registers at the start (`ICC_BPR0_EL1`, `ICC_IGRPEN0_EL1`). The
Orange Pi 5 Plus's TF-A lets that pass, the Orange Pi 5's vendor TF-A v2.3 resets the board without a message. So the EL2 stub takes these accesses and ignores them.

**U-Boot's device tree.** The loader copies it to `0x42000000`, between the EL2 stub and the kernel's memory, and the drivers read a board's own values there:
the MAC address, the serial number and Ethernet's transmit delay. If U-Boot passes none, Ethernet stays off and says why.

**RAM.** The kernel gets one block. A board either takes a fixed 2.7 GiB below 4 GiB, or sets `dynamic_ram` in its `Board`: then the loader reads the RAM
and what the firmware has reserved from U-Boot's device tree, and takes the RAM above 4 GiB if there is enough, else what is below. From `0x42200000` to the
kernel's memory below 4 GiB nothing is used by macOS on any board: that is for devices that only have 32-bit addresses, such as Ethernet.

**Display.** On the Orange Pi 5 the loader checks the two 8 MiB banks in `[0x41000000, 0x42000000)` against the firmware
reservations and the loaded image. Each holds a linear BGRA desktop and a 128 × 128 pointer at its end. Only the kernel maps
these banks. The compositor copies task-owned IOSurfaces into the inactive banks and VP0 loads their addresses at frame start.
The interrupt acknowledges FS and records the time. A timeout keeps the old banks busy until an interrupt or a hardware reset.
The load sequence assumes the current single CPU. Run `python3 -m unittest tests/test_rk3588_hdmi.py` with Clang and its sanitizers.

## Where the details come from

| What | From |
|---|---|
| Addresses of the UART, the GIC and the ITS; the timer's 24 MHz | Linux's `rk3588-base.dtsi`, "GPL-2.0+ or MIT", used under MIT. Read on an Orange Pi 5 Plus: `0xfe640000` and `0xfe660000` answer as an ITS (`GITS_PIDR2` = `0x3b`, a GICv3's; `GITS_IIDR` = `0x0201743b`) |
| Address of the registers of the PCIe controller with four lanes ("dbi"), and of the window behind which its devices are | Linux's `rk3588-extra.dtsi`, "GPL-2.0+ or MIT", used under MIT. The registers are at the same address in the TRM (Part 1, Table 1-1, p. 20) |
| Whether the controller has power, and which bit says so | Rockchip's RK3588 TRM Part 1 V1.0, with page numbers in `rk3588_power_proto.hpp` |
| The controller's registers | None are used but its configuration space, which is the same for all PCI Express devices, and nothing is written there. Written from general knowledge of PCI Express; the Raspberry Pi's driver reads the link's state the same way |
| Memory has the same address for a device as for the processor | Measured: the drive's reads arrive at the address of the RAM |
| Registers of the UART | A 16550's, which are common knowledge; that they are 4 bytes apart is from the same `.dtsi` |
| EL2, the GIC's registers, PSCI | Written from general knowledge of Arm's architecture and tried in QEMU and on the board. Arm describes them in DDI 0487, IHI 0069 and DEN0022, which were not opened for this |
| Memory layout, what the kernel asks of the stub, the timer as an IRQ | Malum, and measurements on an Orange Pi 5 Plus |
| Registers, descriptors, clocks, resets, pins and start order of GMAC1, and its power | Rockchip's RK3588 TRM Part 1 V1.0, with page numbers in the code and in [docs/clean-room/rk3588-gmac.md](../../../docs/clean-room/rk3588-gmac.md). An earlier version had them from Linux and U-Boot. This one was written again from the manual, without the earlier code |
| Which pins GMAC1 uses, the PHY's reset and its timing | The Orange Pi 5's device tree, as U-Boot loads it |
| RGMII, its delays and the PHY's status | [docs/clean-room/rk3588-gmac.md](../../../docs/clean-room/rk3588-gmac.md): the TRM, the YT8531's datasheet, and measurements on an Orange Pi 5 |
| The video decoder's power, clocks and reset, and the memory unit in front of it (`rk3588_vdec_power.hpp`, `rk3588_iommu.hpp`; no driver uses them yet) | The TRM, with page numbers in the code, and measurements on an Orange Pi 5 Plus. An earlier version had them from GPL drivers. These were written again from the manual, by a writer without the earlier code: [docs/clean-room/rk3588-video-decoder](../../../docs/clean-room/rk3588-video-decoder/README.md) |
| `rk3588_ram.c` | Gemini followed `boards/raspberry-pi-5/boot/stage1_ram.c` and a design based on Apple's published XNU and the kernel image. Its session log shows no Linux or U-Boot source opened. Claude connected it to the loader and reserved memory for drivers. Before that, a Claude session on the first version of this port had read U-Boot's code that loads the device tree and reserves memory for it (`common/image-fdt.c`, parts of `lib/fdtdec.c`). It did not write this file, and a comparison by script with Linux, libfdt and U-Boot found nothing copied. Codex revised the RAM checks without those sources. A later change, that a pool with `alloc-ranges` takes no RAM, is by Claude, from the device tree that U-Boot gives on an Orange Pi 5 Plus. |
| I2C6 and the HYM8563 | Written from the TRM, see [docs/clean-room/rk3588-i2c.md](../../../docs/clean-room/rk3588-i2c.md) |
| GPU clocks, gates, power, memory repair and resets | Rockchip's RK3588 TRM Part 1 V1.0, page numbers in `rk3588_gpu_power.hpp`. GPLL divided by 12, voltage left as U-Boot sets it |
| Mali-G610 (`drivers/experimental/mali-g610/`) | Adapted from Linux v6.14 Panthor (`panthor_gpu.c`, `panthor_regs.h`, `panthor_device.h`, `panthor_mmu.c`, `panthor_fw.c`, `panthor_fw.h`, `panthor_heap.c`, `panthor_sched.c`, "GPL-2.0 or MIT", used under MIT; see `drivers/experimental/mali-g610/panthor.txt` and `README.md`). Stage-1 4 KiB translation tables follow Arm DDI 0487B.a D4; CS instructions follow Mesa 26.3.2 `v10.xml` (MIT) |
| HDMI TX0 and VOP2 | The TRM, Parts 1 and 2, with page numbers in the code. DDC, packets, VP0's dividers and the pre-scan delay are adapted from Rockchip's edk2-rk3588 sources under [BSD-2-Clause-Patent](../../../THIRD_PARTY_NOTICES.md#rk3588-display). Codex wrote it from these. The first version gave no picture on the board. A new Claude session fixed that with only these sources and the board's measurements, see [its task](../../../docs/clean-room/rk3588-hdmi-task.md). A comparison by script with Linux v6.14 and with an earlier version, which had its registers from Linux and is not here, found nothing copied |
| The HDMI PHY, `hdptx_rk3588.hpp` | The TRM. Written by Gemini without other sources: [docs/clean-room/rk3588-hdptx.md](../../../docs/clean-room/rk3588-hdptx.md) |
| IOMobileFramebuffer, frame notices and the pointer | 0x6e3078's ROCK 5B display code from pull request #57, Malum's Raspberry Pi 5 display code, and measurements on 26B131. The timing is CTA-861's VIC 16 |
| USB 2.0 EHCI/OHCI bases, CRU clocks/resets, `USB2PHY2/3_GRF`, `PMU1CRU`, and `GPIO4_B0` VBUS | Rockchip's RK3588 TRM (Part 1 pp. 144, 187, 188, 200, 354, 946, 1186, 1264), Linux's `rk3588-rock-5b.dts` ("GPL-2.0+ or MIT", used under MIT), and OpenHCI 1.0a / EHCI 1.0 / USB 2.0 / USB HID 1.11 specifications |
| DesignWare `dw_mmc` microSD registers, FIFO PIO, and SD 2.0/3.0 commands (`0xfe2c0000`) | Rockchip's RK3588 TRM (Part 1 PMU p. 1264, Part 2 SDMMC), Synopsys DesignWare Mobile Storage Host Databook, SD v3.01 spec, and `rk3588-base.dtsi` ("GPL-2.0+ or MIT", used under MIT); see [docs/clean-room/rk3588-dwmmc.md](../../../docs/clean-room/rk3588-dwmmc.md) |
| DWC3 xHCI bases, GIC-600 SPIs, DWC3 global registers/quirks, `USB2PHY1_GRF`, `PMU1CRU`, and `GPIO4_B0` VBUS | Rockchip's RK3588 TRM (Part 1 pp. 354, 946, 1186, 1264), Linux's `rk3588-rock-5b.dts` ("GPL-2.0+ or MIT", used under MIT), FreeBSD's `sys/dev/usb/controller/dwc3/dwc3.h` (BSD-2-Clause; see `THIRD_PARTY_NOTICES.md`), Malum's `drivers/rp1/xhci_handoff.hpp` (MIT), and the xHCI 1.1 specification |
| TSADC thermal sensor registers, `rk3588_temps[]`, PWM1 V2 registers, CRU/PMUCRU clocks & resets, and `PMU2_IOC` `GPIO0_C0` -> `PWM1_M0` pinmux (`rk3588_fan*.?pp`) | OpenBSD `sys/dev/fdt/rktemp.c`, `rkpwm.c`, `rkclock.c`, `rkpinctrl.c` (ISC; see `THIRD_PARTY_NOTICES.md`), OpenBSD `rkclock_clocks.h` (Public Domain), and Linux's `rk3588-base.dtsi`, `rk3588-base-pinctrl.dtsi`, `rk3588-rock-5b-5bp-5t.dtsi` ("GPL-2.0+ or MIT", used under MIT) |

No code, table or order of steps is from a GPL driver. Gemini, Claude and Codex are AI models. Claude wrote the files other than Ethernet's, the clock's, HDMI's, `rk3588_ram.c` and the GPU driver for the board's owner. It has read GPL drivers for
other parts of this chip, but for none of the parts that these files cover. One of those is Linux's `pcie-dw-rockchip.c`, read for the interrupts of another driver; nothing from it is in `nvme_rk3588.cpp`,
which uses the controller as the boot loader leaves it.

## Not there yet

- Writing to the drive, its interrupt, and starting the PCIe link without the boot loader
- The other seven cores, and on a board without `dynamic_ram` everything above 2.7 GiB
- A clock driver on the Orange Pi 5 Plus: the kernel waits about a minute for one and starts in 1970
- Programs with 4 KiB pages, as x86 ones have, on this core. The EL1 shim (`core/kernel/malum_el1_shim.c`) makes a changed instruction visible with `IC IVAU` of
  the kernel's own address, and a Cortex-A55's instruction cache is indexed by virtual address. With macOS's 16 KiB pages both addresses have the same index: on
  an Orange Pi 5 Plus with macOS, 15 million changes flushed through another address were all seen on the A55 cores. Not tried with 4 KiB pages
