# malum-kext

IOKit drivers for the Pi 5's BCM2712 and RP1 hardware. We build them as freestanding C++20
(`-ffreestanding -nostdlib -Wall -Wextra -Werror`) and inject them into the macOS 27.2.1 XNU kernelcache.

## Drivers

| File | Subsystem | Capabilities |
|---|---|---|
| `v3d71_hw.cpp/.hpp` | **VideoCore VII** | V3D 7.1 page tables, buffer allocation, IOSurface imports, queued CLE, TFU and CSD jobs, IRQ completion and recovery |
| `malum_v3d_service.cpp/.hpp`, [v3d_jobs.h](v3d_jobs.h) | **RavynV3DAccelerator** | Shared Metal request layouts, completion sequences, queue statistics and scanout ownership. Selector 9 returns a framebuffer generation in word zero. |
| `display_bcm2712.cpp`, `display_edid.cpp`, `hdmi_kms_bcm2712.cpp` | **HDMI display** | IOMobileFramebuffer, EDID and CEA timings, hot-plug, independent HDMI outputs, HVS cursor and direct scanout. Only display planes can use the larger 4096 × 2160 × 4 DMA allocation limit. |
| `hdmi_audio_bcm2712.cpp/.hpp`, `hdmi_audio_format.hpp`, `hdmi_audio_iokit.cpp` | **BCM2712 HDMI Audio (`IOAudioFamily`)** | Native HDMI0/HDMI1 MAI audio + DMA40 channel 10 ring + Audio InfoFrames + `IOAudioDevice`/`IOAudioEngine` (`RavynBCM2712HDMIAudio`) for CoreAudio stereo LPCM output, gated behind `malum_hdmi_audio=1` |
| `sdhci_bcm2712.cpp/.hpp` | **BCM2712 SDHCI / eMMC2** | Native `IOBlockStorageDevice` subclass driving the Pi 5 microSDXC APFS root volume (`Macintosh HD` + `Data` volume group + System Cryptex) |
| `nvme_bcm2712.cpp/.hpp`, `nvme_smart.hpp`, `nvme_smart_uc.cpp/.hpp` | **NVMe 1.4+ Storage & SMART UserClient** | Native PCIe1 NVMe `IOBlockStorageDevice`, 64-bit PRP DMA, TRIM/DSM, CSTS.CFS reset recovery, periodic SMART IORegistry telemetry, and `NVMeSMARTLib.plugin` `IOUserClient` (client type 12, selectors 0/1/5/18 with `copyout` validation) |
| `pcie_bcm2712.cpp/.hpp` | **PCIe1 Root Complex Bring-Up** | Resets, windows, 54 MHz PHY setup, PERST# and link training for the external PCIe connector when the bootloader left it down, then BAR0 assignment; follows the BCM2712 path of Linux `pcie-brcmstb.c` (raspberrypi/linux rpi-6.12.y). Boot-arg `pi5_pcie_gen=1..3`, else `dtparam=pciex1_gen`, else Gen 2 |
| `cpu_report.cpp/.hpp` | **CPU Operating-Point Reporting** | Publishes ARM frequency operating points (`voltage-states5-sram` on `IODeviceTree:/pmgr`) and an `IOStateReporter` (`RavynCPUClock`, `CPU Stats` / `PCPU`) updated on every ARM clock acknowledgement so Activity Monitor and Stats see all 4 cores and the live clock |
| `vc_mailbox.cpp/.hpp` | **VideoCore Property Mailbox + Fan** | Firmware clock control (`V3D`, `ARM` frequency), `gencmd` queries, power domains, die temperature telemetry, framebuffer allocation, and a 1 s thermal watchdog that drives the Pi 5 fan (RP1 PWM1 channel 3 on GPIO45, 50 MHz crystal clock, step curve with hysteresis) |
| `sysinfo_pi5.cpp/.hpp` | **System Information & Board Detection** | Detects Pi 5, CM5 (eMMC/Lite), Pi 500, and Pi 500+ from firmware board revisions; publishes LPDDR4X MR5 vendor, SPI EEPROM bootloader version, product/SoC names, and Cortex-A76 cluster properties to `IODeviceTree` |
| `firmware_fdt.hpp`, `fdt_cooling.hpp`, `fdt_console.hpp` | **Firmware FDT Reader & Topology** | Bounded freestanding FDT v17+ reader for the Pi firmware DTB handed over in `/chosen/firmware-fdt`, plus cooling fan and console route discovery |
| `boot_device.cpp/.hpp`, `partition_map.hpp`, `storage_props.hpp`, `storage_media.hpp`, `block_io.hpp` | **Deterministic Root Selection** | Reads `/chosen/bootargs` (`root=PARTUUID=`) and `/chosen/bootloader` (`boot-mode`) from the firmware FDT to install `/chosen/root-matching`, defer non-startup SD/NVMe/USB disks until after `IOFindBSDRoot`, and publish `/chosen/boot-uuid` |
| `eth_rp1_macb.cpp/.hpp`, `eth_tx.hpp`, `link_state.hpp` | **RP1 Gigabit Ethernet (`en0`)** | Cadence GEM 64-bit SG DMA (512 RX / 1024 TX descriptors in 16 KiB uncached rings), 8-slot TX bounce pool, page-boundary SG split, bounded reclaim-wait backpressure, HW checksum offload, BCM54213PE MDIO link state, and per-reason `EthTx*` telemetry on `RavynPi5Status` |
| `usb_storage_rp1.cpp/.hpp`, `usb_attachment.hpp`, `usb_bulk_storage.hpp` | **RP1 USB Mass Storage** | Lock-free hot-unplug lifecycle (`Attachment`), BOT 1.0 framing/retry/reset recovery, USB 2.0 120 KiB / SuperSpeed 256 KiB chunk capping, and USB SSD startup-disk support |
| `rtc_bcm2712.cpp/.hpp` | **Real-Time Clock (`IORTC`)** | Native macOS RTC backed by the DA9091 PMIC RTC through VideoCore mailbox tags: read/set epoch, alarm, and RTC battery voltage reporting |
| `smc_pi5.cpp/.hpp`, `smc_keys.hpp`, `pmic_rails.hpp` | **AppleSMC, HID Thermal Sensors & PMIC Rails** | Native `AppleSMC` subclass (`RavynPi5SMC` / `RavynPi5SMCClient`, selector 2) plus Apple Silicon `IOHIDEventService` thermal sensors (`0xFF00/0x0005`), exposing live SoC/NVMe die temperatures, DA9091 PMIC `VDD_CORE` voltage/current, all 14 PMIC rails on `RavynPi5Status`, and read-only RP1 PWM1 fan RPM while Malum's fan controller and overclock safeguards stay in charge |
| `header_rp1.cpp/.hpp`, `rp1_bus.cpp/.hpp`, `rp1_msi.cpp`, `serial_pl011.cpp`, `RP1IO.h` | **40-Pin Header (GPIO, I²C1, SPI0, UART0..4)** | Opt-in (`malum_header=1`) RP1 40-pin header driver suite: GPIO bank 0 with BCM2712 MIP0 MSI-X edge interrupts, DesignWare I²C1 polling master, DW APB SSI SPI0 master, PL011 UART0..4 `IORS232SerialStreamSync` (`/dev/cu.rp1-uart*`), root-gated `RavynRP1IOClient` userclient (`RP1IO.h` + `malum-kext/tools/malum-header-io.c`), and firmware FDT target discovery |
| `bluetooth_cyw43455.cpp/.hpp`, `bt_h4.hpp`, `serial_stream.hpp`, `radio_boot_data.hpp` | **CYW43455 Bluetooth (opt-in, `malum_bt=1`)** | BCM2712 C0/D0 pinctrl, `BT_ON` (GPIO 29) power sequencing, 16550A `uarta` @ 3 Mbps, external `BCM4345C0.hcd` download from boot RAM (`malum_pack.py --bt-hcd`), `IORS232SerialStreamSync` (`BLTH` → `/dev/cu.BLTH`) with `BlueTool` probe shim, and per-process `kern.hv_vmm_present=0` override for `bluetoothd` |
| `pwrbtn_bcm2712.cpp/.hpp` | **Power Button** | `RavynPi5PowerButton`, a native `IOHIDEventService` built like the stock `AppleVirtualPlatformButtons` (from Pectin): an `IOTimerEventSource` on its own work loop samples the on-board/J2 button (gio bank 0 pin 20, active-low), debounces it (50 ms) and dispatches one Consumer/Power (`0x0C/0x30`) keyboard event per real edge, so loginwindow applies the Mac power-button policy. A button held at boot is never reported. `pi5_pwrbtn=0/1/2` (off/on/observe), `pi5_pwrbtn_debounce_ms`, `pi5_pwrbtn_poll_ms`. The PMIC's long-press hard power-off doesn't use this pin |
| `wifi_native.cpp/.hpp`, `wifi_native_*`, `wifi_sdio_*`, `cyw43455_*` | **Native macOS Wi-Fi Menu (opt-in, `malum_wifi=native`)** | Dedicated BCM2712 SDIO2 + DAT1 IRQ (`GIC SPI 274`), CYW43455 FullMAC firmware/CLM/NVRAM handoff from `/chosen/pi5-wifi-firmware`, native `IO80211Controller`/`IO80211InfraProtocol`/`IOSkywalk` + WCL scan/join integration, and in-driver IEEE 802.11i WPA2-PSK 4-way/group handshake supplicant (external firmware stays out of the repo) |
| `apple_usb.cpp/.hpp`, `apple_usb_bridge.hpp`, `xhci_handoff.hpp`, `apple_usb_patches.py`, `apple_usb_dt.py` | **Apple USB stack (experimental, `--apple-usb`)** | Hands both RP1 xHCIs to Apple's own `AppleUSBXHCIPCI` through the `vma2` virtual PCIe bridge: emulated config space, INTx resolver, RP1 MSI-X edge interrupts (or a polled GIC pend), bounded DWC3 handoff, RC_BAR4 DMA addressing, write-combine rings and non-coherent `IODMACommand` for data. Phase-2 interrupts and the handoff come from Pectin PR #19 (Cosmo); see [`docs/APPLE-USB-STACK.md`](../docs/APPLE-USB-STACK.md) |
| `rp1_msi.cpp/.hpp`, `rp1_interrupts.hpp` | **RP1 MSI-X router** | One shared RP1 MSI-X -> MIP0 setup (message window, table, APBS trigger mode, EL2 SPI relay) for the 40-pin header and the Apple USB path, plus the firmware-FDT checks for that wiring (from Pectin) |
| `gen_vma2_kpi.py` / `vma2_kpi.hpp` | **KPI Linker Generator** | Automatically extracts 378 XNU KPIs and 195 IOKit vtable slot offsets (including AppleSMC, IOHIDEventService, IOUserClient, IOReporter, IORS232SerialStreamSync, IOAudioFamily, and IO80211/IOSkywalk) directly from the user's `vma2` kernelcache |
| `build_malum_kext.py` | **Builder & Injector** | Compiles with per-file `-O2`/`-Os`/`-Oz` + `-fno-unroll-loops`, links (`ld.lld`) into FairPlayIOKit RO (`508 KiB @ 0xfffffe0008d00000`), RX (`444 KiB @ 0xfffffe0008d88000`), and RW (`24 KiB @ 0xfffffe000ad1e000`), verifies per-region bounds, supports `--brk-test-ro`, and patches the `bsd_init` entry hook |
| File | What it does |
|---|---|
| `v3d71_hw.cpp/.hpp` | VideoCore VII (V3D 7.1) GPU: page tables, buffer allocation, IOSurface imports, queued CLE, TFU and CSD jobs, IRQ completion and recovery. |
| `malum_v3d_service.cpp/.hpp`, [v3d_jobs.h](v3d_jobs.h) | `RavynV3DAccelerator`: the request layouts shared with Metal, completion sequences, queue stats and scanout ownership. Selector 9 returns a framebuffer generation in word zero. |
| `display_bcm2712.cpp`, `display_edid.cpp`, `hdmi_kms_bcm2712.cpp` | HDMI display: IOMobileFramebuffer, EDID and CEA timings, hot-plug, independent HDMI outputs, HVS cursor and direct scanout. Only display planes can use the larger 4096 × 2160 × 4 DMA allocation limit. |
| `hdmi_audio_bcm2712.cpp/.hpp`, `hdmi_audio_format.hpp`, `hdmi_audio_iokit.cpp` | HDMI audio through `IOAudioFamily`: HDMI0/HDMI1 MAI audio, a DMA40 channel 10 ring, Audio InfoFrames, and an `IOAudioDevice`/`IOAudioEngine` (`RavynBCM2712HDMIAudio`) for CoreAudio stereo LPCM output. Off unless `malum_hdmi_audio=1`. |
| `sdhci_bcm2712.cpp/.hpp` | SD card (SDHCI / eMMC2). An `IOBlockStorageDevice` subclass for the microSDXC holding the APFS root (`Macintosh HD` + `Data` volume group + System Cryptex). |
| `nvme_bcm2712.cpp/.hpp`, `nvme_smart.hpp`, `nvme_smart_uc.cpp/.hpp` | NVMe 1.4+ on PCIe1 as an `IOBlockStorageDevice`: 64-bit PRP DMA, TRIM/DSM, CSTS.CFS reset recovery, periodic SMART telemetry in the IORegistry. There's also an `IOUserClient` for `NVMeSMARTLib.plugin` (client type 12, selectors 0/1/5/18, `copyout` checked). |
| `pcie_bcm2712.cpp/.hpp` | PCIe1 root complex bring-up for the external PCIe connector when the bootloader left it down: resets, windows, 54 MHz PHY setup, PERST# and link training, then BAR0 assignment. It follows the BCM2712 path of Linux `pcie-brcmstb.c` (raspberrypi/linux rpi-6.12.y). The generation comes from `pi5_pcie_gen=1..3`, else `dtparam=pciex1_gen`, else Gen 2. |
| `cpu_report.cpp/.hpp` | CPU operating points. Publishes the ARM frequency operating points (`voltage-states5-sram` on `IODeviceTree:/pmgr`) and an `IOStateReporter` (`RavynCPUClock`, `CPU Stats` / `PCPU`) that updates on every ARM clock acknowledgement, so Activity Monitor and Stats see all 4 cores and the live clock. |
| `vc_mailbox.cpp/.hpp` | VideoCore property mailbox and the fan: firmware clock control (`V3D` and `ARM` frequency), `gencmd` queries, power domains, die temperature, framebuffer allocation and a 1 s thermal watchdog that drives the fan (RP1 PWM1 channel 3 on GPIO45, 50 MHz crystal clock, step curve with hysteresis). |
| `sysinfo_pi5.cpp/.hpp` | Board detection. Tells Pi 5, CM5 (eMMC/Lite), Pi 500 and Pi 500+ apart by firmware board revision, and publishes the LPDDR4X MR5 vendor, SPI EEPROM bootloader version, product/SoC names and Cortex-A76 cluster properties to `IODeviceTree`. |
| `firmware_fdt.hpp`, `fdt_cooling.hpp`, `fdt_console.hpp` | A bounded, freestanding FDT v17+ reader for the firmware DTB handed over in `/chosen/firmware-fdt`, plus fan and console route discovery. |
| `boot_device.cpp/.hpp`, `partition_map.hpp`, `storage_props.hpp`, `storage_media.hpp`, `block_io.hpp` | Root disk selection. Reads `/chosen/bootargs` (`root=PARTUUID=`) and `/chosen/bootloader` (`boot-mode`) from the firmware FDT, installs `/chosen/root-matching`, holds back non-startup SD/NVMe/USB disks until after `IOFindBSDRoot` and publishes `/chosen/boot-uuid`. |
| `eth_rp1_macb.cpp/.hpp`, `eth_tx.hpp`, `link_state.hpp` | RP1 gigabit Ethernet (`en0`). Cadence GEM with 64-bit SG DMA (512 RX / 1024 TX descriptors in 16 KiB uncached rings), an 8-slot TX bounce pool, SG splits at page boundaries, bounded reclaim-wait backpressure, hardware checksum offload and BCM54213PE link state over MDIO. The `EthTx*` counters on `RavynPi5Status` break TX stats down by reason. |
| `usb_storage_rp1.cpp/.hpp`, `usb_attachment.hpp`, `usb_bulk_storage.hpp` | RP1 USB mass storage: lock-free hot-unplug lifecycle (`Attachment`), BOT 1.0 framing with retry and reset recovery, chunks capped at 120 KiB on USB 2.0 and 256 KiB on SuperSpeed. USB SSDs work as startup disks. |
| `rtc_bcm2712.cpp/.hpp` | `IORTC` backed by the DA9091 PMIC RTC through VideoCore mailbox tags: read and set the epoch, the alarm, and the RTC battery voltage. |
| `smc_pi5.cpp/.hpp`, `smc_keys.hpp`, `pmic_rails.hpp` | An `AppleSMC` subclass (`RavynPi5SMC` / `RavynPi5SMCClient`, selector 2) and Apple silicon-style `IOHIDEventService` thermal sensors (`0xFF00/0x0005`). They expose SoC and NVMe die temperatures, the DA9091 PMIC `VDD_CORE` voltage and current, all 14 PMIC rails on `RavynPi5Status`, and the RP1 PWM1 fan RPM (read-only). Malum's fan controller and overclock safeguards stay in charge. |
| `header_rp1.cpp/.hpp`, `rp1_bus.cpp/.hpp`, `rp1_msi.cpp`, `serial_pl011.cpp`, `RP1IO.h` | 40-pin header (GPIO, I²C1, SPI0, UART0..4), opt-in with `malum_header=1`. GPIO bank 0 with BCM2712 MIP0 MSI-X edge interrupts, a DesignWare I²C1 polling master, a DW APB SSI SPI0 master, PL011 UART0..4 as `IORS232SerialStreamSync` (`/dev/cu.rp1-uart*`), a root-only `RavynRP1IOClient` user client (`RP1IO.h` + `malum-kext/tools/malum-header-io.c`), and target discovery from the firmware FDT. |
| `bluetooth_cyw43455.cpp/.hpp`, `bt_h4.hpp`, `serial_stream.hpp`, `radio_boot_data.hpp` | CYW43455 Bluetooth, opt-in with `malum_bt=1`. BCM2712 C0/D0 pinctrl, `BT_ON` (GPIO 29) power sequencing, 16550A `uarta` at 3 Mbps, the external `BCM4345C0.hcd` downloaded from boot RAM (`malum_pack.py --bt-hcd`), `IORS232SerialStreamSync` (`BLTH` → `/dev/cu.BLTH`) with a `BlueTool` probe shim, plus a per-process `kern.hv_vmm_present=0` override for `bluetoothd`. |
| `pwrbtn_bcm2712.cpp/.hpp` | Power button, `RavynPi5PowerButton`. It's an `IOHIDEventService` built like the stock `AppleVirtualPlatformButtons` (from Pectin). An `IOTimerEventSource` on its own work loop samples the on-board/J2 button (gio bank 0 pin 20, active-low), debounces it (50 ms) and sends one Consumer/Power (`0x0C/0x30`) key event per edge, so loginwindow applies the Mac power-button policy. A button held at boot is never reported. Boot args: `pi5_pwrbtn=0/1/2` (off/on/observe), `pi5_pwrbtn_debounce_ms`, `pi5_pwrbtn_poll_ms`. The PMIC's long-press hard power-off doesn't use this pin. |
| `wifi_native.cpp/.hpp`, `wifi_native_*`, `wifi_sdio_*`, `cyw43455_*` | The macOS Wi-Fi menu, opt-in with `malum_wifi=native`. Its own BCM2712 SDIO2 + DAT1 IRQ (`GIC SPI 274`), CYW43455 FullMAC firmware/CLM/NVRAM handed over in `/chosen/pi5-wifi-firmware`, `IO80211Controller`/`IO80211InfraProtocol`/`IOSkywalk` + WCL scan and join, and an in-driver IEEE 802.11i WPA2-PSK supplicant for the 4-way and group handshakes. The firmware stays out of the repo. |
| `apple_usb.cpp/.hpp`, `apple_usb_patches.py`, `apple_usb_dt.py` | Apple's USB stack, experimental (`--apple-usb`). Hands both RP1 xHCIs to Apple's `AppleUSBXHCIPCI` through the `vma2` virtual PCIe bridge: emulated config space, an INTx resolver with polled GIC pend, DWC3 host setup, RC_BAR4 DMA addressing, write-combined rings and non-coherent `IODMACommand` for data. Works on hardware for full-speed HID so far. Details in [`docs/APPLE-USB-STACK.md`](../docs/APPLE-USB-STACK.md). |
| `gen_vma2_kpi.py` / `vma2_kpi.hpp` | KPI linker generator. Pulls 378 XNU KPIs and 195 IOKit vtable slot offsets (AppleSMC, IOHIDEventService, IOUserClient, IOReporter, IORS232SerialStreamSync, IOAudioFamily and IO80211/IOSkywalk among them) straight out of your `vma2` kernelcache. |
| `build_malum_kext.py` | Builds and injects the kext. Compiles with per-file `-O2`/`-Os`/`-Oz` + `-fno-unroll-loops`, links with `ld.lld` into FairPlayIOKit's RO (`508 KiB @ 0xfffffe0008d00000`), RX (`444 KiB @ 0xfffffe0008d88000`) and RW (`24 KiB @ 0xfffffe000ad1e000`) regions, checks each region's bounds and patches the `bsd_init` entry hook. Takes `--brk-test-ro`. |

