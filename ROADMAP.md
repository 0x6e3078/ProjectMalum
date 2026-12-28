# Roadmap

Work in progress. Malum runs the Apple silicon build of macOS 27.2.1 (Golden Gate, `26B131`) bare-metal at EL1
on a Raspberry Pi 5 (`BCM2712`), with `HCR_EL2.VM = 0`. Metal runs on the Broadcom VideoCore VII GPU, a
`V3D 7.1.7` with 16 QPUs at 1.0 GHz.

## Done

- `malum-xlate`: static `arm64e` → ARMv8.2-A translation. Runs at EL1 with Stage-2 off (`HCR_EL2.VM = 0`), SMP
  on all 4 Cortex-A76 cores at full speed.
- `malum-kext`: the C++20 BCM2712 drivers. Boots an APFS root from the SD card over SDHCI (`Macintosh HD` +
  `Data` + System Cryptex), talks to the VideoCore mailbox, negotiates `1920×1080` over HDMI, and drives the
  `V3D 7.1.7` GPU (`4 GiB` MMU, `8,192` BOs, coalescing VA free list, `2 MiB` OOM tile pool, zero-copy
  `IOSurface` import, single-syscall `SUBMIT_CL_BATCH`).
- The macOS 27.2.1 desktop with `WindowServer`, `Finder`, `Dock` and `WallpaperAgent`: 4K Golden Gate wallpaper,
  transparent menu bar, 20 Dock icons and the Trash in the Liquid Glass pill, Notification Center, and
  anti-aliased Finder shadows on plane 1. The NVMe image now turns `WallpaperAgent` off.
