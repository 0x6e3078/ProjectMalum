# Radxa ROCK 5B

Experimental: macOS's kernel starts with dynamic RAM sized from U-Boot's device tree (using RAM above 4 GiB when present), prints to the serial console, reads/stores the wall clock from the onboard HYM8563 RTC on `i2c6` (`I2C6_M0`, `GPIO0_C7`/`GPIO0_D0`), registers the RK3588 `dw_mmc` microSD slot (`0xfe2c0000`) as a read-only `IOBlockStorageDevice` (pass `malum_sdhci_rw=1` in boot-args to opt into writes), reads an M.2 NVMe drive on the 4-lane PCIe3 slot (read-only), brings up Ethernet (`en0`, Realtek RTL8125B over PCIe), brings up both USB 2.0 OHCI host controllers (`0xfc840000` and `0xfc8c0000`) with a native `IOHIDDevice` bridge (`MalumRk3588USB2Host` / `MalumRk3588USB2HIDDevice`) for keyboards, mice, and 1-level hubs, and exposes both USB 3.0 DWC3 xHCI controllers (`0xfc400000` and `0xfcd00000`) through Apple's `AppleUSBXHCIPCI` stack. What this board shares with others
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

Put the image on a FAT partition that U-Boot can read, for example the first one of a microSD card, and type at its prompt (`pci enum` **must** run before booting so `pcie@fe150000` for NVMe and `pcie@fe190000` for the onboard RTL8125B are initialized — without it, the first register read of an unclocked PCIe controller can hang the board; leaving EHCI/OHCI unbound while running `usb start` initializes DWC3 clocks/PHYs):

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

The console shows `[RK3588-LOADER]`, `[RK3588-EL2]`, and then the kernel's own log including `[MALUM-RTC]` (with the HYM8563 clock registered, the kernel skips the 1-minute RTC wait), `[MALUM-NVME]`, `[RK3588-SDMMC]`, `[RK3588-ETH]`, `[RK3588-USB2]` OHCI0/OHCI1 bring-up, `IOHIDDevice` publication, and `[RK3588-USB]` bring-up for `usb_host1_xhci` (`INTID 253`) and `usb_host2_xhci` (`INTID 254`):

```
[MALUM-RK3588] interrupt controller: GICv3
[MALUM-RK3588] Radxa ROCK 5B
[RK3588-SDMMC] Ready: ...
[RK3588-ETH] ONLINE! en0 RTL8125B ...
[RK3588-ETH] Link UP: 1000 Mbps full-duplex (PHYstatus=0x00f3)
```

On hardware, `en0` registration, `1000 Mbps full-duplex` link-up, DHCPv4/IPv6 SLAAC/SSH packet traffic, and 10 consecutive `ifconfig en0 down` / `up` + `ping` cycles (zero RX/TX errors) have been verified on this driver.

## Known limitations

- Requires U-Boot `pci enum` before `booti` to bring up `pcie@fe190000`; without `pci enum`, the first register read of the unclocked PCIe controller can hang the board.
- If the RTL8125B eFuse has no valid MAC address, the driver uses a fixed locally-administered fallback MAC (`02:52:4b:35:88:01`), so two such boards on the same network will get the same address.
- Polls RX/TX/PHY on a 1 ms worker thread on 1 core (no MSI/INTx interrupt handler yet), bounded to 64 packets per millisecond (~770 Mbit/s maximum for 1500-byte frames), 1500-byte MTU without hardware checksum/VLAN offload, and accepts all multicast in `MAR0`/`MAR4` (filtered by the BSD stack).
