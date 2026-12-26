<h1 align="center">
  <a href="docs/assets/logo/malum-light.svg#gh-light-mode-only"><img src="docs/assets/logo/malum-light.svg" alt="Malum" width="350"></a>
  <a href="docs/assets/logo/malum-dark.svg#gh-dark-mode-only"><img src="docs/assets/logo/malum-dark.svg" alt="Malum" width="350"></a>
</h1>

![A Raspberry Pi 5 up close, with the words: This runs macOS.](docs/assets/hero.webp)

<p align="center"><strong>On a Raspberry Pi 5. With hardware-accelerated Metal graphics.</strong><br>
No virtual machine. No remote desktop. No Linux underneath.</p>

<p align="center">
  <a href="#install"><strong>Install</strong></a> ·
  <a href="#what-works">What works</a> ·
  <a href="#how-it-works">How it works</a> ·
  <a href="#security">Security</a> ·
  <a href="docs/README.md">Docs</a> ·
  <a href="https://github.com/Cosmo/pectin">Pectin</a> (sister project) ·
  <a href="https://github.com/sponsors/Cam396"><strong>♡ Sponsor</strong></a>
</p>

![Xcode runs a small app, and the iPhone Simulator beside it draws the Malum logo](docs/assets/pi-xcode-simulator.webp)

The Pi built the app. It's running the iPhone Simulator, too.

## It shouldn't work

macOS expects Apple's chips at every level. The Pi has none of them.

- On the way to the desktop, macOS asks for something the Pi's chip can't do about **1.7 million times**. Malum steps in every time.
- The desktop is drawn by **a Metal driver Apple never wrote**, on a GPU Apple never used.
- And **About This Mac** says *Raspberry Pi 5*.

## Pick a rabbit hole

<p align="center">
  <a href="#see-it"><img src="docs/assets/tile-show.webp" alt="Show me: pictures and numbers" width="49%"></a>
  <a href="docs/HOW-IT-WORKS.md"><img src="docs/assets/tile-how.webp" alt="How is that even possible? How it works" width="49%"></a>
  <a href="#install"><img src="docs/assets/tile-want.webp" alt="I want one: install Malum" width="49%"></a>
  <a href="#what-doesnt-work"><img src="docs/assets/tile-broken.webp" alt="What's broken? Known issues" width="49%"></a>
  <a href="CONTRIBUTING.md"><img src="docs/assets/tile-hack.webp" alt="Let me hack on it: contribute" width="49%"></a>
  <a href="https://github.com/sponsors/Cam396"><img src="docs/assets/tile-help.webp" alt="Fund the next fix: sponsor Malum" width="49%"></a>
</p>

## See it

Every screen here was recorded on the Pi.

![A walnut desk at night: a monitor with Xcode and the iPhone Simulator, a keyboard, a mouse, a steaming mug, and in the lamp light the small Raspberry Pi 5 the monitor is plugged into](docs/assets/whole-computer.webp)

That little board is the whole computer.

![Xcode, an iPhone home screen in the Simulator, and About This Mac saying Raspberry Pi 5 in front](docs/assets/xcode-iphone-about.webp)

Xcode, an iPhone app, and About This Mac saying *Raspberry Pi 5*.

![Two Terminal windows on the Pi. Left: fastfetch says macOS 27.2.1, a Broadcom BCM2712 processor and a VideoCore VII GPU. Right: the Malum mascot, and "hello from a Raspberry Pi 5"](docs/assets/pi-fastfetch.webp)

Hello from the Terminal.

![The Malum logo built from small cubes, with the mouse pointer pushing a hole into its corner](docs/assets/pi-metal-cubes.webp)

7,680 cubes, live on the Pi's own GPU. You can poke holes in it.

![Up to 2,100 in Geekbench 7 multi-core, up to 120 fps on the desktop, up to 1 Gbit/s over Ethernet](docs/assets/numbers.webp)

