# Documentation

Start here:

- [Installing Malum](INSTALL.md)
- [What works, in detail](STATUS.md), and the [known problems](STATUS.md#known-problems)
- [How it works](HOW-IT-WORKS.md), and what is turned off for it
- [Numbers](PERFORMANCE.md)

On a running system:

- [TVs that cut off the edges](OVERSCAN.md)
- [Wake on LAN](WAKE-ON-LAN.md)
- [Rosetta 2 and Intel apps](ROSETTA.md)
- [Background services and what they cost](DAEMON-DIET.md)
- [Time and local network names](TIME-AND-MDNS.md)
- [Wi-Fi speed](WIFI_PERF.md)
- [Serial console](uart.md)

For people working on the code: [boards and where the code goes](BOARDS.md), the [porting guide](MACOS-27-PI5-PORTING-GUIDE.md), [Apple's USB stack](APPLE-USB-STACK.md),
[the boot profile](BOOT_PROFILE.md), [System Integrity Protection](SIP-MINIMAL.md), how [HDMI](CLEANROOM-HDMI.md) and
[HDMI audio](CLEANROOM-HDMI-AUDIO.md) were written without looking at other drivers, and the [archive](archive/).

## The repository

| Directory | Contents |
|---|---|
| [`core/kernel/`](../core/kernel/README.md), `boards/raspberry-pi-5/boot/` | Kernelcache translator, EL2 stub, trust cache and `kernel_2712.img` packer. Needs the [24 MHz firmware](../core/kernel/README.md#pi-5-system-counter). |
| [`drivers/`](../drivers/README.md), `core/kext/` | Pi 5 kernel drivers and the boot arguments they take |
| [`drivers/v3d71/metal/`](../drivers/v3d71/metal/README.md) | Metal driver plug-in and the 3D benchmark |
| [`drivers/v3d71/air2v3d/`](../drivers/v3d71/air2v3d/README.md) | AIR to V3D shader compiler |
| `core/installer/`, `boards/raspberry-pi-5/installer/` | The installer ([how to use it](INSTALL.md)) |
| [`malum-audio/`](../malum-audio/README.md) | Null CoreAudio output device for apps that need one |
| [`malum-bmc/`](../malum-bmc/README.md) | Pico-based power cycling, UART console and netboot rig for testing |
| [`scripts/`](../scripts/check.sh), [`tests/`](../tests/) | Host checks and unit tests |

To run the host checks on Linux (needs the [toolchain](../CONTRIBUTING.md)):

```bash
./scripts/check.sh
```

The Metal checks need a Mac ([malum-metal](../drivers/v3d71/metal/README.md#verification)).
