# Project Malum

Malum runs the real Apple silicon build of macOS 27.2.1 (`26B131`) on a Raspberry Pi 5, no VM. XNU and
macOS userspace run straight on the Pi's four Cortex-A76 cores at EL1/EL0, and our drivers handle the BCM2712
and RP1 hardware.

You get the desktop over HDMI with a USB keyboard and mouse, Ethernet, and a Metal driver for the VideoCore VII
GPU. Plenty is still broken (list below). Read the [security section](#security) before putting it on anything
you care about.

[Roadmap](ROADMAP.md) · [Porting guide](docs/MACOS-27-PI5-PORTING-GUIDE.md) · [Pectin](https://github.com/Cosmo/pectin) (Cosmo's experiments repo) · [Sponsor](https://github.com/sponsors/Cam396)

![macOS 27.2.1 desktop on a Raspberry Pi 5](docs/assets/pi5-macos27-desktop.png)

> [!IMPORTANT]
> Use a real Pi 5 power supply (the official 27 W USB-C one or better). On a weak supply, such as a PC's USB
> port, the firmware holds the CPU at 1.0 GHz and the GPU at about half speed, and everything crawls.

## What works

- Boot to the macOS desktop over HDMI, 1080p at 60 Hz from the monitor's EDID.
- USB keyboard, mouse, hubs and storage through our RP1 xHCI driver. Apple's own USB stack is opt-in:
  `malum_usb=apple` runs it on RP1 MSI-X interrupts (ported from Pectin, where Cosmo runs USB drives and boots
  through it) and `malum_usb=apple-poll` on the older polled path. On Malum only the polled path has been
  tested, with a keyboard and mouse. Details in [docs/APPLE-USB-STACK.md](docs/APPLE-USB-STACK.md).
- Gigabit Ethernet as `en0`.
- SD card and NVMe (PCIe Gen 1 to 3) as the system disk.
- Metal on the GPU: WindowServer composites on the V3D and the 3D benchmark below runs on it. Other Metal
  apps are hit and miss.
- Real-time clock, fan control, the power button (hold it about 2.5 s for the shut-down dialog), and thermal
  sensors.
- Opt-in, less tested: Wi-Fi (about 2 MB/s, or `malum_wifi=native` for the real Wi-Fi menu) and Bluetooth
  (`malum_bt=1`).

## Known problems

- No sound. HDMI audio was removed for now while it's reimplemented. Until it's back, videos with sound in
  Safari (YouTube included) won't play unless there's some output device. The
  [null output device](malum-audio/README.md#null-output-device) gives them one that discards the audio.
- Glass and blur materials (menu bar, Dock, popovers) can draw in the wrong place or not at all on the GPU path.
- An "XProtect is damaged" alert shows up on the desktop. You can dismiss it.
- The first boot after setup is slow on an SD card while Spotlight indexes and caches get built. Later boots are
  much faster. `sudo mdutil -a -i off` helps.
- Setup Assistant can keep relaunching over a black screen. [Issue #1](https://github.com/Cam396/ProjectMalum/issues/1)
  has the fix that worked.
- The App Store and Apple ID sign-in are untested and probably won't work.

## Radxa ROCK 5B (RK3588) — Experimental bring-up

Bare-metal macOS 27.2.1 (`26B131`) bring-up on the Radxa ROCK 5B (Rockchip RK3588) is developed on the `feat/rk3588-bringup` branch. It boots to the macOS GUI on real hardware, **but is not yet daily-usable**.

### Hardware-verified on ROCK 5B

- **Core platform**: Bare-metal 8-core boot (4× Cortex-A55 + 4× Cortex-A76), 12 GiB high-DRAM window (`--mem-gb 12`), GIC-600 interrupts, DW8250 UART console, and microSD (`dwmmc`) APFS root disk.
- **Display**: 1080p at 60 Hz over HDMI0 (`VOP2` + `HDPTXPHY0` + `IOMobileFramebufferLegacy`).
- **Networking**: Gigabit Ethernet (`RTL8125B` over PCIe) as `en0` at 1000 Mbps full-duplex.
- **Thermal & fan**: PWM1 fan control driven by the RK3588 7-channel TSADC thermal sensors (hardware `tshut` protection at 120 °C).
- **USB 3.0**: Synopsys DWC3 xHCI controllers (`usb_host1_xhci` / `usb_host2_xhci`) driven by Apple's `AppleUSBXHCIPCI` stack via a 64 MiB 32-bit Low-DRAM DMA pool (`malum_usb=apple`). Covers the blue USB 3.0 ports (bottom port: USB 2.0 + 3.0; top port: USB 3.0 only).
- **USB 2.0 (HID)**: Dedicated RK3588 OHCI controllers (`usb_host0_ohci` with the onboard 4-port USB 2.0 hub and `usb_host1_ohci`) publishing native macOS `IOHIDDevice` instances for hot-plugged USB keyboards and mice on the black USB 2.0 Type-A ports.
- **GPU (ARM Mali-G610 MP4, Valhall Gen 10 / CSF @ 594 MHz)**:
  - CSF MCU firmware boot (`mali_csffw.bin`) and hardware-isolated per-client `AS1` LPAE MMU page tables.
  - GPU-accelerated WindowServer 2D compositor (`mfws-mali`, 75–100% GPU pixel coverage in testing, ~0.8 ms average submit latency).
  - Runtime `AIR -> NIR -> Valhall Gen 10` Metal compute compiler (`mfcs-mali`) handling Apple MPS/SkyLight compute kernels on silicon.

### Current limitations (ROCK 5B)

- **Not daily-usable yet**: After login, mouse cursor responsiveness is severely degraded and macOS Setup Assistant can relaunch on boot; both are open investigations.
- **USB 2.0**: Currently supports HID devices (keyboards/mice, direct or behind a 1-level hub) over OHCI; USB 2.0 High-Speed (EHCI) and USB 2.0 mass storage are not implemented yet.
- **GPU 3D**: Only 2D WindowServer compositing and Metal compute are accelerated on Mali-G610; general 3D render pipelines (`mfrp`) are not yet implemented for Valhall.
- **Missing peripherals**: No audio, NVMe, Wi-Fi, or Bluetooth support on RK3588 yet.

## How it works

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

On the Mac, `./malum-install` downloads and checks the IPSW, builds the disk and writes it to an image file or
a drive. It needs a kernel and armstub you built on Linux first. [docs/INSTALL.md](docs/INSTALL.md) walks
through both.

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
| [`malum-audio/`](malum-audio/README.md) | Null CoreAudio output device for apps that need one |
| [`malum-bmc/`](malum-bmc/README.md) | Pico-based power cycling, UART console and netboot rig for testing |
| [`scripts/`](scripts/check.sh), [`tests/`](tests/) | Host checks and unit tests |
| [`docs/`](docs/) | Install guide, porting guide, translation notes, research archive |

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
ported here with Cosmo's permission. Bluetooth, the native Wi-Fi menu and the 40-pin header
drivers all came from there, along with CM5 and Pi 500+ support, the CPU frequency governor and most of the
sensor work.

Thanks to everyone who's sent PRs or tested on their own boards. The full list is on the
[contributors page](https://github.com/Cam396/ProjectMalum/graphs/contributors).

## Supporting Malum

Sponsorships pay for test hardware: [github.com/sponsors/Cam396](https://github.com/sponsors/Cam396). Test
reports from your own Pi help just as much.

## License

See [LICENSE](LICENSE) and [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
