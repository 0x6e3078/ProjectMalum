# malum-kext

IOKit drivers for the Pi 5's BCM2712 and RP1 hardware. We build them as freestanding C++20
(`-ffreestanding -nostdlib -Wall -Wextra -Werror`) and inject them into the macOS 27.2.1 XNU kernelcache.

The code that any board can use is in `core/kext/`, a chip's drivers are in a folder here, and what only the Pi 5 has is in
`boards/raspberry-pi-5/kext/` ([docs/BOARDS.md](../docs/BOARDS.md)). The tables name files without their folder.

## Drivers

| File | What it does |
|---|---|
| `v3d71_hw.cpp/.hpp` | VideoCore VII (V3D 7.1) GPU: page tables, buffer allocation, IOSurface imports, queued CLE, TFU and CSD jobs, IRQ completion and recovery. |
| `malum_v3d_service.cpp/.hpp`, [v3d_jobs.h](v3d71/v3d_jobs.h) | `MalumV3DAccelerator`: the request layouts shared with Metal, completion sequences, queue stats and scanout ownership. Selector 9 returns a framebuffer generation in word zero. |
| `display_bcm2712.cpp`, `display_edid.cpp`, `hdmi_kms_bcm2712.cpp` | HDMI display: IOMobileFramebuffer, EDID and CEA timings, hot-plug, independent HDMI outputs, HVS cursor and direct scanout. Only display planes can use the larger 4096 × 2160 × 4 DMA allocation limit. |
| `sdhci_bcm2712.cpp/.hpp` | SD card (SDHCI / eMMC2). An `IOBlockStorageDevice` subclass for the microSDXC holding the APFS root (`Macintosh HD` + `Data` volume group + System Cryptex). |
| `nvme_bcm2712.cpp/.hpp`, `nvme_msix.hpp`, `nvme_smart.hpp`, `nvme_smart_uc.cpp/.hpp` | NVMe 1.4+ on PCIe1 as an `IOBlockStorageDevice`: 64-bit PRP DMA, TRIM/DSM, CSTS.CFS reset recovery, periodic SMART telemetry in the IORegistry. There's also an `IOUserClient` for `NVMeSMARTLib.plugin` (client type 12, selectors 0/1/5/18, `copyout` checked). |
| `pcie_bcm2712.cpp/.hpp` | PCIe1 root complex bring-up for the external PCIe connector when the bootloader left it down: resets, windows, 54 MHz PHY setup, PERST# and link training, then BAR0 assignment. It follows the BCM2712 path of Linux `pcie-brcmstb.c` (raspberrypi/linux rpi-6.12.y). The generation comes from `pi5_pcie_gen=1..3`, else `dtparam=pciex1_gen`, else Gen 2. |
| `pcie2_diag.hpp`, `pcie2_diag_log.cpp/.hpp` | PCIe2 (the RP1 link) diagnostics, read-only. Logs the root complex's status, MISC/UBUS control and timeouts, AXI error data and QoS maps, the root port's command and status, the PCIe capability control/status registers and AER, as `[MALUM-PCIE2]` lines, once before the RP1 drivers start and once after. A summary line says whether UBUS error replies are suppressed (if not, an RP1 fault can become an SError) and whether any error bits are latched. The snapshot code only gets a read method, so it can't write. Off with `malum_pcie2_diag=0`. |
| `cpu_report.cpp/.hpp` | CPU operating points. Publishes the ARM frequency operating points (`voltage-states5-sram` on `IODeviceTree:/pmgr`) and an `IOStateReporter` (`MalumCPUClock`, `CPU Stats` / `PCPU`) that updates on every ARM clock acknowledgement, so Activity Monitor and Stats see all 4 cores and the live clock. |
| `vc_mailbox.cpp/.hpp` | VideoCore property mailbox: firmware clock control (`V3D` and `ARM` frequency), `gencmd` queries, power domains, die temperature, framebuffer allocation and a 1 s thermal watchdog that also runs the fan. |
| `hdmi_ddc.cpp` | The HDMI ports' control buses: EDID reads and SCDC writes, one transfer at a time. |
| `fan_pi5.cpp`, `fan_control.hpp` | The fan (RP1 PWM1 channel 3 on GPIO45, 50 MHz crystal clock) and its policy: modes, curve, target temperature, stall and temperature-failure handling. |
| `sysinfo_pi5.cpp/.hpp` | Board detection. Tells Pi 5, CM5 (eMMC/Lite), Pi 500 and Pi 500+ apart by firmware board revision, and publishes the LPDDR4X MR5 vendor, SPI EEPROM bootloader version, product/SoC names and Cortex-A76 cluster properties to `IODeviceTree`. |
| `firmware_fdt.hpp`, `fdt_cooling.hpp`, `fdt_console.hpp` | A bounded, freestanding FDT v17+ reader for the firmware DTB handed over in `/chosen/firmware-fdt`, plus fan and console route discovery. |
| `boot_device.cpp/.hpp`, `partition_map.hpp`, `storage_props.hpp`, `storage_media.hpp`, `block_io.hpp` | Root disk selection. Reads `/chosen/bootargs` (`root=PARTUUID=`) and `/chosen/bootloader` (`boot-mode`) from the firmware FDT, installs `/chosen/root-matching`, holds back non-startup SD/NVMe/USB disks until after `IOFindBSDRoot` and publishes `/chosen/boot-uuid`. |
| `eth_rp1_macb.cpp/.hpp`, `eth_tx.hpp`, `link_state.hpp` | RP1 gigabit Ethernet (`en0`). Cadence GEM with 64-bit SG DMA (512 RX / 1024 TX descriptors in 16 KiB uncached rings), an 8-slot TX bounce pool, SG splits at page boundaries, bounded reclaim-wait backpressure, hardware checksum offload and BCM54213PE link state over MDIO. The `EthTx*` counters on `MalumPi5Status` break TX stats down by reason. |
| `usb_storage_rp1.cpp/.hpp`, `usb_attachment.hpp`, `usb_bulk_storage.hpp` | RP1 USB mass storage: lock-free hot-unplug lifecycle (`Attachment`), BOT 1.0 framing with retry and reset recovery, chunks capped at 120 KiB on USB 2.0 and 256 KiB on SuperSpeed. Starting macOS from a USB drive is in the code, but hasn't been tried. |
| `rtc_bcm2712.cpp/.hpp` | `IORTC` backed by the DA9091 PMIC RTC through VideoCore mailbox tags: read and set the epoch, the alarm, and the RTC battery voltage. |
| `smc_pi5.cpp/.hpp`, `smc_keys.hpp`, `pmic_rails.hpp` | An `AppleSMC` subclass (`MalumPi5SMC` / `MalumPi5SMCClient`, selector 2) and Apple silicon-style `IOHIDEventService` thermal sensors (`0xFF00/0x0005`). They expose SoC and NVMe die temperatures, the DA9091 PMIC `VDD_CORE` voltage and current, all 14 PMIC rails on `MalumPi5Status`, and the RP1 PWM1 fan RPM (read-only). Malum's fan controller and overclock safeguards stay in charge. |
| `header_rp1.cpp/.hpp`, `rp1_bus.cpp/.hpp`, `serial_pl011.cpp`, `RP1IO.h` | 40-pin header (GPIO, I²C1, SPI0, UART0..4), opt-in with `malum_header=1`. GPIO bank 0 with BCM2712 MIP0 MSI-X edge interrupts, a DesignWare I²C1 polling master, a DW APB SSI SPI0 master, PL011 UART0..4 as `IORS232SerialStreamSync` (`/dev/cu.rp1-uart*`), a root-only `MalumRP1IOClient` user client (`RP1IO.h` + `drivers/rp1/tools/malum-header-io.c`), and target discovery from the firmware FDT. |
| `radio_policy.hpp`, `radio_pins.cpp/.hpp` | Which Wi-Fi and Bluetooth path a boot takes, the Wi-Fi restart budget, and the lock for the GPIO and pin registers that Wi-Fi, Bluetooth and the power button share. |
| `bluetooth_cyw43455.cpp/.hpp`, `bt_h4.hpp`, `bt_uart.hpp`, `bt_hci.hpp`, `bt_address.hpp`, `serial_stream.hpp`, `radio_boot_data.hpp` | CYW43455 Bluetooth, on unless `malum_bt=0`. BCM2712 C0/D0 pinctrl, `BT_ON` (GPIO 29) power sequencing, 16550A `uarta` at 3 Mbps, the external `BCM4345C0.hcd` downloaded from boot RAM (`malum_pack.py --bt-hcd`), `IORS232SerialStreamSync` (`BLTH` → `/dev/cu.BLTH`) with a `BlueTool` probe shim, plus a per-process `kern.hv_vmm_present=0` override for `bluetoothd` and `corebrightnessd` only (Safari/WebKit receive the truthful VM value so ordinary 2D web rendering works; WebGL/WebGPU are not claimed). |
| `pwrbtn_bcm2712.cpp/.hpp` | Power button, `MalumPi5PowerButton`. It's an `IOHIDEventService` built like the stock `AppleVirtualPlatformButtons` (from Pectin). An `IOTimerEventSource` on its own work loop samples the on-board/J2 button (gio bank 0 pin 20, active-low), debounces it (50 ms) and sends one Consumer/Power (`0x0C/0x30`) key event per edge, so loginwindow applies the Mac power-button policy. A button held at boot is never reported. Boot args: `pi5_pwrbtn=0/1/2` (off/on/observe), `pi5_pwrbtn_debounce_ms`, `pi5_pwrbtn_poll_ms`. The PMIC's long-press hard power-off doesn't use this pin. |
| `shutdown_pi5.cpp/.hpp`, `quiesce_policy.hpp` | Shutdown quiesce. `build_malum_kext.py` makes the shim's `halt_all_cpus()` call it, after the filesystems are unmounted and while the drivers are still alive. Before PSCI powers off or resets, it stops RP1 Ethernet DMA (GEM THALT, then TX and RX off), halts both RP1 xHCIs and sends the NVMe a normal shutdown (CC.SHN). Off with `malum_quiesce=0`. |
| `wifi_native.cpp/.hpp`, `wifi_native_*`, `wifi_sdio_*`, `cyw43455_*` | The macOS Wi-Fi menu, the default. A dead SDIO link or halted firmware restarts the chip up to three times in a row (`radio_policy.hpp`). Its own BCM2712 SDIO2 + DAT1 IRQ (`GIC SPI 274`), CYW43455 FullMAC firmware/CLM/NVRAM handed over in `/chosen/pi5-wifi-firmware`, `IO80211Controller`/`IO80211InfraProtocol`/`IOSkywalk` + WCL scan and join, and an in-driver IEEE 802.11i WPA2-PSK supplicant for the 4-way and group handshakes. The firmware stays out of the repo. |
| `apple_usb.cpp/.hpp`, `apple_usb_bridge.hpp`, `xhci_handoff.hpp`, `apple_usb_patches.py`, `apple_usb_dt.py` | Apple's USB stack, experimental (`--apple-usb`). Hands both RP1 xHCIs to Apple's `AppleUSBXHCIPCI` through the `vma2` virtual PCIe bridge: emulated config space, an INTx resolver, RP1 MSI-X edge interrupts (or a polled GIC pend), DWC3 host setup with a bounded handoff, RC_BAR4 DMA addressing, write-combined rings and non-coherent `IODMACommand` for data. A controller that doesn't come back from reset, lacks AC64 or has an out-of-range runtime block stays offline and its `AppleUSBXHCIPCI::start` returns false. The MSI-X interrupts and the handoff come from Pectin PR #19 (Cosmo). On hardware, full-speed HID works on the polled path so far. Details in [`docs/APPLE-USB-STACK.md`](../docs/APPLE-USB-STACK.md). |
| `rp1_msi.cpp/.hpp`, `rp1_interrupts.hpp` | RP1 MSI-X to MIP0 router, shared by the 40-pin header and the Apple USB path: message window (RC_BAR7), MSI-X table, APBS trigger mode, MIP0 masks and the EL2 SPI relay, plus firmware-FDT checks for the MIP0 wiring and the two RP1 USB hosts. From Pectin PR #19 (Cosmo). |
| `gen_vma2_kpi.py` / `vma2_kpi.hpp` | KPI linker generator. Pulls 391 XNU KPIs and 196 IOKit vtable slot offsets (AppleSMC, IOHIDEventService, IOUserClient, IOReporter, IORS232SerialStreamSync, IOAudioFamily and IO80211/IOSkywalk among them) straight out of your `vma2` kernelcache. |
| `build_malum_kext.py` | Builds and injects the kext. Compiles with per-file `-O2`/`-Os`/`-Oz` + `-fno-unroll-loops`, links with `ld.lld` into FairPlayIOKit's RO (`256 KiB @ 0xfffffe0008d00000`), RX2 (`188 KiB @ 0xfffffe0008d40000`, Wi-Fi and Bluetooth code), add-on slot (`64 KiB @ 0xfffffe0008d6f000`, empty, `addon_slot.h`), RX (`444 KiB @ 0xfffffe0008d88000`) and RW (`24 KiB @ 0xfffffe000ad1e000`) regions and into the padding at the end of `__DATA` (RW2, `15 KiB @ 0xfffffe000ae20340`, zero-initialised data of the files in `FAR_BSS_SOURCES`), checks each region's bounds and that no other kext owns it and patches the `bsd_init` entry hook. Takes `--brk-test-ro`. |

