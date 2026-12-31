# Radxa ROCK 5B

Experimental: macOS's kernel starts, prints to the serial console, brings up both USB 2.0 OHCI host controllers (`0xfc840000` and `0xfc8c0000`) with a native `IOHIDDevice` bridge (`MalumRk3588USB2Host` / `MalumRk3588USB2HIDDevice`) for keyboards, mice, and 1-level hubs, and registers the RK3588 `dw_mmc` microSD slot (`0xfe2c0000`) as a read-only `IOBlockStorageDevice` (pass `malum_sdhci_rw=1` in boot-args to opt into writes). What this board shares with others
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
python3 core/kext/build_malum_kext.py --board rock-5b --experimental \
    --kc-out build/work/rock-5b/kernel.img
python3 boards/experimental/rock-5b/boot/pack_rock_5b.py
```

The image, `build/work/rock-5b/rock-5b.img`, has 78 MiB. Apple's kernel is in it, so don't
give it to others. With `--ramdisk` and `--trustcache` Apple's RAM disk goes into it as well, and the kernel starts a shell from that.

## Start

Put the image on a FAT partition that U-Boot can read, for example the first one of a microSD card, and type at its prompt:

```
load mmc 1:1 0x28000000 rock-5b.img
booti 0x28000000 - ${fdtcontroladdr}
```

The console shows `[RK3588-LOADER]`, `[RK3588-EL2]`, and then the kernel's own log including `[RK3588-DWMMC]` microSD initialization, `[RK3588-USB2]` OHCI0/OHCI1 bring-up, and `IOHIDDevice` publication for attached USB 2.0 HID peripherals.
