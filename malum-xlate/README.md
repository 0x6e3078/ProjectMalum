# `malum-xlate` — Pure-EL1 Apple Silicon → ARMv8.2-A Binary Translator & Boot Shim

`malum-xlate` statically translates a stock Apple Silicon (`arm64e`, `vma2`) macOS 27.2.1 XNU kernelcache so it runs **bare-metal at EL1 on standard ARMv8.2-A Cortex-A76 silicon** (Raspberry Pi 5 / `BCM2712`) with **zero Stage-2 virtualization (`HCR_EL2.VM = 0`)** and **zero runtime hypervisor trap overhead**.

## Key Components

| File | Role |
|---|---|
| `malum_xlate.py` | Static ARM64e kernelcache translator: neutralizes Apple-proprietary PAC / APRR / SPRR / GXF / AIC instructions and maps Apple `vma2` assumptions onto standard ARMv8.2-A EL1 |
| `malum_el1_shim.c` | Bare-metal EL1/EL2 boot trampoline, Apple `boot_args` constructor, BCM2712 GIC-400 + PL011 UART + generic timer handoff, and TrustCache v2 staging |
| `inject_el1_shim.py` | Injects the EL1 shim and platform patches cleanly into the translated kernelcache |
| `malum_el2.S` / `malum_el2.c` | Minimal EL2 → EL1 drop stub (`HCR_EL2.VM = 0` — strictly disables Stage-2 translation!) |
| `malum_pack.py` | Packs the Apple DeviceTree, TrustCache and translated `vma2` Mach-O into the Pi 5 kernel image. Requires the matching 24 MHz armstub at boot. |
| `build_armstub.py` | Builds the Pi 5 EL3 firmware and its notices from pinned TF-A sources |
| `malum_audit.py` | Verifies zero untranslated Apple-proprietary encodings, valid branch fixups, and TrustCache sorting |
| `extract_ipsw.py` | Extracts the `vma2` kernelcache, DeviceTree and TrustCaches (optionally OS/Cryptex images) from a local IPSW into the default `build/` paths the other tools read |
| `appledt.py` / `nvram.py` | Apple flattened DeviceTree reader/writer and empty CHRP NVRAM bank builder used by `malum_pack.py` (`python3 malum-xlate/appledt.py DT.bin` dumps a DeviceTree) |
| `build_nvme_image.py` / `gpt.py` | Builds the NVMe disk image on a Mac (see below); `gpt.py` appends the iSC partition to its GPT |
| `tryboot.txt` | Bootloader config used instead of `config.txt` for one `tryboot` reboot; boots `malum/kernel_2712.img` |
| `config.pi5.txt` | Raspberry Pi 5 EEPROM/firmware configuration (`arm_64bit=1`, PCIe Gen 3, UART, VideoCore HDMI) |

## Preparing the kernelcache from a local IPSW

Requires Python 3.10+. Run from the repository root.

1. Extract the `vma2` inputs (macOS, or Linux with `liblzfse1` installed):

   ```bash
   python3 malum-xlate/extract_ipsw.py /path/to/UniversalMac_27.2.1_26B131_Restore.ipsw
   ```

   This writes `build/downloads/macos27-27.2.1-26B131/` (kernelcache Mach-O, `DeviceTree.vma2macosap.bin`),
   `build/macos27-rootfs/*.trustcache` and `build/work/vma2_raw.img`, and refuses a kernelcache whose
   `__TEXT_EXEC` does not match `malum_xlate.py`. Add `--ramdisk` to also write the restore ramdisk as
   `build/work/ramdisk_gpt.raw` (GPT + APFS), `--images` for the OS/Cryptex/ramdisk images (~20 GB)
   and `--decrypt` to decrypt the `.aea` ones (needs network and `liblzfse`; `brew install lzfse` on macOS).

2. Translate and inject the EL1 shim (needs `aarch64-linux-gnu-gcc`, `-objdump`, `-nm` and `-objcopy`;
   on Raspberry Pi OS: `sudo apt install gcc binutils`):

   ```bash
   python3 malum-xlate/malum_xlate.py        # build/work/vma2_raw.img -> vma2_arm64.img
   python3 malum-xlate/inject_el1_shim.py    # vma2_arm64.img -> vma2_arm64_e.img
   ```

   Pass `--csr-config <mask|preset|flags>` (default `0x1ff7`, presets `baseline`/`minimal`/`strict`) to
   override `csr_active_config` on fresh injection or `--reinject` (see `docs/SIP-MINIMAL.md`).