## Pi 5 boot arguments

These are the kext's defaults. Your packed image can already set some, like `malum_sdhci_rw=1`.

| Argument | Default | Effect |
|---|---|---|
| `malum_pi5` | `0` | `1` runs the Pi hardware stages before root discovery. |
| `malum_bootdev` | `1` | `0` turns off firmware-FDT `root=PARTUUID` matching and holding back non-startup disks before root. |
| `pi5_arm_mhz` | `0` | ARM target in MHz. Zero picks the firmware maximum. Positive values are clamped to the firmware limits. |
| `pi5_v3d_mhz` | `0` | V3D target in MHz. Same limits and same zero rule as ARM. |
| `malum_cpu_report` | `1` | `0` turns off CPU operating-point reporting (`IODeviceTree:/pmgr` `voltage-states5-sram` and the `MalumCPUClock` `IOStateReporter`). |
| `malum_dvfs` | `0` | `1` turns on the Cortex-A76 idle-to-boost DVFS governor. It boosts up to `pi5_arm_mhz` (or the firmware max), respects the 82 °C thermal drop and leaves the fan's overclock safeguard alone. |
| `malum_dvfs_ms` | `100` | Governor sampling period in ms (`20`–`1000`), with `malum_dvfs=1`. |
| `malum_dvfs_up` | `50` | Load on the busiest CPU, in percent (`10`–`95`), that boosts to the ceiling, with `malum_dvfs=1`. |
| `malum_dvfs_down` | `50` | `sampling_down_factor`: how many periods to hold after a boost (`1`–`100`), with `malum_dvfs=1`. |
| `malum_fan` | Clock dependent | `pios` up to 2400 MHz ARM, `frosty` above that. You can also pick `pios`, `quiet`, `frosty` or `max`. |
| `malum_smc` | `1` | `0` turns off the `AppleSMC` subclass and the `IOHIDEventService` thermal sensors. |
| `malum_pmic_s` | `30` | How often to poll the DA9091 PMIC ADC (`pmic_read_adc`), in seconds. Minimum 5, `0` turns it off. |
| `malum_nvram` | `1` | `0` leaves out the NVRAM controller (`MalumNVRAM`) that lets macOS publish `IONVRAM`, and with it the store below. |
| `malum_nvram_store` | `1` | `0` neither restores nor saves NVRAM variables, so they last until the next restart. Otherwise they are kept in `PI5NVRAM.BIN` on the startup disk's boot partition, if that file exists (see [INSTALL.md](../docs/INSTALL.md#nvram)). `ioreg -n MalumNVRAM` shows `MalumNVRAMStore`: `on`, or why not. |
| `malum_led` | `activity` | Pulses ACT dark on SD and NVMe requests. `steady` keeps the firmware level, `off` holds the opposite level. |
| `malum_rtc_charge` | No write | A positive decimal voltage in µV, clamped to the firmware range, or `max` for the firmware ceiling. Read the battery warning below. |
| `malum_sdhci_mhz` | `200` | SD bus speed limit in MHz, 1–200. Anything outside that range means 200. |
| `malum_sdhci_rw` | `0` | `1` allows writes through the SD block device. |
| `malum_sdhci_no_uhs` | `0` | `1` skips the 1.8 V UHS pass and stays at 3.3 V. |
| `malum_sdhci_no_dma` | `0` | `1` uses programmed I/O for SD transfers. |
| `malum_sd_direct` | `1` | SD transfers use DMA straight into the caller's buffer when its pages line up on cache lines. `0` copies everything through the 512 KiB bounce buffer, `2` only writes. |
| `malum_sd_irq` | `1` | An SD transfer polls for 20 µs, then sleeps until the controller interrupts. `0` polls for the whole transfer, which keeps one core busy. If the interrupt goes missing three times in a row, the driver polls again by itself. On `MalumPi5Status`, `SdInterruptDriven` shows which one is in use, `SdSleeps` counts the sleeps and `SdWaitsPolled` the waits that ended without one. |
| `malum_sd_retune` | `1` | SD error recovery after init. A CRC or timeout error at SDR104 or SDR50 re-runs CMD19 tuning before the retry. Two re-tunes with no good transfer in between, a tuning run that doesn't lock, or three errors at DDR50 drop the bus one step (SDR104 → SDR50 → DDR50 → HS). `BusMode`, `BusRetunes` and `BusSpeedStepDowns` on `MalumPi5SDHCI` show what happened. `0` keeps the old three plain retries. |
| `malum_sd_bench` | `0` | `1` runs an 8 MiB sequential read benchmark during SD init. |
| `malum_sd_removable` | `0` | `1` reports the startup microSD as removable/ejectable and logs `gio_aon[5]` insert/remove changes. That's presence only: the startup card is never re-initialized. |
| `malum_sd_hotplug` | `1` | When the startup disk isn't on the SD card: after root, watch SD_CDET_N (pull-up applied on `aon_gpio5`), bring up and publish an inserted card, unpublish it and power the slot off when it's removed, and support Eject. Hot-inserted cards follow `malum_sdhci_rw` (read-only by default). `0` turns this off. |
| `malum_sd_sysinfo` | `0` | `1` publishes the microSD reader for System Information > Card Reader: a registered `MalumPi5SDXC` (an `AppleSDXC`) with an unregistered `MalumPi5SDXCSlot` child carrying `Card Present` and `Card Characteristics` (type, product, manufacturer, date, revision, SD spec version, serial). Loads Apple's AppleSDXC kext for its classes. The block device does not move. |
| `malum_gpt_repair` | `0` | **Writes SD sectors 0 and 1**, whatever `malum_sdhci_rw` says. Only set it to `1` to recover a missing protective MBR and primary GPT signature from a valid backup header. |
| `malum_sdhci` | `1` | `0` never starts the microSD driver: no card is read, written or shown, not even one inserted later. |
| `malum_netdisk` | `0` | `1` attaches a disk image served by [`pi5_netdisk_server.py`](../malum-bmc/host/pi5_netdisk_server.py) on another computer, over the Pi's Ethernet port, as an extra disk after root. `2` makes it the startup disk: `root=PARTUUID=` in `cmdline.txt` must name its APFS partition, the microSD driver is never started, and macOS waits while the server is away. SSH and everything else keep working on the same cable. |
| `malum_netdisk_ip`, `malum_netdisk_server` | `0xC0A84D03`, `0xC0A84D01` | IPv4 addresses of the network disk client (its own address, not en0's) and of the server, as hex numbers: 192.168.77.3 and 192.168.77.1. |
| `pi5_pcie_gen` | `2` | PCIe generation 1–3 for NVMe link training when PCIe1 is down. Without it, `dtparam=pciex1_gen=<1..3>` in `config.txt` (firmware FDT `max-link-speed`) applies, and Gen 2 otherwise. If the firmware already trained the link (NVMe boot), we keep its speed. |
| `malum_nvme` | `1` | `0` skips Stage 2b PCIe1/NVMe bring-up, for boards with no NVMe HAT. |
| `malum_nvme_pollers` | `1` | How many NVMe I/O waiters poll the completion queue at once (1 to 63); the rest sleep until their command is done. One suits the Pi's 4 cores. Raise it where an XNU thread wakeup costs much more than a poll. |
| `malum_nvme_irq` | `1` | `1` lets the NVMe waiter that polls the completion queue sleep until the drive's MSI-X interrupt, after 20 µs of polling. The interrupt is tested once with an admin command, and after every controller reset. If it does not arrive, or goes missing three times in a row, the driver polls again. `0` always polls. On `MalumPi5Status`, `NvmeInterruptDriven`, `NvmeSleeps` and `NvmeWaitsPolled` mean the same as the SD ones. |
| `pi5_nvme_hmb_mb` | `128` | Cap in MiB on the NVMe host memory buffer offered to DRAM-less controllers, never more than the controller's HMPRE. `0` turns it off. `HMBPreferredPages` and `HMBAllocatedPages` on `MalumPi5NVMeController` show what was asked for and what was allocated. |
| `malum_quiesce` | `1` | At halt and restart, before PSCI: stops RP1 Ethernet DMA, halts both RP1 xHCIs and sends the NVMe a normal shutdown (CC.SHN), then waits for CSTS.SHST up to the drive's RTD3E clamped to 1–10 s, or 5 s if the drive doesn't report one. `0` publishes no `MalumPi5Quiesce` service and shuts down the old way. |
| `pi5_pwrbtn` | `1` | Power button. `0` leaves the pin alone and publishes no service, `1` sends the macOS power key, `2` only logs and counts presses. |
| `pi5_pwrbtn_debounce_ms` | `50` | Power-button debounce, 10–200 ms. |
| `pi5_pwrbtn_poll_ms` | `20` | Power-button sample period, 5–25 ms. |
| `malum_bt` | on with firmware | `0` leaves the onboard CYW43455 Bluetooth off. It is on when the image carries `BCM4345C0.hcd` (added by `malum-install`, or `malum_pack.py --bt-hcd`): the H4 UART appears as `/dev/cu.BLTH` and `kern.hv_vmm_present` reads 0 for `bluetoothd`. Without the firmware nothing is touched. |
| `malum_bt_irq` | `1` | `0` makes the Bluetooth UART driver poll instead of using its interrupt. |
| `malum_wifi` | on with firmware | Unset: the macOS Wi-Fi menu (`IO80211`/Skywalk/WCL) when the image carries the CYW43455 firmware (added by `malum-install`, or `malum_pack.py --wifi-firmware-dir`, which accepts only the pinned Raspberry Pi OS set unless given `--allow-unpinned-wifi-firmware`), otherwise off. `off` turns Wi-Fi off. `legacy` uses the older `wifi_bcm43455.cpp` `en1` driver and the `malum-wifi` command. |
| `malum_wifi_fast` | `13` | Sum of the Wi-Fi speed options to turn on, `0` for none: 1 DDR50, 2 DMA, 4 DAT1 interrupt, 8 no sleep under load, 16 receive window 64, 32 power save off, 64 more packet buffers, 128 separate queues for voice, video and background packets. `255` is all of them. Measurements: [`docs/WIFI_PERF.md`](../docs/WIFI_PERF.md) |
| `malum_usb_level` | `1` | With `malum_usb=apple`, RP1 sends the xHCI interrupts as level-triggered MSI-X and waits for an acknowledge after Apple's handler. `0` uses edge messages, as before. |
| `malum_wifi_diag` | `0` | Sum of switches for finding out why Wi-Fi frames get lost: 1 logs the firmware's totals that changed every five seconds and every event of a join, 2 stops asking for the noise level, 4 leaves the retry limits at the firmware's 7 and 6 instead of 15, 8 turns Bluetooth coexistence off in the Wi-Fi firmware, 16 sends everything at 24 Mbit/s, 32 answers scans with nothing while connected. None changes the transmit power. |
| `malum_wifi_wpa3` | `0` | `1` offers WPA3-Personal to macOS and joins WPA3-only networks. Not tried on a Pi yet; see [`docs/WIFI_PERF.md`](../docs/WIFI_PERF.md) |
| `malum_usb_quirks` | `1` | Programs the Pi 5 device tree's DWC3 settings on both RP1 xHCIs: AXI pipe limit 8 (field value 7), TX threshold of 2 packets with burst 8, park mode off for SS, HS and FS/LS, enhanced FS NAK handling, and no receiver detection in P3. `0` goes back to the earlier register values (pipe field 8, no quirk bits). |
| `malum_xhci_irq` | `0` | Opt-in RP1 xHCI MSI-X wakeup mode (`1` enables; default `0` keeps polling until verified on Pi 5 hardware). When enabled, checks the firmware FDT USB interrupt mask, quiesces controller state before routing (default edge; see `malum_xhci_irq_level`), self-tests both controllers with a No-Op command TRB, and falls back to polling on self-test failure, missed interrupts, or an empty-ISR storm. |
| `malum_xhci_irq_level` | `0` | With `malum_xhci_irq=1`, selects RP1 MSI-X trigger mode for xHCI0/xHCI1: `0` uses edge-triggered MSI-X matching Pi 5 `rp1.dtsi`; `1` uses level-triggered MSI-X with APBS acknowledge after MMIO readback. |
| `malum_eth_irq` | `1` | The Ethernet worker sleeps until the GEM's interrupt. The interrupt is tested when the port starts; if it does not arrive, the worker polls. `0` makes it poll always. `MalumEthInterruptDriven` in `ioreg -r -n ethernet` says which is in use, next to the packet, drop and wakeup counters. |
| `malum_eth_tso` | `1` | macOS hands over TCP frames of up to 64 KiB and the driver cuts them into segments, with checksums from the GEM. `0` leaves the cutting to macOS. |
| `malum_eth_txkick` | `1` | Restarts the Ethernet transmitter when it sits idle with frames still queued. `EthTxRestarts` on `MalumPi5Status` counts the restarts. `0` leaves it alone. |
| `malum_pcie2_diag` | `1` | Logs the PCIe2 (RP1 link) root-complex control, timeout, link and AER registers before and after the RP1 drivers start, as `[MALUM-PCIE2]` lines. It only reads. `0` skips it. |
| `malum_usb` | Malum xHCI | `apple` leaves the controllers to AppleUSBXHCIPCI with RP1 MSI-X interrupts and polls any controller whose MSI-X setup fails. `apple-poll` does the same with 1 ms polling only. `malum_pack.py --apple-usb-layout` sets `apple` unless `--extra-args` says otherwise. Both need the [Apple USB build and device tree](../docs/APPLE-USB-STACK.md). |
| `pi5_v3d_irq` | `1` | Enables V3D hub and core interrupts from the packed device tree. |
| `pi5_v3d_irq_spin` | `200` | How long to spin before waiting for an interrupt, in microseconds. |
| `pi5_v3d_qspin` | `60` | Queue worker spin time in microseconds. |
| `pi5_v3d_wspin` | `50` | Completion waiter spin time in microseconds. |
| `pi5_v3d_pipe` | `1` | Lets compatible jobs overlap binning and rendering. |
| `pi5_v3d_d4` | `1` | Skips redundant cache maintenance for buffers with no CPU mapping. |
| `malum_bo_cache` | `1` | GPU buffers are cached for the kernel from the start. `0` allocates them uncached, as older versions did: clearing a new buffer is slow. `V3DBuffersCleared`, `V3DBuffersClearedBytes` and `V3DBuffersClearUs` in the GPU's `PerformanceStatistics` count the clearing. |
| `malum_bo_bench` | `0` | `1` measures allocating, clearing, reading and writing 1, 8 and 32 MiB buffers in both modes once at startup (`[malum:bo]` lines). |
| `pi5_v3d_mmu_fatal` | `0` | `1` fails a job on any GPU MMU fault. At `0`, binning and rendering run past page-table-invalid faults (counted as `V3DSoftMmuFaults`, the newest one in `V3DSoftFaultJob`, `Address`, `Buffer` and `Flags`); see `v3d_mmu_fault.hpp`. `V3DLastFailure` and its `Job`, `Address`, `Buffer` and `Us` describe the last job that failed, also at a timeout; `v3d_jobs.h` explains the bits. |
| `pi5_v3d_selftest` | `1` | Runs TFU and compute diagnostics during GPU init. |
| `malum_header` | `0` | `1` turns on the RP1 40-pin header drivers (GPIO, I²C1, SPI0, UART0..4) for the interfaces enabled in the firmware FDT. |
| `malum_hdmi_audio` | `0` | `1` publishes the HDMI audio output (LPCM in stereo, 5.1 and 7.1 at 32 to 192 kHz, 16 bit: what the monitor's EDID lists and the video mode has room for) as a CoreAudio device. Clean-room driver, see [docs/CLEANROOM-HDMI-AUDIO.md](../docs/CLEANROOM-HDMI-AUDIO.md). |
| `malum_hdmi_audio_offset` | `512` | Frames CoreAudio keeps between its writes and the DMA (64 to 3072); by default twice that above 48 kHz and four times above 96 kHz. Raise it if `MalumAudioUnderrunsSteady` counts up; every 48 frames add 1 ms of delay at 48 kHz. |
| `malum_hdmi_audio_test_sad` | `0` | For silent tests only: one short audio descriptor and its speakers, `0x`, the first speaker byte and the three EDID bytes (`0x097f01` = stereo, 32 to 192 kHz, 16 bit; `0x4f0f7f07` = 7.1, 32 to 192 kHz, 16 to 24 bit), added to those of the monitor, so that formats it does not take can be set up. Sound in such a format may be noise. |
| `malum_hdmi_audio_unproven` | `0` | Also offer what the monitor lists but nobody has verified on this hardware: `1` = 20 and 24 bit, `2` = 7.1 at 176.4 and 192 kHz, `3` = both. |
| `malum_hdmi_audio_thr` | `0` | Non-zero: raw value written to the MAI FIFO threshold register instead of the driver default, for tuning on the Pi. |
| `malum_hotplug` | `1` | Polls both HDMI connectors. `0` keeps whatever was connected at boot, `2` reports connected at startup no matter what. Without a monitor, macOS keeps drawing the first display while an add-on (`addon_slot.h`) reads it, at 1920x1080 if none was there at startup, and lets it go 30 s after the add-on stops. |
| `malum_dual_hdmi` | `1` | Publishes independent displays when it can. This also turns on display-directed swaps with one active sink. `0` skips registering the second display. |
| `malum_dual_direct` | `0` | With two displays, `1` draws a picture straight into its display's back buffer instead of copying it there. Not tried with two monitors yet. One display always works that way. |
| `malum_edid_colors` | `0` | `1` tells macOS the colours that the display reports instead of sRGB. On a display with many colours, 8-bit windows then look too strong: the compositor converts only video and RGBA16Float pictures. |
| `malum_hdr` | `0` | `1` offers HDR10 to macOS on a display that shows it. macOS then turns it on by itself, and its own settings can't turn it off. `cmdline.txt` wins over the boot-args; there, `2` turns a packed `1` off again. |
| `malum_scanout_buffers` | `3` | How many framebuffers each HDMI display flips between: `2`, `3` or `4`. With `2` a new frame can't start until the display has taken the last flip, which holds the desktop to every other refresh when a frame doesn't fit in what's left of one. With `3` or `4` there is always a free buffer and a flip replaces one the display hasn't taken yet. Each extra buffer costs one framebuffer of memory (about 8 MiB at 1080p); if it can't be allocated, fewer are used. `cmdline.txt` wins over the boot-args. |
| `malum_display_off` | `0` | Brings earlier display behaviour back, to compare both on one image; add the numbers up, `7` is all of it. `4`: WindowServer is not told when its swaps reach the screen (IOMobileFramebuffer frame info), so its timer keeps a phase of its own; `MalumSwapNotices*` in the accelerator's `PerformanceStatistics` counts what it is told. `2`: display sleep only asks the firmware to blank, instead of also emptying the HVS display lists. `1`: the pointer moves only after the desktop frame of its swap was presented, and further swaps of the same client wait for that frame. The `MalumCursor*`, `MalumSubmit*` and `MalumSwapLock*` counters in the accelerator's `PerformanceStatistics` show the difference. `cmdline.txt` wins over the boot-args. |
| `malum_underscan` | Unset | Shrinks the first display's picture inside the HDMI timing, for TVs that cut off the edges: a percent up to 25 (`5`, `2.5`), `h,v` pixels per side or `left,top,right,bottom` pixels. `malum_underscan1` does the same for the second display. See [docs/OVERSCAN.md](../docs/OVERSCAN.md). |
| `malum_underscan_ui` | `1` | Marks every HDMI timing as overscanned so Displays settings always shows the Underscan slider. `0` leaves the flag clear. |
| `pi5_hdmi_probe` | `0` | Logs HDMI hardware state at startup. |
| `pi5_kms` | `1` | `1` lets the kext program BCM2712 HDMI modes itself ([how that engine was written](../docs/CLEANROOM-HDMI.md)). `0` leaves the mode to the firmware. |
| `malum_hb` | `0` | `1` starts the freeze probe: a read-only thread that sleeps 100 ms at a time and logs `[malum:heartbeat]` lines for late timer wakeups (`LATE`), an interrupt pending in the GIC that the CPU doesn't see (`NOIRQ`), a virtual timer more than 20 ms overdue (`TMR`), and an `HB` summary every 60 s. It also publishes the interrupt counters (`MalumInterrupts` on `MalumPi5Status`, layout in `freeze_probe.hpp`) every second. `pi5_hb` is accepted too; `malum_hb=0` wins over `pi5_hb=1`. |
| `pi5_hb` | `0` | Pectin's name for `malum_hb`, accepted as an alias. |
| `malum_trapstat` | `0` | `1` turns on the trap census: every EL0 instruction the EL1 shim rewrites or emulates is counted by instruction class (`RCPC2`, `LDRAA`, `JSCVT`, `PACRET`, ...), by what the shim did with it, by process and, for the emulated ones, by PC. `[malum:trap]` lines report each 10 s interval that had traps (`N` of 2 or more reports every `N` seconds instead), and the totals since boot are the `TrapCensus` property of `MalumPi5Status`. The kernel's EL1 shim has to come from the same tree. |
| `malum_pacrw` | `1` | Whether the EL1 shim may rewrite PAC instructions in libcorecrypto's pages, which it otherwise emulates on every execution. `1` rewrites them only when `fips_mode` has bit `0x4` or `0x40` set, because then `cc_fips_test` never runs the HMAC over that code ([details](../core/kernel/README.md#preserving-the-userspace-corecrypto-self-test-on-26b131)). `0` never rewrites them; `2` always does, for installs whose `cc_fips_test` doesn't run the self-test. The choice is logged once as `[malum:trap] corecrypto pages: ...`. |
| `malum_flagm_patch` | `7` | Trap fast paths, a bit mask. `1` lets the EL0 synchronous vector emulate the FEAT_FlagM instructions Rosetta 2 emits (CFINV, RMIF, SETF8, SETF16, AXFLAG, XAFLAG) and the FJCVTZS and FRINT32Z/32X/64Z/64X traps of JavaScript JITs itself, instead of sending each trap through XNU to the EL1 shim (`core/kernel/flagm_fast.S`); `2` makes the shim replace a FlagM instruction by a NOP the first time it traps when the flags it writes are dead (`core/kernel/flagm_sites.h`, which assumes no flag is passed across a call or return); `4` replaces a FRINT32Z in the code that JavaScriptCore generates in Apple's programs by a SCVTF that does as well there (`core/kext/frint_site.h`, `core/kext/jit_code.cpp`); `7` is all; `0` turns all off. The vector path stays off while `malum_trapstat` is on. Logged once as `[malum:trap] flagm: fast=... nop=... frint=...` and kept in the `TrapShim` property of `MalumPi5Status`. The kernel's EL1 shim has to come from the same tree. |
| `malum_image4_wait` | `0` | `1` lets AppleImage4 wait for the AES engine that the Pi does not have, as before. IOKit then never becomes quiet. Read by the kernelcache patch in `core/kernel/image4_gate.S`, not by the kext. |
| `malum_tlb_pages` | `1` | Read by the EL2 stub, not the kext. The kernel flushes up to 256 pages from the TLB one by one, and larger regions by address space. `0` leaves the kernel as translated: any flush of two or more pages empties the TLB of all four cores. |
| `malum_rosetta_cpu` | `3` | The CPU every x86_64 (Rosetta 2) thread runs on; the EL1 shim binds them all to one CPU so translated code sees x86's memory ordering. A value past the last CPU means the last one (the kext caps it with `ml_get_cpu_count()`), and values above 63 count as 63. Move it off a CPU that services a busy device interrupt. Logged as `[malum:trap] x86_64 threads run on CPU ...` and kept as `RosettaCPU` in the `TrapShim` property of `MalumPi5Status`. |
| `fips_mode` | Unset | corecrypto's own flags, passed on by `cc_fips_test`; the integration boot-args set `4`, which skips the userspace self-test. The kext only reads it for `malum_pacrw`. |
| `malum_devfused` | `0` | At `0`, Malum sets `effective-production-status-ap` in `IODeviceTree:/chosen` to `1`: a Pi 5 is shipping silicon, while the Apple VM device tree says dev-fused prototype, which apps like Geekbench read. `1` keeps the booted value. Geekbench also reads `hw.engineering_sample`; `malum_pack.py` boots XNU with `-engineering_sample_hide_status`, so it reads 0. |
| `pi5_res` | Unset | Optional `WxH` override for the framebuffer resolution, e.g. `1920x1080` or `1280x720`. |
| `malum_dvfs_boost_ms` | `350` | Input/activity DVFS boost duration in milliseconds (`0` to `2000`) when `malum_dvfs` is enabled. |
| `malum_nvme_hmb_mb` | `64` | Caps NVMe Host Memory Buffer allocation in MiB (up to `256`; `0` disables HMB). Alias: `pi5_nvme_hmb_mb`. |
| `malum_nvme_zeromap` | `1` | Enables zero-map DMA for NVMe I/O buffers. `0` disables zero-map DMA. |
| `malum_nvme_vptr_cache` | `1` | Enables virtual-to-physical translation caching for NVMe transfers (`0` disables). |
| `malum_nvme_posted_db` | `1` | Maps NVMe doorbell registers as posted Device-GRE memory (`0` falls back to Device-nGnRnE BAR0). |
| `malum_nvme_fast_barriers` | `1` | Uses lightweight barriers on the NVMe submission/completion fast path (`0` uses full barriers). |
| `malum_nvme_fast_4k` | `1` | Enables the 4 KiB single-page fast path in the NVMe driver (`0` disables). |
| `malum_nvme_dc_ivac` | `2` | Cache-invalidation mode for NVMe reads (`0` to `2`; `2` uses targeted `dc ivac` invalidation). |
| `malum_nvme_mdts_kb` | `1024` | Caps maximum NVMe data transfer size in KiB (`256` to `2048`). |
| `malum_nvme_apst` | `0` | `0` disables NVMe Autonomous Power State Transitions for lower latency; `1` keeps the drive default. |
| `malum_nvme_unmap` | `1` | Enables NVMe Dataset Management (TRIM/UNMAP) support (`0` disables). |
| `malum_nvme_lowqd_spin_us` | `1` | Low-QD foreground read spin window in microseconds (`0` = early-yield only; non-zero enables predictive adaptive spin). |
| `malum_nvme_bg_chunk_kb` | `256` | Enables adaptive NVMe background write chunking with the given chunk size in KiB (`0` disables). |
| `malum_nvme_bg_fg_window` | Default | Foreground activity window size (`1` to `4`) for NVMe adaptive background write chunking. |
| `malum_nvme_fg_reserve` | Default | Hardware I/O slots reserved for foreground traffic (`0` to `15`) during adaptive background chunking. |
| `malum_nvme_fg_grace_us` | Default | Foreground grace window in microseconds before background writes resume full throughput. |
| `malum_nvme_bg_starve_us` | Default | Maximum background write starvation threshold in microseconds (`1000` to `250000`). |
| `malum_nvme_bg_pace_us` | `0` | Base inter-chunk pacing delay in microseconds for NVMe background writes (`0` disables pacing). |
| `malum_nvme_bg_credit_kb` | Default | Background write burst credit in KiB when pacing is enabled (`0`, or `256` to `8192`). |
| `malum_nvme_bg_credit_min_kb` | Default | Minimum background write chunk size in KiB under credit pressure. |
| `malum_nvme_fg_target_us` | Default | Target foreground read latency in microseconds (`100` to `2000`) for adaptive background pacing. |
| `malum_nvme_bg_debt_max_us` | Default | Maximum pacing debt cap in microseconds (`malum_nvme_bg_pace_us` to `2000`). |
| `malum_pcie_aspm` | `0` | `1` allows PCIe Active State Power Management; `0` keeps ASPM disabled for lower NVMe latency. |
| `malum_pcie_mps` | Auto | Overrides PCIe Max Payload Size in bytes (`128`, `256`, or `512`, clamped to common link capability). |
| `malum_pcie_exttag` | `1` | Enables PCIe 8-bit Extended Tag Field when supported by the endpoint (`0` disables). |
| `malum_pcie_mrrs` | Auto | Overrides PCIe Max Read Request Size in bytes (`128` to `4096`, at least `MPS`). |
| `malum_sync_boot` | `0` | `1` forces synchronous driver initialization during boot instead of overlapping independent stages asynchronously. |

> [!WARNING]
> RTC charging needs a compatible rechargeable cell. Check the cell's rated charge voltage first, because the
> firmware maximum can be higher. Never charge a primary cell, and don't use a lithium-ion cell. See the
> [Raspberry Pi RTC guidance](https://www.raspberrypi.com/documentation/computers/raspberry-pi.html#real-time-clock-rtc).

Leaving `malum_rtc_charge` out leaves the firmware setting alone. `ioreg -r -l -n MalumPi5RTC` shows
`RTCChargeMicrovolts`.

`ioreg -r -l -n MalumPi5Status` shows boot results and watchdog samples. `ThrottleFlags` is the raw firmware
word, with history in bits 16–19. `ThrottleStickyFlags` keeps the four conditions in bits 0–3 for the rest of
the boot: under-voltage, ARM capping, throttling and the soft temperature limit, in that order. A zero validity
flag means the last read failed.

## Building

```bash
python3 core/kext/build_malum_kext.py \
  --kc-ref /path/to/vma2_arm64.img \
  --kc-in  /path/to/vma2_arm64_e.img \
  --kc-out /path/to/vma2_arm64_e.img
```