## Pi 5 boot arguments

These are the kext's defaults. Your packed image can already set some, like `ravyn_sdhci_rw=1`.

| Argument | Default | Effect |
|---|---|---|
| `ravyn_pi5` | `0` | `1` runs the Pi hardware stages before root discovery. |
| `malum_bootdev` | `1` | `0` turns off firmware-FDT `root=PARTUUID` matching and holding back non-startup disks before root. |
| `pi5_arm_mhz` | `0` | ARM target in MHz. Zero picks the firmware maximum. Positive values are clamped to the firmware limits. |
| `pi5_v3d_mhz` | `0` | V3D target in MHz. Same limits and same zero rule as ARM. |
| `malum_cpu_report` | `1` | `0` turns off CPU operating-point reporting (`IODeviceTree:/pmgr` `voltage-states5-sram` and the `RavynCPUClock` `IOStateReporter`). |
| `malum_dvfs` | `0` | `1` turns on the Cortex-A76 idle-to-boost DVFS governor. It boosts up to `pi5_arm_mhz` (or the firmware max), respects the 82 °C thermal drop and leaves the fan's overclock safeguard alone. |
| `malum_dvfs_ms` | `100` | Governor sampling period in ms (`20`–`1000`), with `malum_dvfs=1`. |
| `malum_dvfs_up` | `50` | Load on the busiest CPU, in percent (`10`–`95`), that boosts to the ceiling, with `malum_dvfs=1`. |
| `malum_dvfs_down` | `50` | `sampling_down_factor`: how many periods to hold after a boost (`1`–`100`), with `malum_dvfs=1`. |
| `malum_fan` | Clock dependent | `pios` up to 2400 MHz ARM, `frosty` above that. You can also pick `pios`, `quiet`, `frosty` or `max`. |
| `malum_smc` | `1` | `0` turns off the `AppleSMC` subclass and the `IOHIDEventService` thermal sensors. |
| `malum_pmic_s` | `30` | How often to poll the DA9091 PMIC ADC (`pmic_read_adc`), in seconds. Minimum 5, `0` turns it off. |
| `malum_led` | `activity` | Pulses ACT dark on SD and NVMe requests. `steady` keeps the firmware level, `off` holds the opposite level. |
| `malum_rtc_charge` | No write | A positive decimal voltage in µV, clamped to the firmware range, or `max` for the firmware ceiling. Read the battery warning below. |
| `ravyn_sdhci_mhz` | `200` | SD bus speed limit in MHz, 1–200. Values outside this range select 200. |
| `ravyn_sdhci_rw` | `0` | Set to `1` to allow writes through the SD block device. |
| `ravyn_sdhci_no_uhs` | `0` | Set to `1` to skip the 1.8 V UHS pass and use 3.3 V. |
| `ravyn_sdhci_no_dma` | `0` | Set to `1` to use programmed I/O for SD transfers. |
| `malum_sd_retune` | `1` | SD bus error recovery after init: a CRC/timeout error at SDR104/SDR50 re-runs CMD19 tuning before the retry; two re-tunes without a good transfer (or a failed tuning run), or three errors at DDR50, drop one speed step (SDR104 → SDR50 → DDR50 → HS). `BusMode`, `BusRetunes` and `BusSpeedStepDowns` on `RavynPi5SDHCI` show the result. `0` keeps the old three plain retries. |
| `malum_sd_bench` | `0` | Set to `1` to run the 8 MiB sequential read benchmark during SD init. |
| `malum_sd_removable` | `0` | Set to `1` to report the startup microSD as removable/ejectable and log `gio_aon[5]` insert/remove transitions (presence only; the startup card is never re-initialized). |
| `malum_sd_hotplug` | `1` | When the startup disk is not on the SD card: after root, watch SD_CDET_N (pull-up applied on `aon_gpio5`), initialize and publish an inserted card, unpublish it and power the slot off on removal, and support Eject. Hot-inserted cards follow `ravyn_sdhci_rw` (read-only by default). `0` disables it. |
| `ravyn_gpt_repair` | `0` | **Writes SD sectors 0 and 1** independently of `ravyn_sdhci_rw`. Set to `1` only for recovery of missing protective MBR and primary GPT signatures using a valid backup header. |
| `pi5_pcie_gen` | `2` | PCIe generation 1–3 for NVMe link training when PCIe1 is down. Without it, `dtparam=pciex1_gen=<1..3>` in `config.txt` (firmware FDT `max-link-speed`) applies; Gen 2 otherwise. When the firmware already trained the link (NVMe boot), its speed is kept. |
| `malum_nvme` | `1` | Set to `0` to skip Stage 2b PCIe1/NVMe bring-up on systems with no NVMe HAT attached. |
| `pi5_nvme_hmb_mb` | `128` | Cap in MiB for the NVMe host memory buffer offered to DRAM-less controllers (never more than the controller's HMPRE). `0` disables it. `HMBPreferredPages`/`HMBAllocatedPages` on `RavynPi5NVMeController` show the request and the allocation. |
| `malum_quiesce` | `1` | At halt/restart, before PSCI: stop RP1 Ethernet DMA, halt both RP1 xHCIs and send the NVMe a normal shutdown notification (CC.SHN, waits for CSTS.SHST up to the drive's RTD3E, 1–10 s, 5 s if unreported). `0` publishes no `MalumPi5Quiesce` service and leaves shutdown as before. |
| `pi5_pwrbtn` | `1` | Power button: `0` leaves the pin alone and publishes no service, `1` sends the macOS power key, `2` only logs and counts presses. |
| `pi5_pwrbtn_debounce_ms` | `50` | Power-button debounce, 10–200 ms. |
| `pi5_pwrbtn_poll_ms` | `20` | Power-button sample period, 5–25 ms. |
| `malum_bt` | `0` | Set to `1` to bring up onboard CYW43455 Bluetooth H4 UART (`/dev/cu.BLTH`) and hide `kern.hv_vmm_present` from `bluetoothd`. Requires external `BCM4345C0.hcd` staged via `malum_pack.py --bt-hcd`. |
| `malum_wifi` | Legacy (`malum-wifi`) | Set to `native` to use native macOS Wi-Fi menu (`IO80211`/Skywalk/WCL) instead of the default `wifi_bcm43455.cpp` + `malum-wifi` CLI path. Requires external CYW43455 firmware staged via `malum_pack.py --wifi-firmware-dir`. |
| `malum_usb_quirks` | `1` | Program the Pi 5 DT's DWC3 settings on both RP1 xHCIs: AXI pipe limit 8 (field 7), TX threshold 2 packets / burst 8, park mode off (SS/HS/FS-LS), enhanced FS NAK, no receiver detection in P3. `0` restores the earlier register values (pipe field 8, no quirk bits). |
| `malum_eth_txkick` | `1` | RP1 Ethernet TX doorbell: read NCR back after each TSTART so the posted write reaches the GEM, and re-issue TSTART when the GEM sits idle with frames queued (counted in `EthTxRestarts` on `RavynPi5Status`). `0` restores the bare TSTART write. |
| `malum_pcie2_diag` | `1` | Log the PCIe2 (RP1 link) root-complex control, timeout, link and AER registers before and after the RP1 drivers start (`[RAVYN-PCIE2]` lines). Reads only. `0` skips it. |
| `malum_usb` | Malum xHCI | `apple` leaves the controllers to AppleUSBXHCIPCI. Requires the [Apple USB build and device tree](../docs/APPLE-USB-STACK.md). |
| `malum_usb` | Malum xHCI | `apple` leaves the controllers to AppleUSBXHCIPCI with RP1 MSI-X interrupts (a controller whose MSI-X setup fails is polled); `apple-poll` does the same with 1 ms polled interrupts only. Both require the [Apple USB build and device tree](../docs/APPLE-USB-STACK.md). |
| `pi5_v3d_irq` | `1` | Enable V3D hub and core interrupts from the packed device tree. |
| `pi5_v3d_irq_spin` | `200` | Initial spin before waiting for an interrupt, in microseconds. |
| `ravyn_sdhci_mhz` | `200` | SD bus speed limit in MHz, 1–200. Anything outside that range means 200. |
| `ravyn_sdhci_rw` | `0` | `1` allows writes through the SD block device. |
| `ravyn_sdhci_no_uhs` | `0` | `1` skips the 1.8 V UHS pass and stays at 3.3 V. |
| `ravyn_sdhci_no_dma` | `0` | `1` uses programmed I/O for SD transfers. |
| `malum_sd_bench` | `0` | `1` runs an 8 MiB sequential read benchmark during SD init. |
| `malum_sd_removable` | `0` | `1` reports the startup microSD as removable/ejectable and logs `gio_aon[5]` insert/remove changes. That's presence only: the startup card is never re-initialized. |
| `malum_sd_hotplug` | `1` | When the startup disk isn't on the SD card: after root, watch SD_CDET_N (pull-up applied on `aon_gpio5`), bring up and publish an inserted card, unpublish it and power the slot off when it's removed, and support Eject. Hot-inserted cards follow `ravyn_sdhci_rw` (read-only by default). `0` turns this off. |
| `ravyn_gpt_repair` | `0` | **Writes SD sectors 0 and 1**, whatever `ravyn_sdhci_rw` says. Only set it to `1` to recover a missing protective MBR and primary GPT signature from a valid backup header. |
| `pi5_pcie_gen` | `2` | PCIe generation 1–3 for NVMe link training when PCIe1 is down. Without it, `dtparam=pciex1_gen=<1..3>` in `config.txt` (firmware FDT `max-link-speed`) applies, and Gen 2 otherwise. If the firmware already trained the link (NVMe boot), we keep its speed. |
| `malum_nvme` | `1` | `0` skips Stage 2b PCIe1/NVMe bring-up, for boards with no NVMe HAT. |
| `pi5_nvme_hmb_mb` | `128` | Cap in MiB on the NVMe host memory buffer offered to DRAM-less controllers, never more than the controller's HMPRE. `0` turns it off. `HMBPreferredPages` and `HMBAllocatedPages` on `RavynPi5NVMeController` show what was asked for and what was allocated. |
| `pi5_pwrbtn` | `1` | Power button. `0` leaves the pin alone and publishes no service, `1` sends the macOS power key, `2` only logs and counts presses. |
| `pi5_pwrbtn_debounce_ms` | `50` | Power-button debounce, 10–200 ms. |
| `pi5_pwrbtn_poll_ms` | `20` | Power-button sample period, 5–25 ms. |
| `malum_bt` | `0` | `1` brings up the onboard CYW43455 Bluetooth H4 UART (`/dev/cu.BLTH`) and hides `kern.hv_vmm_present` from `bluetoothd`. Needs the external `BCM4345C0.hcd`, staged with `malum_pack.py --bt-hcd`. |
| `malum_wifi` | Legacy (`malum-wifi`) | `native` uses the macOS Wi-Fi menu (`IO80211`/Skywalk/WCL) instead of the default `wifi_bcm43455.cpp` + `malum-wifi` CLI path. Needs the external CYW43455 firmware, staged with `malum_pack.py --wifi-firmware-dir`. |
| `malum_usb` | Malum xHCI | `apple` leaves the controllers to AppleUSBXHCIPCI. Needs the [Apple USB build and device tree](../docs/APPLE-USB-STACK.md). |
| `pi5_v3d_irq` | `1` | Enables V3D hub and core interrupts from the packed device tree. |
| `pi5_v3d_irq_spin` | `200` | How long to spin before waiting for an interrupt, in microseconds. |
| `pi5_v3d_qspin` | `60` | Queue worker spin time in microseconds. |
| `pi5_v3d_wspin` | `50` | Completion waiter spin time in microseconds. |
| `pi5_v3d_pipe` | `1` | Lets compatible jobs overlap binning and rendering. |
| `pi5_v3d_d4` | `1` | Skips redundant cache maintenance for buffers with no CPU mapping. |
| `pi5_v3d_selftest` | `1` | Runs TFU and compute diagnostics during GPU init. |
| `malum_header` | `0` | `1` turns on the RP1 40-pin header drivers (GPIO, I²C1, SPI0, UART0..4) for the interfaces enabled in the firmware FDT. |
| `malum_hdmi_audio` | `0` | `1` turns on the BCM2712 HDMI audio `IOAudioFamily` stereo output driver (`RavynBCM2712HDMIAudio`). |
| `malum_hotplug` | `1` | Polls both HDMI connectors. `0` keeps whatever was connected at boot, `2` reports connected at startup no matter what. |
| `malum_dual_hdmi` | `1` | Publishes independent displays when it can. This also turns on display-directed swaps with one active sink. `0` skips registering the second display. |
| `pi5_hdmi_probe` | `0` | Logs HDMI hardware state at startup. |
| `pi5_kms` | `1` | `1` lets the kext program BCM2712 HDMI modes itself ([how that engine was written](../docs/CLEANROOM-HDMI.md)). `0` leaves the mode to the firmware. |
| `pi5_res` | Unset | Optional `WxH` override for the framebuffer resolution, e.g. `1920x1080` or `1280x720`. |

> [!WARNING]
> RTC charging needs a compatible rechargeable cell. Check the cell's rated charge voltage first, because the
> firmware maximum can be higher. Never charge a primary cell, and don't use a lithium-ion cell. See the
> [Raspberry Pi RTC guidance](https://www.raspberrypi.com/documentation/computers/raspberry-pi.html#real-time-clock-rtc).

Leaving `malum_rtc_charge` out leaves the firmware setting alone. `ioreg -r -l -n RavynPi5RTC` shows
`RTCChargeMicrovolts`.

`ioreg -r -l -n RavynPi5Status` shows boot results and watchdog samples. `ThrottleFlags` is the raw firmware
word, with history in bits 16–19. `ThrottleStickyFlags` keeps the four conditions in bits 0–3 for the rest of
the boot: under-voltage, ARM capping, throttling and the soft temperature limit, in that order. A zero validity
flag means the last read failed.

## Building

```bash
python3 malum-kext/build_malum_kext.py \
  --kc-ref /path/to/vma2_arm64.img \
  --kc-in  /path/to/vma2_arm64_e.img \
  --kc-out /path/to/vma2_arm64_e.img
```
