# Radxa ROCK 5B

Experimental: macOS's kernel starts with dynamic RAM sized from U-Boot's device tree (using RAM above 4 GiB when present), prints to the serial console, reads/stores the wall clock from the onboard HYM8563 RTC on `i2c6` (`I2C6_M0`, `GPIO0_C7`/`GPIO0_D0`), monitors the 7-channel RK3588 TSADC thermal sensor (`0xfec00000`, 120 °C CRU hardware thermal shutdown) to drive the 2-wire PWM1 fan header (`0xfd8b0010`, `GPIO0_C0` / `PWM1_M0`, 20 kHz), registers the RK3588 `dw_mmc` microSD slot (`0xfe2c0000`) as a read-only `IOBlockStorageDevice` (pass `malum_sdhci_rw=1` in boot-args to opt into writes), reads an M.2 NVMe drive on the 4-lane PCIe3 slot (read-only), brings up both USB 2.0 OHCI host controllers (`0xfc840000` and `0xfc8c0000`) with a native `IOHIDDevice` bridge (`MalumRk3588USB2Host` / `MalumRk3588USB2HIDDevice`) for keyboards, mice, and 1-level hubs, and exposes both USB 3.0 DWC3 xHCI controllers (`0xfc400000` and `0xfcd00000`) through Apple's `AppleUSBXHCIPCI` stack. What this board shares with others
that have the RK3588 is in [`drivers/experimental/rk3588/`](../../../drivers/experimental/rk3588/README.md).

| | |
|---|---|
| Tried on | Radxa ROCK 5B, 16 GB; U-Boot v2025.10 with TF-A |
| Serial console | 40-pin header UART2 (pin 6 GND, pin 8 TXD, pin 10 RXD), 3.3 V, **1,500,000 baud** 8N1 |

## Build

Apple's files first, as in [core/kernel/README.md](../../../core/kernel/README.md): `build/work/vma2_arm64_e.img`, the translated kernel with the EL1
shim, and `DeviceTree.vma2macosap.bin`. Then, in the top folder:

```bash
mkdir -p build/work/rock-5b
python3 core/kext/build_malum_kext.py --board rock-5b --experimental --apple-usb \
    --build-dir build/work/rock-5b/kext --kc-out build/work/rock-5b/kernel_usb.img
python3 drivers/experimental/rk3588/boot/rk3588_usb3_patches.py \
    --kc-ref build/work/kernelcache.release.vma2.macho \
    --kc-in build/work/rock-5b/kernel_usb.img --kc-out build/work/rock-5b/kernel.img
python3 boards/experimental/rock-5b/boot/pack_rock_5b.py \
    --nvme-bar 0x900100000 --apple-usb-layout build/work/rock-5b/kext/apple_usb.json
```

Pass the CPU physical BAR0 address of the NVMe drive to `--nvme-bar` (either in `pcie@fe150000`'s 32-bit window `0xf0200000..0xf0ffffff` or its 64-bit window `0x900000000..0x93fffffff`; on U-Boot v2025.10, `pci enum; pci bar <bus>.00.0` places a 64-bit BAR0 at PCI bus `0x40100000`, which maps through `ranges` to CPU `0x900100000`); omit `--nvme-bar` to boot without NVMe. The image, `build/work/rock-5b/rock-5b.img`, has 78 MiB. Apple's kernel is in it, so don't
give it to others. With `--ramdisk` and `--trustcache` Apple's RAM disk goes into it as well, and the kernel starts a shell from that.

## Start

Put the image on a FAT partition that U-Boot can read, for example the first one of a microSD card, and type at its prompt (`pci enum` **must** run before booting an image packed with `--nvme-bar`, and leaving EHCI/OHCI unbound while running `usb start` initializes DWC3 clocks/PHYs):

```
pci enum
unbind /usb@fc800000
unbind /usb@fc840000
unbind /usb@fc880000
unbind /usb@fc8c0000
usb start
load mmc 1:1 0x28000000 rock-5b.img
booti 0x28000000 - ${fdtcontroladdr}
```

The console shows `[RK3588-LOADER]`, `[RK3588-EL2]`, and then the kernel's own log including `[MALUM-RTC]` (with the HYM8563 clock registered, the kernel skips the 1-minute RTC wait), `[RK3588-FAN]` (TSADC thermal polling and PWM1 fan duty), `[MALUM-NVME]`, `[RK3588-SDMMC]`, `[RK3588-USB2]` OHCI0/OHCI1 bring-up, `IOHIDDevice` publication, and `[RK3588-USB]` bring-up for `usb_host1_xhci` (`INTID 253`) and `usb_host2_xhci` (`INTID 254`).

## Thermal and fan control

`rk3588_fan.cpp` brings up the 7-channel RK3588 TSADC (`0xfec00000`, `CLK_TSADC` = 2 MHz, 120 °C active-low CRU hardware shutdown) and drives the 2-wire PWM1 fan header (`0xfd8b0010`, `GPIO0_C0` -> `PWM1_M0`, 20 kHz @ 24 MHz) using Malum's shared fan policy (`core/kext/fan_control.hpp`). After a 4 s 100% spin-up kick, a worker thread polls the hottest valid TSADC channel every 1 s and logs state changes under `[RK3588-FAN]`. Pass `malum_fan=<mode>` in boot-args to select a policy:

- `pios` (default): stepped curve (`50 / 60 / 67.5 / 75 °C` -> `75 / 125 / 175 / 250` with 5 °C downward hysteresis)
- `frosty`: 45 °C target, 40% (`102/255`) minimum duty
- `quiet`: 60 °C target, `55/255` minimum duty
- `max`: constant 100% (`255/255`)

Host unit tests and kext cross-compilation pass; physical-board verification on a Radxa ROCK 5B is pending a real-board serial log.
