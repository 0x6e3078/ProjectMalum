# Orange Pi 5 Plus

Experimental: macOS's kernel starts, prints to the serial console and waits for a disk. There are no drivers yet. What this board shares with others
that have the RK3588 is in [`drivers/experimental/rk3588/`](../../../drivers/experimental/rk3588/README.md).

| | |
|---|---|
| Tried on | Orange Pi 5 Plus, 16 GB; U-Boot v2026.10 with its TF-A. That U-Boot had patches for the display, USB and a faster start, which this does not use; not tried without them |
| Serial console | The three pins next to the 40-pin header, 3.3 V, **1,500,000 baud** 8N1 |

## Build

Apple's files first, as in [core/kernel/README.md](../../../core/kernel/README.md): `build/work/vma2_arm64_e.img`, the translated kernel with the EL1
shim, and `DeviceTree.vma2macosap.bin`. Then, in the top folder:

```bash
mkdir -p build/work/orange-pi-5-plus
python3 core/kext/build_malum_kext.py --board orange-pi-5-plus --experimental \
    --kc-out build/work/orange-pi-5-plus/kernel.img
python3 boards/experimental/orange-pi-5-plus/boot/pack_orange_pi_5_plus.py
```

The image, `build/work/orange-pi-5-plus/orange-pi-5-plus.img`, has 78 MiB. Apple's kernel is in it, so don't
give it to others. With `--ramdisk` and `--trustcache` Apple's RAM disk goes into it as well, and the kernel starts a shell from that (tried in QEMU only).

## Start

Put the image on a FAT partition that U-Boot can read, for example the first one of an SD card, and type at its prompt:

```
load mmc 1:1 0x2000000 orange-pi-5-plus.img
booti 0x2000000 - ${fdtcontroladdr}
```

The console shows `[RK3588-LOADER]`, `[RK3588-EL2]`, and then the kernel's own log. After about a minute, in which the kernel looks for a clock chip, these lines are there:

```
[MALUM-RK3588] interrupt controller: GICv3
[MALUM-RK3588] Orange Pi 5 Plus: no drivers yet
Waiting on <dict ID="0"><key>IOProviderClass</key><string ID="1">IOMedia</string>...
```

The board has to be switched off after that.