3. Build and inject the Pi 5 driver suite (needs `clang`, `ld.lld` and `llvm-objcopy`;
   on Raspberry Pi OS: `sudo apt install clang lld llvm`):

   ```bash
   python3 malum-kext/build_malum_kext.py    # rewrites vma2_arm64_e.img in place
   ```

4. For the graphics desktop, build [RavynV3DMetal](../malum-metal/README.md) on
   an Apple silicon Mac from the same commit. Make the signed bundle available
   to the packer and stage it intact in the target Data volume's
   `/Library/GPUBundles/`. Pack `build/work/kernel_2712_macos27.img` with both
   slices of the executable in the trust cache.

   ```bash
   binary=build/malum-metal/RavynV3DMetal.bundle/Contents/MacOS/RavynV3DMetal
   python3 malum-xlate/malum_pack.py --trustcaches "$(ls build/macos27-rootfs/*.trustcache | paste -sd, -)" \
     --extra-bins "$binary"
   ```

   Verify both printed CDHashes match the Metal build. The single-module
   `--trustcache` path does not process `--extra-bins`. For the NVMe examples
   below, append `,"$binary"` to the existing list when using this plug-in.

5. Build the matching [24 MHz firmware](#pi-5-system-counter) before booting.

## Pi 5 system counter

This experimental BCM2712 build targets macOS 27.2.1 (26B131), little-endian
ARM64 with 16 KiB XNU pages. It matches the 24 MHz timebase assumed by some
macOS deadline calculations. CPU, GPU and HDMI clock settings are independent.

On Linux use Python 3.10+, GNU tar, patch, Make, GCC and binutils with the
`aarch64-linux-gnu-` prefix. Tested with GCC 14.2 and Make 4.4.1.
The builder checks the SHA-256 of the TF-A v2.16.0 archive before extraction.

```bash
mkdir -p build/downloads
curl -fL https://codeload.github.com/ARM-software/arm-trusted-firmware/tar.gz/87cc230066271910096e025cf07376dba6c361d8 \
  -o build/downloads/tf-a-2.16.0.tar.gz
python3 malum-xlate/build_armstub.py build/downloads/tf-a-2.16.0.tar.gz
python3 -m unittest discover -s tests -p test_armstub.py -v
```

For a dedicated boot partition, back up the existing kernel and configuration.
Copy `build/work/kernel_2712_macos27.img` as `kernel_2712.img` and place
`build/work/malum-24mhz.bin` and `build/work/malum-24mhz-notices.txt` alongside it.
Set [`armstub=malum-24mhz.bin`](https://www.raspberrypi.com/documentation/computers/config_txt.html#armstub)
in the active `config.txt`. For TFTP, stage the firmware, notices and config
at the root of `MALUM_TFTP_DIR` before using `--deploy-tftp`.
Keep the kernel and firmware together when upgrading or rolling back. To
return to a stock-counter build restore its kernel and original config.

TF-A runs at EL3 before the kernel. It programs the local prescaler to
`round(2^31 × 24 / 54)` and measures counter ticks against the independent
1 MHz system timer over 10 ms. An error of 0.5% or more, a stalled timer
or an excessive sampling delay stops boot. PSCI sets `CNTFRQ_EL0` on each
core. EL2 checks the rate before entering XNU, which gets a 32-bit root
frequency and two 64-bit timer properties per CPU. Stock 54 MHz firmware
will stop at this check.

For a board test capture J14 at 115200 8N1 with `--console debug`.
Look for `Malum: verified counter 24000000 Hz` and
`CNTFRQ=0x00000000016e3600`. Confirm all four cores start and compare a
timed sleep against an external clock. Host tests cannot establish the
physical rate, desktop responsiveness or successful boot.

## Preserving the userspace corecrypto self-test on 26B131

On an SD installation with the original `cc_fips_test`, rewriting instructions in
`libcorecrypto.dylib` changes the bytes covered by its startup HMAC. The Pi 5
reported `fipspost_post_integrity: -74` and panicked after the process exited.
The experimental EL1 shim now emulates Tier 1 substitutions on the 36 aligned
16 KiB pages that overlap `__TEXT,__text`, including faults outside that section
on the first or last page. Other writable pages retain the existing rewrite path.

The little-endian vma2 build uses a 64-byte sample at page offset `0x3000`
inside the checked section on every page. Matching an FNV-1a fingerprint only
prevents writes. It grants no permissions and cannot validate the code. A collision
can cause extra traps. A changed sample can miss protection. Revalidate the page
layout and samples before supporting a new cache. Remove this exception when
translation can preserve the original bytes for all executable mappings.

Repeated traps can slow cryptographic work. The shim uses Malum's existing
substitutions, including unauthenticated branches, ignored DIT writes and ISB
for SB. It preserves flags, reads branch targets before changing LR and writes
zero for decoded MOV-from-XZR substitutions. On the emulation path unsupported
counter reads go to XNU's illegal-instruction handler. This change leaves the
separate kernel integrity bypass in `malum_xlate.py` and the NVMe installer's
replacement of `cc_fips_test` unchanged. It provides no FIPS certification.

The build uses checked-in fingerprints. To reproduce them locally, use the
arm64e `.01` subcache from the 26B131 OS cryptex. The generator verifies the
SHA-256 of the entire page span before emitting any output.

```bash
export MALUM_DYLD_01=/path/to/dyld_shared_cache_arm64e.01
python3 malum-xlate/corecrypto_pages.py "$MALUM_DYLD_01" | cmp - malum-xlate/corecrypto_pages.h
python3 tests/test_el0_translate.py -v
```

Without that input the host test uses synthetic pages. With it the test also
compares every byte, checks the stored HMAC and demonstrates a mismatch after
the old exhaustive page scan.

On one Pi 5 (8 GB) with the original userspace test on the same 26B131 SD
installation, the J14 log at `154584f` showed 22 passes, an integrity failure
and a panic. With the kernel from `27ec006`, all 23 tests passed, including
`fipspost_post_integrity`. The test returned true and launchd reported
`Early boot complete`. This verifies the startup check for that boot only.

## Booting from Raspberry Pi OS with tryboot

Raspberry Pi OS stays the default. After `sudo reboot '0 tryboot'` the bootloader reads `tryboot.txt` instead of
`config.txt` once; a power cycle returns to Pi OS.

1. Connect a serial adapter at 115200 8N1 to XNU's console. By default that is RP1 UART0 on the
   40-pin header: GPIO14/TXD (pin 8) to adapter RX, GPIO15/RXD (pin 10) to adapter TX, GND (pin 6); with a
   Raspberry Pi Debug Probe's UART port: yellow to pin 8, orange to pin 10, black to pin 6. If a HAT covers
   the header, pack with `--console debug` and plug the Debug Probe's 3-pin JST cable into the J14 debug
   UART instead (it needs `BOOT_UART=1` in the bootloader config; check with `rpi-eeprom-config`).

2. Install the image, the board DTBs and `tryboot.txt`. The
   [`os_prefix`](https://www.raspberrypi.com/documentation/computers/config_txt.html#os_prefix)
   directory needs the kernel and board DTB. The armstub stays at the root
   under its Malum-specific name, selected only by `tryboot.txt`.

   ```bash
   sudo mkdir -p /boot/firmware/malum
   sudo cp /boot/firmware/bcm2712*rpi-5-b.dtb /boot/firmware/malum/
   sudo cp build/work/malum-24mhz.bin build/work/malum-24mhz-notices.txt /boot/firmware/
   sudo cp build/work/kernel_2712_macos27.img /boot/firmware/malum/kernel_2712.img
   sudo cp malum-xlate/tryboot.txt /boot/firmware/tryboot.txt
   ```

3. Boot it once: `sudo reboot '0 tryboot'`. Power-cycle to return to Raspberry Pi OS.

Without a root filesystem, a successful boot ends with XNU waiting for its root device.

To boot the restore ramdisk instead (single-user shell on the serial console), pack with
`--with-ramdisk --trustcache build/macos27-rootfs/<ramdisk>.dmg.trustcache` (the path `extract_ipsw.py --ramdisk`
prints), copy `build/work/ramdisk_gpt.raw` to `/boot/firmware/malum/`, and add this line to `/boot/firmware/tryboot.txt`
so the firmware loads it where the packed loader expects it:

```
initramfs ramdisk_gpt.raw 0x08000000
```

If the ramdisk doesn't mount, add `--el2-ramdisk-check`: the EL2 stub then checks the APFS superblock's
Fletcher-64 at the firmware's load address and after its copy, and prints where they first differ.

## Full macOS on the NVMe SSD

To write an SD card, USB drive or NVMe drive from a Mac in one command, use `malum-install`
([docs/INSTALL.md](../docs/INSTALL.md)). It runs `build_nvme_image.py` with `--boot-dir`, so the drive
gets its own BOOT partition with `cmdline.txt` `root=PARTUUID=`, and it sets the xART role on the Mac.
The steps below build the image by hand.

On your Mac (needs Xcode's command line tools, `brew install lzfse` and Python's `cryptography` for `--decrypt`):

```bash
python3 malum-xlate/extract_ipsw.py /path/to/UniversalMac_27.2.1_26B131_Restore.ipsw --images --decrypt
sudo python3 malum-xlate/build_nvme_image.py --root-ssh-key ~/.ssh/id_ed25519.pub --ip 10.0.2.250/24 --hostname malum --timezone America/Chicago
gzip -1 -c build/work/malum-nvme.img | ssh PI 'gunzip -c | sudo dd of=/dev/nvme0n1 bs=4M conv=fsync status=progress'
scp build/work/apfs_grow build/work/apfs_grow_xart PI:ProjectMalum/build/work/
```

`build_nvme_image.py` writes `build/work/malum-nvme.img` (48 GB sparse): the OS image's APFS container with
Data, Preboot and VM volumes added, and the SystemOS and AppOS cryptexes in `Preboot/Cryptexes/{OS,App}`. It also:

- adds a 2 GiB iSC container (iSCPreboot, xART, Hardware); without one, `apfs_boot_util` aborts mount-phase-1
  and launchd panics. The two containers come up as `disk2` and `disk3` in either order from boot to boot,
  so the commands below select root by role with `--root-dev system` instead of by disk number.
- seeds Data from the System volume's Data template and volume-groups System and Data with `apfs_grow`
  (built from `apfs_grow.c`), because diskutil can't group the restore image's System volume. XNU then
  firmlinks `/private/var`, `/Users` etc. into Data.
- replaces `/usr/libexec/cc_fips_test` with `/usr/bin/true`: its integrity self-test fails because Malum
  rewrites PAC instructions in user code pages, and launchd panics on that.
- disables WindowServer and DumpPanic, which crash-loop until the GPU bundle is installed.
- disables background daemons and per-user agents (for uid 501, the first account) that keep the load
  average high and starve `malum_gpud`: `rapportd`, `searchpartyd`, `backupd`, `coreduetd`, `dasd`, `duetexpertd`,
  `parsecd`, `axassetsd`, `intelligenceflowd`, `intelligenceplatformd`, `imagent`, `promotedcontentd` and
  `adprivacyd`. It also disables `mobileactivationd`, which aborts on every launch without a SEP (no OS
  identity certificate) and leaves a crash report each time. Re-enable one
  with `launchctl enable system/<label>` or `launchctl enable gui/501/<label>`; the labels are
  `IDLE_DAEMONS` and `IDLE_AGENTS` in `build_nvme_image.py`.
- disables `WallpaperAgent` (uid 501), leaving WindowServer's plain background: its wallpaper extensions
  time out without a user keybag, so any wallpaper choice falls back to the 8 MB Golden Gate still.
- with `--root-ssh-key`, enables sshd with that key for root and `UsePAM no` (sshd drops the connection in
  PAM's account stage here).
- adds a LaunchDaemon (`local.malum.netsetup`) that runs `networksetup -detectnewhardware` at boot, which
  creates the Ethernet service so en0 gets a DHCP lease, enables `timed` NTP sync (`--ntp-server`, default
  `time.apple.com`; opt out with `--no-ntp`), with `--hostname` sets the computer, Bonjour (`.local`), and
  host names (otherwise macOS calls itself `Apple-Virtual-Machine-1`), and with `--timezone` sets the time
  zone (otherwise Pacific).
- with `--ip`, adds a LaunchDaemon (`local.malum.en0`) that also sets that static address on en0, so SSH
  has a fixed address alongside the DHCP one.
- builds and installs `apfs_grow` and `apfs_grow_xart` (the second claims `com.apple.private.apfs.xart`) to
  `/usr/libexec`. `newfs_apfs` can't create the xART volume with its role (role 256 needs that entitlement),
  so the volume is created role-less. After detaching the image, the build sets the role by editing the
  xART volume superblock in the image file (`apfs_xart.py`, from Pectin), then checks both containers
  with `diskutil verifyVolume`.
- with `--boot-dir DIR`, formats the EFI partition as FAT32 `BOOT`, copies the files from `DIR` and
  writes `cmdline.txt` with `root=PARTUUID=` of the APFS partition. The kext uses that line to find
  root unless the kernel was packed with `--root-dev system`.
- with `--account PLIST`, `--kcpassword FILE` and `--user-ssh-key KEY`, adds a pre-made administrator
  (`malum_install.py` writes these files; see `macos_account.py`).

Install the matching firmware and tryboot files as described above before the first NVMe boot.
When the build prints `no single-user pass needed`, skip the rest of this section. With
`--no-xart-role`, or if the build reports that System and Data are not grouped, the first boot is a
single-user pass. On the Pi, pack with `-s` and both tools' CDHashes:

```bash
python3 malum-xlate/malum_pack.py --trustcaches "$(ls build/macos27-rootfs/*.trustcache | paste -sd, -)" \
  --extra-bins build/work/apfs_grow,build/work/apfs_grow_xart --root-dev system \
  --extra-args "ravyn_pi5=1 pi5_pcie_gen=3 -s"
sudo cp build/work/kernel_2712_macos27.img /boot/firmware/malum/kernel_2712.img
sudo reboot '0 tryboot'
```

At the single-user `root#` prompt, check `mount` for which of `disk2`/`disk3` is the iSC container, set the xART role (and group System+Data if the build said it couldn't),
then reboot. `mount-phase-1`'s abort is non-fatal in single-user, so this pass reaches the prompt:

```bash
/usr/libexec/apfs_grow_xart setrole disk2s1 1 256
# only if build_nvme_image.py reported System and Data are NOT volume-grouped:
/usr/libexec/apfs_grow vgadd disk3s1 0 1
reboot
```

Then repack without `-s` and boot; `ssh root@10.0.2.250` comes up on its own:

```bash
python3 malum-xlate/malum_pack.py --trustcaches "$(ls build/macos27-rootfs/*.trustcache | paste -sd, -)" \
  --extra-bins build/work/apfs_grow,build/work/apfs_grow_xart --root-dev system \
  --extra-args "ravyn_pi5=1 pi5_pcie_gen=3"
sudo cp build/work/kernel_2712_macos27.img /boot/firmware/malum/kernel_2712.img
sudo reboot '0 tryboot'
```


## Architectural Guarantees

- **Pure EL1 execution:** `HCR_EL2.VM = 0` — macOS owns the MMU, page tables, exceptions, and physical RAM directly at native Cortex-A76 clock speed.
- **Native PSCI shutdown and restart:** `inject_el1_shim.py` patches XNU's `halt_all_cpus(reboot)` (in both fresh and `--reinject` modes) to issue `HVC #0` with PSCI `SYSTEM_OFF` (`0x84000008`) or `SYSTEM_RESET` (`0x84000009`), and `malum_el2.c` flushes the PL011 UART before forwarding the call to Pi 5 firmware via `SMC #0`.
- **No Apple binaries distributed:** All scripts operate on a legally obtained macOS 27.2.1 IPSW / `vma2` kernelcache supplied by the user.
- **Clean-room KPI resolution:** Works hand-in-hand with [`malum-kext`](../malum-kext/) so every kernel hook is resolved dynamically from the target kernelcache symbol/Mach-O layout.
