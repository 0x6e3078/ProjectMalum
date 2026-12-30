# Orange Pi 5

Experimental: macOS's kernel starts, prints to the serial console and waits for a disk. It uses Ethernet and the HYM8563 clock. What this board
shares with others that have the RK3588 is in [`drivers/experimental/rk3588/`](../../../drivers/experimental/rk3588/README.md).

| | |
|---|---|
| Tried on | Orange Pi 5, 16 GB, started from an NVMe drive with the vendor's U-Boot 2017.09 and its TF-A v2.3 |
| Serial console | The board's three-pin debug header, 3.3 V, **1,500,000 baud** 8N1 |

The loader reads the RAM from the firmware's device tree and gives macOS one block: above 4 GiB if that is large enough, else below. On the 16 GB board
that is 11.9 GiB. Other sizes are only tried with made-up device trees. Without a usable device tree it stops and says why.

## Build

Apple's files first, as in [core/kernel/README.md](../../../core/kernel/README.md): `build/work/vma2_arm64_e.img`, the translated kernel with the EL1
shim, and `DeviceTree.vma2macosap.bin`. Then, in the top folder:

```bash
mkdir -p build/work/orange-pi-5
python3 core/kext/build_malum_kext.py --board orange-pi-5 --experimental \
    --kc-out build/work/orange-pi-5/kernel.img
python3 boards/experimental/orange-pi-5/boot/pack_orange_pi_5.py
```

The image, `build/work/orange-pi-5/orange-pi-5.img`, has 78 MiB. Apple's kernel is in it, so don't
give it to others. With `--ramdisk` and `--trustcache` Apple's RAM disk goes into it as well, and the kernel starts a shell from that. Apple's RAM disk has no `ifconfig` or `ping`.

## Optional Mali-G610 test

The GPU stays off without `malum_mali=1`. For a serial test, build the kernel
above and repack with the SHA-256 checked arch10.8 firmware from linux-firmware
(`LICENCE.mali_csffw`, saved next to it). The loader reserves 10 MiB outside XNU's RAM.

```bash
python3 drivers/experimental/mali-g610/g610_firmware.py
python3 boards/experimental/orange-pi-5/boot/pack_orange_pi_5.py \
    --mali-firmware build/downloads/mali_csffw.bin \
    --extra-args 'malum_mali=1 malum_mali_test=1'
```

Expect `[MALI] CSF ping OK slots=7 ...`, `[MALI] selftest ok` after two
checked 64-bit writes and eviction, then `[MALI] MalumRk3588Accelerator v3
registered`. Save all Mali lines on failure. Omit `malum_mali_test=1` to start
the [experimental service](../../../drivers/experimental/mali-g610/README.md)
without the test. Without firmware the kernel continues without the GPU.

## HDMI

Experimental, 1920x1080 at 60 Hz only. For a test picture, run the packing command above with
`--extra-args malum_hdmi_pattern=1`. The kernel can boot with HDMI unplugged. A worker checks hot plug every
100 ms. Connect a monitor to HDMI out and look for `[RK3588-HDMI]` lines for HPD, power, EDID, PHY lock, the
first frame interrupt and the flip to `41800000`. Expect eight vertical color bars. Only the second bank has a gray ramp along the bottom.
Unplug and reconnect to repeat. A missing or invalid 1080p60 timing logs a reason and still selects 1080p60.
The DDC reader checks the base block and up to seven extensions with a shared 500 ms polling budget.

Without the argument, the driver asks the kernel for a text console and registers IOMobileFramebuffer after
the first interrupt. It releases the console on the first desktop swap. The experimental client accepts root and
WindowServer (UID 88), the 26B131 0x6e0-byte swap layout, a full-screen linear BGRA desktop and a separate
pointer, of which 128 × 128 pixels are shown. When macOS turns the display off, VP0 goes into standby. Other modes,
accelerated presentation, audio and content protection are outside this port.

## Start

Put the image on a FAT partition that U-Boot can read, together with the board's device tree, `rk3588s-orangepi-5.dtb` from its Linux image: the
vendor's U-Boot doesn't set `fdtcontroladdr`. With both on the first partition of an NVMe drive, type at its prompt:

```
pci enum
nvme scan
load nvme 0:1 0x28000000 orange-pi-5.img
load nvme 0:1 0x8300000 rk3588s-orangepi-5.dtb
booti 0x28000000 - 0x8300000
```

The console shows `[RK3588-LOADER]`, `[RK3588-EL2]`, and then the kernel's own log. With a valid clock the log includes these lines:

```
[MALUM-RK3588] interrupt controller: GICv3
[MALUM-RK3588] Orange Pi 5
[MALUM-RTC] clock starts at ... from the HYM8563 chip
[RK3588-ETH] en0 is GMAC1, MAC ...
Waiting on <dict ID="0"><key>IOProviderClass</key><string ID="1">IOMedia</string>...
```

Without a battery the chip can lose the time when power is removed. An invalid date leaves the clock unset until macOS sets it.

The board has to be switched off after that.