- `malum-metal`: Metal 3D, 2D and compute on the V3D's 16 QPUs.
  - 29 shaders compiled with Mesa for 16-QPU SIMD16 (4× occupancy, 0 spills): 3D Blinn-Phong lit, 3D Blinn-Phong
    textured, 2D bilinear BGRA8, 2D bilinear `RGBA16Float`→sRGB, 2D 2-plane `RGB10A8_2P_XR10`, 2D 5-tap Liquid
    Glass, 2D solid, and CSD compute (`cs_saxpy_f32`, `cs_fill_u32`).
  - 3D verified on a physical Pi 5: perspective-correct bilinear texturing, Blinn-Phong specular lighting, and a
    32-bit float Z-buffer, backface culling and alpha blending in hardware. We took back the frame rates that stood
    here: [why](docs/PERFORMANCE.md#taken-back).
- `malum-air2v3d`: the AIR → Mesa NIR → V3D 7.1.7 compiler. Compiles 33 / 33 stock macOS 27
  `SkyLightShaders.air64.metallib` shaders to 4×-threaded V3D 7.1.7 QPU code with 0 spills.

## P0: desktop and hardware I/O

### 1. RP1 USB xHCI keyboard and mouse

- [x] Done. `malum-kext`'s own RP1 xHCI driver handles USB keyboards, mice, hubs and storage, and Apple's USB
  stack works for full-speed HID with `malum_usb=apple`. The plan was to expose the BCM2712 → RP1 PCIe x4 link
  (`0x1f00000000`) and both RP1 USB 3.0 xHCI controllers (`0x1f00200000` / `0x1f00300000`) so
  `IOUSBHostFamily` / `IOHIDFamily` drive the WindowServer mouse and keyboard directly, with no UART in between.

### 2. Zero-copy, double-buffered HDMI scanout with vsync

- [ ] Wire `malum-metal`'s `presentDrawable:` straight to double-buffered `1920×1080×32` HDMI scanout, using the
  VideoCore VII TFU (`3.17–3.43 GB/s`) and a mailbox virtual-offset page flip, paced at 60 Hz vsync.
  WindowServer already negotiates display-directed swaps with `MalumV3DAccelerator`.

### 3. Wall-clock time (RTC + NTP)

- [x] `IORTC` driver for the Pi 5's DA9091 PMIC RTC through the VideoCore mailbox
  (`drivers/bcm2712/rtc_bcm2712.cpp`). It replaced the read-only `SYS_TIMER` shim.
- [ ] Automatic `timed` NTP sync once Ethernet is up (boards without the optional RTC battery need it), and
  mDNS/Bonjour `.local` on `en0`. The host tooling and LaunchDaemon are in `scripts/malum-time-mdns.sh`,
  `boards/raspberry-pi-5/installer/build_nvme_image.py` and `docs/TIME-AND-MDNS.md`. Not verified on the Pi yet.

## P1: runtime shader compilation and UIF textures

### 4. On-device `malum-air2v3d` for any Metal app or game

- [ ] Cross-compile `malum-air2v3d` (with static Mesa `broadcom/compiler` and `nir`) for Darwin
  `arm64`/`arm64e` and call it from `-[MalumV3DMTLDevice newLibraryWithData:error:]` and
  `newLibraryWithSource:options:error:`. The goal is for third-party Metal 3D games, WebKit/Safari, CoreImage,
  QuartzCore and Apple's Aerial wallpapers to compile stock `.metallib` / AIR bitcode to VideoCore VII 16-QPU
  code on the device, with a persistent shader cache on disk.
  The plug-in already compiles AIR in process through [`drivers/v3d71/air2v3d/runtime/`](drivers/v3d71/air2v3d/runtime/).
  Other Metal apps are still hit and miss.

### 5. Full mipmap chains and anisotropic filtering on TMU UIF textures

- [ ] Use the VideoCore VII TFU to convert resident textures from linear raster to Broadcom's UIF tiled layout,
  and sample them through the V3D 7.1.7 TMU's bilinear/trilinear/anisotropic units (`TEXTURE_SHADER_STATE`),
  for 3D fill rate and mipmapping. The base level is verified working on the Pi.

## P2: networking, storage and audio

### 6. RP1 gigabit Ethernet (`MACB`), Wi-Fi and Bluetooth

- [x] `IOEthernetController` in `malum-kext` for the RP1 Cadence `MACB` (`0x1f00100000`) and the `BCM54213PE`
  PHY. `en0` gets a DHCP lease, takes SSH and measures 920 Mbps receive. The original goal listed
  DHCP/DNS/Safari/SSH.
- [x] CYW43455 Wi-Fi over SDIO and Bluetooth, on by default when the firmware is there, and less tested (see the
  [README](README.md#what-works)).

### 7. PCIe Gen 3 NVMe boot

- [x] macOS boots from NVMe over Pi 5 PCIe (Gen 1 to 3, and `boards/raspberry-pi-5/config/config.pi5.txt` already sets
  `dtparam=pciex1_gen=3`), through `malum-kext`'s own NVMe block driver rather than `IONVMeFamily`.
- [x] Speed. 880 MB/s reading and 826 MB/s writing at Gen 3 with our test drive ([how we measured
  it](docs/PERFORMANCE.md#nvme)). The target was 800.

### 8. HDMI audio (CoreAudio)

- [ ] `IOAudioEngine` over BCM2712 HDMI audio, giving CoreAudio stereo LPCM output. The goal is macOS system
  sounds, media playback and games over HDMI. The earlier driver was removed and rewritten clean-room
  ([docs/CLEANROOM-HDMI-AUDIO.md](docs/CLEANROOM-HDMI-AUDIO.md)); it's opt-in (`malum_hdmi_audio=1`) until
  it's tested on the Pi with sound.
- [ ] Stopgap: [`malum-audio/`](malum-audio/README.md)'s null output device, so apps that need an output
  device have one. Built and tested on a Mac; not yet tried on the Pi.

## P3: beyond the Raspberry Pi 5

- Generalize `malum-xlate` and `malum-kext` across other ARMv8.2+ SBCs and non-Apple ARM64 laptops (RK3588,
  Snapdragon X / Oryon, NVIDIA Orin, Radxa / Orange Pi). [docs/BOARDS.md](docs/BOARDS.md) says how a port starts.
