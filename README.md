# Project Malum

Malum runs the real Apple silicon build of macOS 27.2.1 (`26B131`) on a Raspberry Pi 5, no VM. XNU and
macOS userspace run straight on the Pi's four Cortex-A76 cores at EL1/EL0, and our drivers handle the BCM2712
and RP1 hardware.

You get the desktop over HDMI with a USB keyboard and mouse, Ethernet, and a Metal driver for the VideoCore VII
GPU. Plenty is still broken (list below). Read the [security section](#security) before putting it on anything
you care about.

[Roadmap](ROADMAP.md) · [Porting guide](docs/MACOS-27-PI5-PORTING-GUIDE.md) · [Sponsor](https://github.com/sponsors/Cam396)

![macOS 27.2.1 desktop on a Raspberry Pi 5](docs/assets/pi5-macos27-desktop.png)

> [!IMPORTANT]
> Use a real Pi 5 power supply (the official 27 W USB-C one or better). On a weak supply, such as a PC's USB
> port, the firmware holds the CPU at 1.0 GHz and the GPU at about half speed, and everything crawls.

## What works

- Boot to the macOS desktop over HDMI, 1080p at 60 Hz from the monitor's EDID.
- USB keyboard, mouse, hubs and storage through our RP1 xHCI driver. Apple's own USB stack also runs as an
  opt-in (`malum_usb=apple`), tested so far with a keyboard and mouse only.
- Gigabit Ethernet as `en0`.
- SD card and NVMe (PCIe Gen 1 to 3) as the system disk.
- Metal on the GPU: WindowServer composites on the V3D and the 3D benchmark below runs on it. Other Metal
  apps are hit and miss.
- Real-time clock, fan control, the power button (hold it about 2.5 s for the shut-down dialog), and thermal
  sensors.
- Opt-in, less tested: Wi-Fi (about 2 MB/s, or `malum_wifi=native` for the real Wi-Fi menu), Bluetooth
  (`malum_bt=1`) and HDMI audio (`malum_hdmi_audio=1`).

## Known problems

- Glass and blur materials (menu bar, Dock, popovers) can draw in the wrong place or not at all on the GPU path.
- An "XProtect is damaged" alert shows up on the desktop. You can dismiss it.
- The first boot after setup is slow on an SD card while Spotlight indexes and caches get built. Later boots are
  much faster. `sudo mdutil -a -i off` helps.
- Setup Assistant can keep relaunching over a black screen. [Issue #1](https://github.com/Cam396/ProjectMalum/issues/1)
  has the fix that worked.
- The App Store and Apple ID sign-in are untested and probably won't work.

## How it works

- **Wi-Fi (experimental).** CYW43455 over BCM2712 SDIO2: firmware boot, scan, a WPA2-PSK join through a small
  user-space supplicant (`malum-kext/tools/malum-wifi.c`), and data over `en1`. Throughput is about 2 MB/s so far.
- **Apple's own USB stack (opt-in).** Build with `build_malum_kext.py --apple-usb` and boot with
  `malum_usb=apple`, and Apple's `AppleUSBXHCIPCI` drives the RP1 USB controllers instead of our driver, so
  devices go through the same drivers as on a real Mac. On Malum it has only been tested with a full-speed
  keyboard and mouse. It now takes real RP1 MSI-X interrupts (ported from Pectin, where Cosmo runs USB
  drives and boots through it); `malum_usb=apple-poll` keeps the older polled path. Our own xHCI driver stays
  the default until storage, hubs and USB 3 are tested here. See
  [`docs/APPLE-USB-STACK.md`](docs/APPLE-USB-STACK.md).
- **RTC floor** for boards without the RTC battery, so the clock never starts in 1970.
The kernel expects Apple hardware: pointer authentication, the AIC interrupt controller, Apple's timers and a
pile of custom system registers. The Cortex-A76 has none of that.

- `malum-xlate` rewrites the stock kernelcache ahead of time. PAC instructions become plain ones, and the
  AIC/timer/UART code gets pointed at the Pi's GIC-400, ARM generic timers and PL011. A small EL2 stub
  (about 8 KiB) traps WFI, PSCI calls and a few system registers. Stage-2 stays off (`HCR_EL2.VM = 0`).
- `malum-kext` is a kernel extension with drivers for the SD controller, NVMe, Ethernet, USB, HDMI, the
  VideoCore mailbox, the clock, the fan and the GPU. It's freestanding C++20 built with `-Werror`.
- `malum-metal` is a Metal driver plug-in for the V3D GPU, and `malum-air2v3d` compiles Apple's AIR shader
  bitcode to V3D code through Mesa's NIR.

## Numbers

8 GB Pi 5. A few of the older rows were probably measured on a weak power supply, which makes them low.

| What | Result |
|---|---|
| CPU | 2.4 GHz stock, 3.1 GHz sustained overclocked (`arm_freq=3100`, big cooler, fan driven by the kext) |
| GPU compute | 246 GFLOPS FP32 at 1.0 GHz, 296 GFLOPS at 1.2 GHz (boot self-test) |
| GPU blit (TFU) | 3.2 to 3.4 GB/s |
| 3D benchmark | 226 FPS at 720p, 116 FPS at 1080p |
| SkyLight shaders | 33 of 33 compile through `malum-air2v3d` |
| SD card | 82 to 83 MiB/s reads |
| NVMe | 90 MB/s read, 40 MB/s write at Gen 3 (slow, being worked on) |
| Ethernet | 920 Mbps receive, 865 Mbps transmit |

![The Metal 3D benchmark running on the Pi's V3D GPU](docs/assets/malum-v3d-3d-hw.png)

That's `malum_v3d_3d_game.m`. Every frame is deterministic, so you can reproduce this one exactly.

## Getting started

You need an Apple silicon Mac to build the image, a Pi 5 with a proper power supply, and your own copy of the
macOS 27.2.1 (`26B131`) IPSW. Nothing from Apple is in this repo. The
[porting guide](docs/MACOS-27-PI5-PORTING-GUIDE.md) covers the build and the first boot.

To run the host checks on Linux (needs the [toolchain](CONTRIBUTING.md)):

```bash
./scripts/check.sh
```

The Metal checks need a Mac ([malum-metal](malum-metal/README.md#verification)).

## Repository

| Directory | Contents |
|---|---|
| [`malum-xlate/`](malum-xlate/README.md) | Kernelcache translator, EL2 stub, trust cache and `kernel_2712.img` packer. Needs the [24 MHz firmware](malum-xlate/README.md#pi-5-system-counter). |
| [`malum-kext/`](malum-kext/README.md) | Pi 5 kernel drivers and the boot arguments they take |
| [`malum-metal/`](malum-metal/README.md) | Metal driver plug-in and the 3D benchmark |
| [`malum-air2v3d/`](malum-air2v3d/README.md) | AIR to V3D shader compiler |
| [`malum-bmc/`](malum-bmc/README.md) | Pico-based power cycling, UART console and netboot rig for testing |
| [`scripts/`](scripts/check.sh), [`tests/`](tests/) | Host checks and unit tests |
| [`docs/`](docs/) | Porting guide, translation notes, research archive |
| **[`malum-xlate/`](malum-xlate/README.md)** | Pure-EL1 Apple Silicon (`arm64e`) → ARMv8.2-A static binary translator, EL1/EL2 boot trampoline, TrustCache v2 & `kernel_2712.img` packer. Pi 5 boots require the matching [24 MHz firmware](malum-xlate/README.md#pi-5-system-counter). |
| **[`malum-kext/`](malum-kext/README.md)** | Clean-room C++20 BCM2712 + RP1 driver suite (`V3D 7.1.7` HAL, `IOAccelV3DUserClient`, `SDHCI SDR104 ADMA2-64`, `RP1 Gigabit Eth en0`, `RP1 USB 3.0 xHCI + IOHIDDevice`, `60 Hz VSync HDMI`, `Mailbox`, auto/synthetic KPI linker) |
| **[`malum-metal/`](malum-metal/README.md)** | Native macOS `Metal.framework` GPU driver, V3D 7.1.7 16-QPU CLE/CSD engine, 29-shader Mesa generator, and native Metal 3D benchmark |
| **[`malum-air2v3d/`](malum-air2v3d/README.md)** | Apple Metal AIR (LLVM bitcode) → Mesa NIR → Broadcom VideoCore VII (`V3D 7.1.7`) QPU shader compiler & test suite |
| **[`malum-bmc/`](malum-bmc/README.md)** | RP2040/Pico automated hardware power-cycle, UART console, and Gigabit DHCP/TFTP netboot harness |
| **[`scripts/`](scripts/check.sh)** & **[`tests/`](tests/)** | Single-command host/CI verification (`scripts/check.sh`), binary/portability audit (`scripts/audit_repo.py`), and deterministic Python unit tests |
| **[`docs/`](docs/MACOS-27-PI5-PORTING-GUIDE.md)** | **[Install guide](docs/INSTALL.md)** (`./malum-install` on an Apple silicon Mac), end-to-end **[macOS 27 on Pi 5 Porting Guide](docs/MACOS-27-PI5-PORTING-GUIDE.md)**, **[ARM64e Translation Architecture](docs/ARM64E-PI5-TRANSLATION-ARCHITECTURE.md)**, **[Execution Ledger](docs/EXECUTION-LEDGER.md)**, live captures, and historical research archive |

## Security

Getting this kernel to run on hardware it wasn't built for means turning a lot of protections off:

- No pointer authentication. The A76 doesn't have PAC, so every `PAC*`/`AUT*` is a `NOP` and `RETAA` and
  friends are plain `RET`/`BR`/`BLR`.
- We skip corecrypto's FIPS self-test and stub out FairPlayIOKit's start.
- SIP is off (`csr_active_config` `0x1ff7`, details in [docs/SIP-MINIMAL.md](docs/SIP-MINIMAL.md)). So is the
  sealed-system root hash check and the sealed-snapshot check, and we ignore the `cs_validate_page` taint
  result.
- AMFI still runs. Anything extra you want to run needs its CDHash in the boot trust cache.
- Every GPU client shares one GPU address space. Only WindowServer and root diagnostics get direct scanout
  mappings. More in [SECURITY.md](SECURITY.md).

Run it on a Pi that has nothing on it you need to protect.

## Legal

The repo contains no Apple binaries, IPSWs, kernelcaches, frameworks or cryptexes. You supply your own
macOS 27.2.1 IPSW. The drivers, Metal runtime, translator and shader compiler were written for this project.
Mesa's V3D compiler and packet headers are used under their MIT license; see
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

## Credits

Malum started as a ravynOS bring-up lab. *Malum* is Latin for apple.

Cosmo's [Pectin](https://github.com/Cosmo/pectin) is where a lot of the newer driver work started, and it's
ported here with Cosmo's permission. Bluetooth, HDMI audio, the native Wi-Fi menu and the 40-pin header
drivers all came from there, along with CM5 and Pi 500+ support, the CPU frequency governor and most of the
sensor work.

Thanks to everyone who's sent PRs or tested on their own boards. The full list is on the
[contributors page](https://github.com/Cam396/ProjectMalum/graphs/contributors).

## Supporting Malum

Sponsorships pay for test hardware: [github.com/sponsors/Cam396](https://github.com/sponsors/Cam396). Test
reports from your own Pi help just as much.

## License

See [LICENSE](LICENSE) and [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
