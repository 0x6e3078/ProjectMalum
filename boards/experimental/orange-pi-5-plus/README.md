# Orange Pi 5 Plus

Experimental: macOS's kernel starts, prints to the serial console, and mounts macOS from an NVMe drive, read-only. What this board shares with others
that have the RK3588 is in [`drivers/experimental/rk3588/`](../../../drivers/experimental/rk3588/README.md).

| | |
|---|---|
| Tried on | Orange Pi 5 Plus, 16 GB; U-Boot v2026.10 with its TF-A. That U-Boot had patches for the display, USB and a faster start, which this does not use; not tried without them |
| Serial console | The three pins next to the 40-pin header, 3.3 V, **1,500,000 baud** 8N1 |
| NVMe | An Intel SSDPEKKF256G7L in the M.2 slot, which has the PCIe controller with four lanes |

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

The loader reads the RAM from U-Boot's device tree and gives macOS one block: above 4 GiB if that is large enough, else below. On the 16 GB board that is
11.9 GiB. Other sizes are not tried on this board.

## Start

Put the image on a FAT partition that U-Boot can read, for example the first one of an SD card, and type at its prompt:

```
load mmc 1:1 0x2000000 orange-pi-5-plus.img
booti 0x2000000 - ${fdtcontroladdr}
```

The console shows `[RK3588-LOADER]`, `[RK3588-EL2]`, and then the kernel's own log. After about a minute, in which the kernel looks for a clock chip, these lines are there:

```
[MALUM-RK3588] interrupt controller: GICv3
[MALUM-RK3588] Orange Pi 5 Plus
[MALUM-RK3588] no NVMe drive
Waiting on <dict ID="0"><key>IOProviderClass</key><string ID="1">IOMedia</string>...
```

The board has to be switched off after that.

## With an NVMe drive that has macOS on it

**Nothing on the drive is changed.** macOS sees a write-protected drive, and besides that the driver only sends commands on a short list to it
([`nvme_read_only.hpp`](../../../core/kext/nvme_read_only.hpp)): reading, flushing, asking, and settings that last until the next reset.

U-Boot has to start the link and give the drive its addresses. At its prompt, `pci enum`, then `pci bar 05.00.00`, which shows the drive's registers. (`pci` lists the devices, should
it have another number. The class is `Mass storage controller`.)

```
ID   Base                Size                Width  Type
----------------------------------------------------------
 0   0x00000000f0300000  0x0000000000004000  64     MEM
```

The packer wants that address:

```bash
python3 boards/experimental/orange-pi-5-plus/boot/pack_orange_pi_5_plus.py --nvme-bar 0xf0300000
```

Start the image as above, with `pci enum` before `booti`. The kernel then starts from the volume with the role `System`:

```
[MALUM-NVME] Online! PCIe1 Gen3 x4 0000:0000 'INTEL SSDPEKKF256G7L' fw=121P 500118192 blks x 512B (244198 MiB) TRIM=0 HMB=0/0 SMART=1 temp=38C
[MALUM-RK3588] 'INTEL SSDPEKKF256G7L' has an APFS partition
BSD root: disk1s1, major 1, minor 6
load_init_program: attempting to load /sbin/launchd
libignition: 1:      preboot: failed to mount preboot: 13
```

`launchd` ends there, as it wants to write. The `0000:0000` is the drive's vendor and device number, which is in its configuration space, and the driver doesn't read that yet.