Best results, overclocked. [All numbers, stock ones too](#numbers).

**This week it was Intel apps and Minecraft.** Star the repo to see what starts working next.

It's still an experiment, so give it a spare SD card and read [Security](#security) first.

## What works

![What runs on the Pi: Xcode, iPhone apps in the iOS 27.3 Simulator, Minecraft Java Edition, Metal graphics, old Intel apps through Rosetta 2, Safari, Firefox and Spotify, Gigabit Ethernet and Wi-Fi, USB, fan, clock and power button](docs/assets/what-runs.webp)

Tested on an 8 GB Pi 5 with macOS 27.2.1 (`26B131`).

<details>
<summary><b>The fine print, part by part</b></summary>

| Part | On the Pi |
|---|---|
| Desktop | The full macOS desktop at 1080p, drawn by the Pi's GPU, up to 120 Hz if your monitor has it. Dragging windows can still stutter. |
| Xcode | Write a SwiftUI app, press Run, and it runs. |
| iPhone Simulator | Boots iOS 27.3 and runs apps. It takes its time, and many of its background services have to be off. |
| Metal apps | SpriteKit and SceneKit draw. Other apps are hit and miss, and Weather still crashes. |
| Safari | Pages, JavaScript, WebGL and video, drawn by the GPU. Google Maps is missing its controls. |
| Spotify, Firefox | Spotify's Mac app plays your music once HDMI sound is on. Firefox plays Widevine video. |
| Minecraft: Java Edition | Yes, really. In a small window and with mods, for now. We changed one of the mods for the Pi, and that version isn't published yet. |
| Intel apps | Old Intel Mac apps run through Rosetta 2. Slowly. You add Apple's Rosetta yourself, by hand. [Details](docs/ROSETTA.md) |
| Two displays | Each gets its own desktop. A faster way of drawing is in, but off until we've tested it with two monitors. |
| TVs that cut off the edges | There's an Underscan slider in System Settings. |
| HDMI sound | Off until you turn it on with `malum_hdmi_audio=1`. We'd like to hear from more TVs. |
| Ethernet and Wi-Fi | Gigabit over the cable, and WPA2 Wi-Fi from the normal menu. WPA3 is built in, but off until we've tested it. |
| Bluetooth | It starts and shows up in macOS. Mice and headsets need more testing. |
| Storage | macOS starts from an SD card. NVMe is in too: up to 63 commands at once, host memory buffer, and PCIe Gen 2, or Gen 3 with one line in `config.txt`. [Pectin](https://github.com/Cosmo/pectin) reads at over 500 MB/s with a similar driver. We don't have a drive to test Malum's with, so [tell us your number](https://github.com/Cam396/ProjectMalum/issues/new). |
| Start over the network | macOS can come from another computer over Ethernet. One Pi 5 has reached the desktop that way, once. We're still testing it. |
| USB | Keyboards, mice, hubs and drives. Plug them in and they work. |
| 40-pin header | GPIO, I²C, SPI and serial. Off until you turn it on with `malum_header=1`. |
| Fan, clock, power button | All there. Restart and shut down work too. |
| Remote Login (SSH) | Give the installer your SSH key and it's on from the first start. |
| Compute Module 5 | [SirBryan](https://github.com/Cam396/ProjectMalum/pull/51) reached the desktop on one in one test. In the latest one, with an NVMe drive, the start stopped halfway. The cause isn't known yet. SirBryan's fix for its Ethernet is in, but not confirmed on a CM5 yet. |

[The full list](docs/STATUS.md) has the details.

</details>

## What doesn't work

Not yet, anyway:

- **Apple Music** and other FairPlay-protected music and video
- **Sleep** and the **camera**
- **Hardware video decoding.** Video plays, but the processor does the work.
- **App Store and Apple ID.** Untested, and sign-in probably won't work.
- **Short pauses.** The desktop can stop for up to about two and a half seconds, mostly the first time something opens.

Want one of these gone? That's what [Help out](#help-out) is for. The rest is in
[the known problems](docs/STATUS.md#known-problems), with workarounds where we have one.

## Install

**One command on a Mac. That's the whole setup.**

1. Open Terminal on an Apple silicon Mac and paste this:

   ```bash
   curl -fsSL https://raw.githubusercontent.com/Cam396/ProjectMalum/main/install.sh | bash
   ```

2. Answer a few questions and pick the SD card. The mascot does the rest.
3. When it says "is ready: put it in the Pi", put the card in the Pi and plug in the power.

It takes about 30 minutes on a fast connection, most of it Apple's 25.6 GB download, plus the time to write the card.

**The installer is new.** It was tested on disk images, and an image built only on a Mac started a Pi 5 over the network
and reached the desktop, once. Nobody has started a Pi from a card it made yet, so please
[tell us](https://github.com/Cam396/ProjectMalum/issues/new) how it goes, good or bad.

No Linux machine, no Xcode, no Homebrew. macOS comes straight from Apple, and nothing from Apple is in this repo.

You need an Apple silicon Mac with about 100 GB free, a Raspberry Pi 5 with 8 GB of memory and the official 27 W supply, and a spare SD card of 32 GB or more. **The card gets erased**, but only after you've typed its name. The installer can write an NVMe drive in a USB enclosure too, but [we haven't tested starting from one](docs/STATUS.md#nvme).

Want to look before you run it? [Read the script](install.sh), or [clone the repo and start it yourself](docs/INSTALL.md).

**[The full install guide →](docs/INSTALL.md)**

> [!WARNING]
> Don't install macOS updates. They replace the kernel and system files Malum boots with. New images don't fetch them
> by themselves.

> [!TIP]
> Everything crawls? Check the power supply. On a weak one, such as a PC's USB port, the Pi stays at 1.0 GHz.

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

macOS expects Apple hardware. The Pi has none of it, so three parts make up the difference:

![macOS 27 on top, the Raspberry Pi 5 below, and three parts in between: malum-xlate rewrites the kernel, malum-kext adds the drivers, malum-metal brings Metal to the Pi's GPU. There is no virtual machine.](docs/assets/three-parts.webp)

[`malum-xlate`](malum-xlate/README.md) works ahead of time. A stub of about 8 KiB below the kernel answers the few calls
that remain. [`malum-kext`](malum-kext/README.md) holds the drivers. [`malum-metal`](malum-metal/README.md) and
[`malum-air2v3d`](malum-air2v3d/README.md) run Apple's shaders on the Pi through Mesa's compiler.

**[Read the whole story →](docs/HOW-IT-WORKS.md)**

<details>
<summary><b>Why do some tools say <code>VirtualMac2,1</code>?</b></summary>

Malum starts from the kernel Apple makes for virtual Macs, because it expects the least Apple hardware, and macOS keeps
that name. Here it runs directly on the Pi, with nothing underneath but the boot code.

</details>

## Numbers

![Up to 2,100 multi-core and 940 single-core in Geekbench 7, 120 fps on the desktop, 1 Gbit/s over Ethernet, 140 Mbit/s over Wi-Fi, 90 MB/s from the SD card](docs/assets/best-numbers.webp)

Rounded up a little. Measured: [936 and 2,097 in Geekbench 7](https://browser.geekbench.com/v7/cpu/1140590), 941 Mbit/s over
Ethernet, 135 Mbit/s over Wi-Fi, 87 MB/s from the SD card. That's an overclocked Pi with a big cooler: 3.4 GHz for
Geekbench, 3.1 GHz for the rest. The 120 fps is the best case, seen on a 120 Hz monitor. Our own test screen stops at 60.

A stock Pi scores [728 and 1,777](https://browser.geekbench.com/v7/cpu/1140693). **[All numbers, and how we measured them →](docs/PERFORMANCE.md)**

## Security

**Use a Pi with nothing on it that you need to protect.** To run here, macOS gives up a lot of its defenses:

- **Off:** System Integrity Protection, the checks of the sealed system volume, FairPlay, and one self-test of Apple's
  crypto library.
- **Missing:** pointer authentication, which the Pi's processor doesn't have, and separate GPU memory for each program.
  They all share one address space.
- **Still on:** Apple's code signing check (AMFI).

[SECURITY.md](SECURITY.md) and [docs/SIP-MINIMAL.md](docs/SIP-MINIMAL.md) say exactly what is off and why.

## Malum and Pectin

![The words malum and pectin as big letters on a wooden desk. In front of them, the Malum mascot pushes a Raspberry Pi 5 into place](docs/assets/malum-pectin.webp)

*Malum* is Latin for apple. Pectin is what you find inside one.

Three people, two projects, one goal: macOS running directly on a Raspberry Pi.

[Cam396](https://github.com/Cam396) started [Project Malum](https://github.com/Cam396/ProjectMalum), [Cosmo](https://github.com/Cosmo) started [Pectin](https://github.com/Cosmo/pectin), and [Jeff Geerling](https://github.com/geerlingguy) helps build both. Jeff brings deep Raspberry Pi knowledge, plenty of hardware and the crazy experiments, like [an AMD graphics card on a Pi](https://github.com/Cosmo/pectin/issues/13).

We’ve been in touch almost from the start. We share code, ideas and test results, and what works in one project often ends up in the other.

<details>
<summary><strong>Which one should I pick?</strong></summary>

Both give you the real macOS desktop, and both aim to make it feel like Apple built it for the Pi. Malum gives you more options to tune it your way. Pectin keeps it simple, with defaults picked for you. Each runs from its own drive, so you can try both.

</details>

<details>
<summary><strong>Why not a single repo?</strong></summary>

With two, we can try different ideas at the same time and keep what works best.

</details>

## Thanks

![Two block figures finish a heart made of blocks in many colors: Thank you. For every PR, every test and every bug report.](docs/assets/thanks.webp)

With Cosmo's permission, Bluetooth, the Wi-Fi menu, the 40-pin header, the groundwork for the CM5 and Pi 500+ and most
of the sensor work came from [Pectin](https://github.com/Cosmo/pectin). Pectin
[builds on Malum's work](https://github.com/Cosmo/pectin/blob/main/ACKNOWLEDGMENTS.md) in turn.

Thanks to everyone who has sent PRs or tested on their own boards. The full list is on the
[contributors page](https://github.com/Cam396/ProjectMalum/graphs/contributors). Malum started as a ravynOS bring-up lab.

## How the pictures are made

![The same desk three times: the bare 3D models, plain gray clay, and the finished picture](docs/assets/making.webp)

**No AI images.** The desk and the cards are 3D scenes, modeled, lit and rendered in [Blender](https://www.blender.org).
The board is Raspberry Pi's own CAD model. The macOS screens are real, recorded on a Raspberry Pi 5.

<details>
<summary><strong>What it takes to film a computer the size of a credit card</strong></summary>

| Machine | What it does |
| --- | --- |
| **Raspberry Pi 5** | The star. Every macOS screen is recorded on it. |
| Core i7-14700K, 64 GB, two RTX 4070 Ti | Builds the scenes, renders, cuts the film |
| Core i7-13700K, 64 GB, RTX 3080 | Renders, overclocked, fans at 100% |
| Core i7-14700KF, 64 GB, RTX 3080 | Renders, on a short leash because it likes to crash |
| Core i9-11900K, 64 GB, RTX 3070 | Renders |
| MacBook Pro, M1 Pro | Renders the still pictures |

That's five graphics cards. The film's last shot alone is 440 frames. Random frames are rendered a second time on
another machine and compared, so a bad card can't sneak in a wrong pixel.

</details>

## Help out

<p align="center">
  <a href="https://github.com/Cam396/ProjectMalum"><img src="docs/assets/help-star.webp" alt="Star the repo" width="49%"></a>
  <a href="https://github.com/Cam396/ProjectMalum/issues/new?title=HDMI%20sound%20on%3A%20&body=TV%20or%20monitor%20model%3A%20%0AMalum%20commit%3A%20%0AHow%20did%20it%20sound%20%28clean%2C%20choppy%20or%20missing%29%3A%20%0A"><img src="docs/assets/help-sound.webp" alt="Test HDMI sound and tell us how it went" width="49%"></a>
  <a href="CONTRIBUTING.md"><img src="docs/assets/help-code.webp" alt="Write code: how to contribute" width="49%"></a>
  <a href="https://github.com/sponsors/Cam396"><img src="docs/assets/help-sponsor.webp" alt="Sponsor the hardware" width="49%"></a>
</p>

- **HDMI sound** is the most useful report right now. Turn it on, listen, and the card opens an issue that's already
  filled in. Add your TV or monitor, the Malum commit, and whether it was clean, choppy or missing.
- **Looking for something to build?** The [roadmap](ROADMAP.md) has the list.
- **Sponsoring buys hardware** to reproduce bugs and test fixes. If your Pi boots with one NVMe adapter and hangs with
  another, I want both on my desk.

[![You read the whole thing. Star it so you find it again.](docs/assets/end.webp)](https://github.com/Cam396/ProjectMalum)

## Legal and license

The repo contains no Apple binaries, IPSWs, kernelcaches, frameworks or cryptexes. You supply your own macOS 27.2.1
IPSW. The drivers, Metal runtime, translator and shader compiler were written for this project. Mesa's V3D compiler and
packet headers are used under their MIT license. The board in the pictures is Raspberry Pi's own CAD
model, (c) 2026 Raspberry Pi Ltd, MIT license, modified.

Malum is under the [MIT license](LICENSE). See [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) for the rest.

Malum is not affiliated with Apple or Raspberry Pi. Mac, macOS, Xcode and iPhone are trademarks of Apple Inc. Raspberry
Pi is a trademark of Raspberry Pi Ltd.
