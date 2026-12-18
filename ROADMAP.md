# Project Malum — Engineering Roadmap (WIP)

**Project Malum** runs genuine Apple Silicon **macOS 27.2.1 (Golden Gate, `26B131`)** bare-metal at **pure EL1 (`HCR_EL2.VM = 0`)** on **Raspberry Pi 5 (`BCM2712`)** with native **Broadcom VideoCore VII (`V3D 7.1.7`, 16-QPU @ 1.0 GHz)** Metal GPU acceleration.

---

## Completed Milestones

- [x] **Pure-EL1 `arm64e` → ARMv8.2-A Static Binary Translation (`malum-xlate`):** Zero Stage-2 virtualization (`HCR_EL2.VM = 0`), zero hypervisor traps, 4-core Cortex-A76 SMP at full native speed.
- [x] **Clean-Room C++20 BCM2712 Kernel Driver Suite (`malum-kext`):** Native `SDHCI` APFS root volume boot (`Macintosh HD` + `Data` + System Cryptex), VideoCore Mailbox, `1920×1080` HDMI negotiation, and full `V3D 7.1.7` GPU kernel driver (`4 GiB` MMU, `2,048` BOs, coalescing VA free-list, `2 MiB` OOM tile pool, zero-copy `IOSurface` import, single-syscall `SUBMIT_CL_BATCH`).
- [x] **Full macOS 27.2.1 Aqua Desktop (`WindowServer` + `Finder` + `Dock` + `WallpaperAgent`):** Real 4K Golden Gate wallpaper, transparent Menu Bar, 20 crisp Dock icons + Trash inside frosted Liquid Glass pill, NotificationCenter, Plane-1 anti-aliased Finder shadows, **0 crashes, 0 Metal stubs**.
- [x] **True Hardware Broadcom VideoCore VII (`V3D 7.1.7`) 16-QPU Metal 3D / 2D / Compute Engine (`malum-metal`):**
  - 29 Mesa-compiled 16-QPU SIMD16 shaders (4× occupancy, 0 spills): 3D Blinn-Phong Lit, 3D Blinn-Phong Textured, 2D Bilinear BGRA8, 2D Bilinear `RGBA16Float`→sRGB, 2D 2-Plane `RGB10A8_2P_XR10`, 2D 5-Tap Liquid Glass, 2D Solid, and CSD Compute (`cs_saxpy_f32`, `cs_fill_u32`).
  - Live hardware 3D verified on physical Raspberry Pi 5 silicon: perspective-correct bilinear texturing, Blinn-Phong specular lighting, hardware 32-bit float Z-buffer, hardware backface culling, and hardware alpha blending at **226.1 FPS (720p, 314.0 HW-FPS)** / **115.3 FPS (1080p, 138.5 HW-FPS)**.
- [x] **Apple Metal AIR → Mesa NIR → V3D 7.1.7 Compiler (`malum-air2v3d`):** Compiles **33 / 33 (100%)** stock macOS 27 `SkyLightShaders.air64.metallib` shaders into 4× threaded V3D 7.1.7 QPU machine code with 0 spills.

---

## P0 — Interactive Desktop & Hardware I/O

### 1. Native RP1 USB 3.0 xHCI Keyboard & Mouse HID
- Expose BCM2712 → RP1 PCIe x4 link (`0x1f00000000`) + RP1 dual USB 3.0 xHCI controllers (`0x1f00200000` / `0x1f00300000`) via `malum-kext` so `IOUSBHostFamily` / `IOHIDFamily` drive `WindowServer` mouse & keyboard directly with zero UART intervention.

### 2. Zero-Copy Hardware HDMI Double-Buffered VSync Scanout
- Wire `malum-metal` `presentDrawable:` directly to double-buffered `1920×1080×32` HDMI scanout via VideoCore VII hardware **TFU** (`3.17–3.43 GB/s`) + mailbox virtual-offset page flip with smooth 60 Hz VSync pacing.

### 3. Real Wall-Clock Time (RTC + NTP)
- [x] Native `IORTC` driver for the Pi 5's DA9091 PMIC RTC via VideoCore mailbox (`malum-kext/rtc_bcm2712.cpp`), replacing the read-only `SYS_TIMER` shim.
- [ ] Automatic `timed` NTP sync once Ethernet is online (needed on boards without the optional RTC battery) and mDNS/Bonjour `.local` over `en0` — host tooling and LaunchDaemon ready in `scripts/malum-time-mdns.sh`, `malum-xlate/build_nvme_image.py`, and `docs/TIME-AND-MDNS.md` (pending Pi bench verification).

---

## P1 — Full Dynamic Runtime `malum-air2v3d` & Hardware UIF Textures

### 4. On-Device Runtime `malum-air2v3d` Shader Compilation for Arbitrary Metal Apps & Games
- Cross-compile `malum-air2v3d` (+ static Mesa `broadcom/compiler` + `nir`) for Darwin `arm64`/`arm64e` and invoke it directly from `-[MalumV3DMTLDevice newLibraryWithData:error:]` and `newLibraryWithSource:options:error:`.
- Enables **arbitrary third-party Metal 3D games, WebKit/Safari, CoreImage, QuartzCore, and Apple Aerial wallpapers** to compile stock `.metallib` / AIR bitcode live into VideoCore VII 16-QPU machine code on-device with persistent disk shader caching.

### 5. Full Mipmap Chains & Anisotropic Filtering on Hardware TMU UIF (Base Level Verified Live!)
- Use VideoCore VII's hardware TFU engine to convert resident textures from linear raster to Broadcom **UIF** tiled layout and sample via V3D 7.1.7 hardware TMU bilinear/trilinear/anisotropic units (`TEXTURE_SHADER_STATE`) for maximum 3D game fill-rate and mipmapping.

---

## P2 — Networking, Fast Storage & Audio

### 6. RP1 Gigabit Ethernet (`MACB`) & Wi-Fi/Bluetooth
- Implement `IOEthernetController` in `malum-kext` for RP1 Cadence `MACB` (`0x1f00100000`) + `BCM54213PE` PHY, bringing up native `en0` DHCP/DNS/Safari/SSH, followed by CYW43455 SDIO Wi-Fi & Bluetooth.

### 7. BCM2712 PCIe Gen 3 NVMe Boot (`IONVMeFamily`)
- Complete native `IONVMeFamily` bring-up over Pi 5 PCIe Gen 3 (`config.pi5.txt` already enables `dtparam=pciex1_gen=3`) for 800+ MB/s native NVMe macOS storage.

### 8. HDMI Audio (`CoreAudio`)
- Implement `IOAudioEngine` over BCM2712 HDMI audio so macOS system sounds, media playback, and games output native digital audio.

---

## P3 — Portability Beyond Raspberry Pi 5

- Generalize `malum-xlate` + `malum-kext` cleanly across standard ARMv8.2+ SBCs and non-Apple ARM64 laptops (RK3588, Snapdragon X / Oryon, NVIDIA Orin, Radxa / Orange Pi) via clean board-support manifests.
