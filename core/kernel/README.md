# malum-xlate

Rewrites a stock Apple silicon (`arm64e`, `vma2`) macOS 27.2.1 XNU kernelcache ahead of time so it runs
bare-metal at EL1 on the Pi 5's Cortex-A76 cores (ARMv8.2-A, `BCM2712`). Stage-2 translation stays off
(`HCR_EL2.VM = 0`).

## Files

`malum-xlate` is in two folders: this one, and `boards/raspberry-pi-5/boot/` for what only the Pi 5 needs. No
file name is used twice. The installer's scripts are in `core/installer/` and `boards/raspberry-pi-5/installer/`.

| File | What it does |
|---|---|
| `malum_xlate.py` | The translator. Neutralizes Apple's PAC, APRR, SPRR, GXF and AIC instructions and maps the `vma2` kernel's assumptions onto plain ARMv8.2-A EL1. |
| `malum_el1_shim.c` | EL1/EL2 boot trampoline. Builds Apple's `boot_args`, hands over the BCM2712 GIC-400, PL011 UART and generic timer, and stages TrustCache v2. |
| `inject_el1_shim.py` | Injects the EL1 shim and platform patches into the translated kernelcache. |
| `malum_el2.S` / `malum_el2.c` | Small EL2 stub that drops to EL1 with `HCR_EL2.VM = 0`. |
| `tlb_pages.h` | Four words the EL2 stub changes in the kernel, so range TLB flushes go page by page on the Cortex-A76 (`malum_tlb_pages=0` turns it off). |
| `malum_pack.py` | Packs the Apple DeviceTree, TrustCache and translated `vma2` Mach-O into the Pi 5 kernel image. Needs the matching 24 MHz armstub at boot. |
| `build_armstub.py` | Builds the Pi 5 EL3 firmware and its notices from pinned TF-A sources. |
| `insncheck/` | Guest-side check that instructions the EL1 shim emulates or rewrites give the same results as real Apple hardware (below). |
| `malum_audit.py` | Checks that no untranslated Apple-only encodings are left, branch fixups are valid and the TrustCache is sorted. |
| `extract_ipsw.py` | Pulls the `vma2` kernelcache, DeviceTree and TrustCaches (and optionally the OS/Cryptex images) out of a local IPSW into the `build/` paths the other tools read by default. |
| `appledt.py` / `nvram.py` | Apple flattened DeviceTree reader/writer and an empty CHRP NVRAM bank builder, both used by `malum_pack.py`. `python3 core/kernel/appledt.py DT.bin` dumps a DeviceTree. |
| `build_nvme_image.py` / `gpt.py` | Builds the NVMe disk image on a Mac (below). `gpt.py` appends the iSC partition to its GPT. |
| `tryboot.txt` | Bootloader config read instead of `config.txt` for one `tryboot` reboot. Boots `malum/kernel_2712.img`. |
| `config.pi5.txt` | Pi 5 EEPROM/firmware config (`arm_64bit=1`, PCIe Gen 3, UART, VideoCore HDMI). |

## Building the shared shim with fewer CPU features

For the little-endian 26B131 vma2 ABI, keep the 16 KiB guest page layout and compile
`malum_el1_shim.c`, `lse2_ops.S` and `fcma_fp.S` with the same feature definitions.
The baseline test uses `-march=armv8-a -mno-outline-atomics` and all three definitions below.
The normal build sets none of them.

- `MALUM_NO_LSE` uses exclusive accesses for code rewrites and user CAS. Losing a reservation
  declines the rewrite or returns to EL0 for retry. A pair mismatch writes the observed pair back
  conditionally to validate both halves. This requires writable memory even on mismatch. The existing
  read-only pair path still cannot guarantee a single atomic snapshot.
- `MALUM_NO_PAN` is only for a CPU without privileged access never. User accesses still use the
  user's mapping and the same fault recovery table. There is no hardware PAN protection on that CPU.
- `MALUM_NO_FP16` reports half-precision FCADD and FCMLA as unhandled before changing registers,
  flags or PC. Single and double precision remain available.

Separately, `translate_buffer(..., no_rcpc=True)` replaces kernel LDAPR loads with the corresponding
LDAR forms. They preserve the address, width, destination and NZCV, with stronger acquire ordering.
Normal LDAR alignment and access faults apply. See Arm DDI 0602, LDAPR, LDAR, LDAXP and STLXP.
These switches do not emulate arbitrary guest LSE instructions or change guest PAN or UAO reads.

Run `python3 -m unittest discover -s tests -p 'test_armv8_shim.py'` with clang, ld.lld and
qemu-system-aarch64, and repeat with `test_xlate.py` for the opcode tests.

## Preparing the kernelcache from a local IPSW

Requires Python 3.10+. Run from the repository root.

1. Extract the `vma2` inputs (macOS, or Linux with `liblzfse1` installed):

   ```bash
   python3 core/kernel/extract_ipsw.py /path/to/UniversalMac_27.2.1_26B131_Restore.ipsw
   ```

   This writes `build/downloads/macos27-27.2.1-26B131/` (kernelcache Mach-O, `DeviceTree.vma2macosap.bin`),
   `build/macos27-rootfs/*.trustcache` and `build/work/vma2_raw.img`, and refuses a kernelcache whose
   `__TEXT_EXEC` does not match `malum_xlate.py`. Add `--ramdisk` to also write the restore ramdisk as
   `build/work/ramdisk_gpt.raw` (GPT + APFS), `--images` for the OS/Cryptex/ramdisk images (~20 GB)
   and `--decrypt` to decrypt the `.aea` ones (needs network and `liblzfse`; `brew install lzfse` on macOS).

2. Translate and inject the EL1 shim (needs `aarch64-linux-gnu-gcc`, `-objdump`, `-nm` and `-objcopy`;
   on Raspberry Pi OS: `sudo apt install gcc binutils`):

   ```bash
   python3 core/kernel/malum_xlate.py        # build/work/vma2_raw.img -> vma2_arm64.img
   python3 core/kernel/inject_el1_shim.py    # vma2_arm64.img -> vma2_arm64_e.img
   ```

   Pass `--csr-config <mask|preset|flags>` (default `0x1ff7`, presets `baseline`/`minimal`/`strict`) to
   override `csr_active_config` on fresh injection or `--reinject` (see `docs/SIP-MINIMAL.md`).

3. Build and inject the Pi 5 driver suite (needs `clang`, `ld.lld` and `llvm-objcopy`;
   on Raspberry Pi OS: `sudo apt install clang lld llvm`):

   ```bash
   python3 core/kext/build_malum_kext.py    # rewrites vma2_arm64_e.img in place
   ```

4. For the graphics desktop, build [MalumV3DMetal](../../drivers/v3d71/metal/README.md) on
   an Apple silicon Mac from the same commit. Make the signed bundle available
   to the packer and stage it intact in the target System volume's
   `/System/Library/Extensions/` (Safari can't load it from
   `/Library/GPUBundles/`). Pack `build/work/kernel_2712_macos27.img` with both
   slices of the executable in the trust cache.

   ```bash
   binary=build/malum-metal/MalumV3DMetal.bundle/Contents/MacOS/MalumV3DMetal
   python3 boards/raspberry-pi-5/boot/malum_pack.py --trustcaches "$(ls build/macos27-rootfs/*.trustcache | paste -sd, -)" \
     --extra-bins "$binary"
   ```

   Verify both printed CDHashes match the Metal build. The single-module
   `--trustcache` path does not process `--extra-bins`. For the NVMe examples
   below, append `,"$binary"` to the existing list when using this plug-in.

5. Build the matching [24 MHz firmware](#pi-5-system-counter) before booting.

## Pi 5 system counter

Some macOS deadline calculations assume a 24 MHz timebase. Stock Pi 5 firmware runs the counter at 54 MHz, so
we build our own EL3 firmware (armstub) that runs it at 24 MHz. It's experimental and targets macOS 27.2.1
(26B131), little-endian ARM64 with 16 KiB XNU pages. CPU, GPU and HDMI clock settings don't depend on it.

On Linux you need Python 3.10+, GNU tar, patch, Make, GCC and binutils with the `aarch64-linux-gnu-` prefix.
Tested with GCC 14.2 and Make 4.4.1. The builder checks the SHA-256 of the TF-A v2.16.0 archive before
extracting it.

```bash
mkdir -p build/downloads
curl -fL https://codeload.github.com/ARM-software/arm-trusted-firmware/tar.gz/87cc230066271910096e025cf07376dba6c361d8 \
  -o build/downloads/tf-a-2.16.0.tar.gz
python3 boards/raspberry-pi-5/boot/build_armstub.py build/downloads/tf-a-2.16.0.tar.gz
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

TF-A runs at EL3 before the kernel. It sets the local prescaler to `round(2^31 × 24 / 54)` and measures counter
ticks against the separate 1 MHz system timer over 10 ms. Boot stops on an error of 0.5% or more, a stalled
timer or too long a sampling delay. PSCI sets `CNTFRQ_EL0` on each core. EL2 checks the rate before entering
XNU, which gets a 32-bit root frequency and two 64-bit timer properties per CPU. Stock 54 MHz firmware stops at
this check.

To test on a board, pack with `--console debug` and capture J14 at 115200 8N1. Look for
`Malum: verified counter 24000000 Hz` and `CNTFRQ=0x00000000016e3600`. Check that all four cores start, and
time a sleep against an external clock. Host tests can't tell you the physical rate, how responsive the desktop
is, or whether it boots.

## Interrupts

XNU runs at EL1 and takes GIC-400 interrupts directly. Before each core enters XNU, `malum_el2.c` makes a timer
interrupt (PPI 27), an SGI and, on CPU0, an SPI pending and checks that the core sees them. The result is on the
UART, once per core:

```
[EL2 IRQ] cpu=0 ppi=1 sgi=1 spi=1 -> native
```

A core that fails goes to the relay instead: EL2 traps its WFI, polls the GIC for up to 2 ms and raises a virtual
interrupt when something is pending that the core can't see. The check only covers the moment it runs. If something
silences the interrupt line later, as the vma2 IOSurface mapper did about 1.4 s into the boot until
`malum_pack.py` dropped its node, nothing switches over. Use the relay for such a boot:

- Add `malum_native_irq=0` to `cmdline.txt` on the boot partition. Stage-1 then changes the packed
  `malum_native_irq=1`, so the same image can boot either way.
- Or pack the image with `--extra-args "... malum_native_irq=0"`.

With the relay, a core never sleeps for more than 2 ms, so it also hides a wakeup that software forgot to send. With
native interrupts that core sleeps until its next interrupt. `malum_hb=1` publishes the counters of both modes as
`MalumInterrupts` on `MalumPi5Status`; `tests/pi/irqbench.c` compares them. `tests/test_el2_irq.py` runs both modes
and the fallback under QEMU.

The check and the native mode follow Pectin (ef7a2d3, 039e2a3, d31ba9e, adf68d7) by Cosmo.

## Instructions of the M1 in other programs

Compilers for macOS take the processor for an M1 and use `LDAPUR`, `LDAPURS` and `STLUR` (FEAT_LRCPC2) for atomic members of a class, and `EOR3` and
`BCAX` (FEAT_SHA3) for two exclusive-ors in a row. No single instruction of the A76 does the same, so they stay emulated. `flagm_fast.S` does that
in the exception vector, 4 to 6 times as fast as through XNU, with the same steps as the C shim: `AT S1E0R` or `S1E0W` at the user's address, then `LDAR` or
`STLR` at the page's direct-map address. What is unaligned, unmapped, not allowed or not write-back memory still goes to the C shim. `tests/test_flagm_fast.py` compares both in
QEMU, and `insncheck/rcpc2_faults.c` tries the faults on the machine and measures.

## Loads with pointer authentication

`LDRAA` and `LDRAB` do not belong to the substitutions that the shim makes in a whole page at once: their pattern has only 8 fixed bits, and
data between the code could match. So each one is replaced when it traps for the first time (`ldraa_site_rewrite()`), by the `LDR` or `LDUR` that
does the same without the authentication (`ldraa_plain()`). A program can jump to data as well, so only those in the shared
cache are replaced that follow the `LDR` of their base register (`ldraa_in_library()`). The others, and offsets that do not
fit, stay emulated on every execution. libc++abi's `dynamic_cast` runs two to four of them for each class it looks at; before this they made more than a fifth of the
time of SuperTuxKart with OpenGL.

## Preserving the userspace corecrypto self-test on 26B131

With the original `cc_fips_test` on an SD install, rewriting instructions in `libcorecrypto.dylib` changes
bytes that its startup HMAC covers. The Pi 5 reported `fipspost_post_integrity: -74` and panicked after the
process exited. The EL1 shim, still experimental, now emulates Tier 1 substitutions on the 36 aligned 16 KiB
pages that overlap `__TEXT,__text`, including faults outside that section on the first or last page. Other
writable pages still go through the existing rewrite path.

On the little-endian vma2 build we sample 64 bytes at page offset `0x3000`, inside the checked section, on every
page. A matching FNV-1a fingerprint only stops us writing to the page. It grants no permissions and can't
validate the code. A collision can cause extra traps, and a changed sample can miss protection. Revalidate the
page layout and samples before supporting a new cache. This exception should go once translation can keep the
original bytes for all executable mappings.

The veto is only needed when that test runs. In 26B131's libcorecrypto, `fipspost_post` returns success before
running any test when `fips_mode` has bit `0x4` set, and skips `fipspost_post_integrity` when it has bit `0x40`
set; `cc_fips_test` passes the boot-arg straight through. With either bit the kext (`malum_pacrw`, default `1`,
in `core/kext/trap_census.hpp`) sets a flag in the word the shim reads, and the shim rewrites corecrypto's pages
like any other. The integration boot-args carry `fips_mode=4`. That also means no userspace self-test runs on
those boots: the flag follows from the boot-arg and doesn't weaken anything further. `malum_pacrw=0` keeps the
pages pristine regardless; `malum_pacrw=2` rewrites them even without `fips_mode`, for installs whose
`cc_fips_test` has been replaced; with the original one and no `fips_mode`, `2` brings back the `-74` panic.

Repeated traps can slow down crypto work. The shim uses Malum's existing substitutions, such as unauthenticated
branches, ignored DIT writes and ISB for SB. It preserves flags, reads branch targets before changing LR, and
writes zero for decoded MOV-from-XZR substitutions. On the emulation path, unsupported counter reads go to XNU's
illegal-instruction handler. None of this touches the separate kernel integrity bypass in `malum_xlate.py` or
the NVMe installer's replacement of `cc_fips_test`. It doesn't give you FIPS certification.

The build uses checked-in fingerprints. To regenerate them, you need the arm64e `.01` subcache from the 26B131
OS cryptex. The generator checks the SHA-256 of the whole page span before it writes anything.

```bash
export MALUM_DYLD_01=/path/to/dyld_shared_cache_arm64e.01
python3 core/kernel/corecrypto_pages.py "$MALUM_DYLD_01" | cmp - core/kernel/corecrypto_pages.h
python3 tests/test_el0_translate.py -v
```

Without that file the host test uses synthetic pages. Given the real subcache it also compares every byte,
checks the stored HMAC and reproduces the mismatch the old exhaustive page scan caused.

Tested on one 8 GB Pi 5, original userspace test, same 26B131 SD install. At `154584f` the J14 log showed 22
passes, an integrity failure and a panic. With the kernel from `27ec006` all 23 tests passed, including
`fipspost_post_integrity`. The test returned true and launchd reported `Early boot complete`. It only proves the
startup check passed on that boot.

## Booting in QEMU

After steps 1 and 2 above (extract with `--ramdisk`, translate, inject the EL1 shim; no kext build is needed),
boot the translated kernel and the APFS restore ramdisk on QEMU virt (`-cpu cortex-a76`, EL2, GICv3):

```bash
python3 boards/raspberry-pi-5/boot/boot_vma2_qemu.py                  # serial log in build/work/qemu_boot.log
python3 boards/raspberry-pi-5/boot/boot_vma2_qemu.py --interactive    # serial console on this terminal; Ctrl-A X quits
```

It reaches the single-user shell (`localhost:/ root#`) with four CPUs and Apple's `AppleARMGICv3`. The
memory layout, TrustCache container and ramdisk properties are `malum_pack.py`'s; only the peripherals
(PL011, PL031, GICv3, 62.5 MHz timer) are QEMU's. Needs `qemu-system-aarch64` (tested with QEMU 10.0).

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
   sudo cp boards/raspberry-pi-5/config/tryboot.txt /boot/firmware/tryboot.txt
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
([docs/INSTALL.md](../../docs/INSTALL.md)). It runs `build_nvme_image.py` with `--boot-dir`, so the drive
gets its own BOOT partition with `cmdline.txt` `root=PARTUUID=`, and it sets the xART role on the Mac.
The steps below build the image by hand.

On your Mac (needs Xcode's command line tools, `brew install lzfse` and Python's `cryptography` for `--decrypt`):

```bash
python3 core/kernel/extract_ipsw.py /path/to/UniversalMac_27.2.1_26B131_Restore.ipsw --images --decrypt
sudo python3 boards/raspberry-pi-5/installer/build_nvme_image.py --root-ssh-key ~/.ssh/id_ed25519.pub --ip 10.0.2.250/24 --hostname malum --timezone America/Chicago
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
  average high and slow the desktop: `rapportd`, `searchpartyd`, `backupd`, `coreduetd`, `dasd`, `duetexpertd`,
  `parsecd`, `axassetsd`, `intelligenceflowd`, `intelligenceplatformd`, `imagent`, `promotedcontentd` and
  `adprivacyd`. It also disables `peakpowermanagerd` and `iomfb_fdr_loader`, which exit with an error
  because the Pi has no battery and no built-in panel, and `lskdd` (FairPlay streaming keys), which exits and
  restarts every 10 seconds ([details](../../docs/DAEMON-DIET.md#lskdd-and-protected-video)). It disables `fairplayd` too,
  which Music would otherwise wait for forever ([details](../../docs/DAEMON-DIET.md#fairplayd-and-music)). `mobileactivationd`
  isn't on the list: launchd ignores a disable for it, and it runs as long as the kext's NVRAM controller is on
  ([why](../../docs/DAEMON-DIET.md#labels-launchd-wont-disable)). Re-enable one with
  `launchctl enable system/<label>` or `launchctl enable gui/501/<label>`; the labels are `IDLE_DAEMONS` and `IDLE_AGENTS` in `build_nvme_image.py`.
- leaves `WallpaperAgent` on: without it the desktop is black and no picture can be set
  ([#109](https://github.com/Cam396/ProjectMalum/issues/109)).
- turns off automatic download and install of macOS updates and Rapid Security Responses, and their badge on
  System Settings (`SOFTWARE_UPDATE`): they replace the kernel and cryptexes Malum boots with. Security fixes to
  macOS itself therefore don't arrive on their own; they come with a new Malum image. XProtect and Gatekeeper
  data updates stay on. macOS can still notify you about an update; don't install it.
- with `--disable-coreauth`, also disables CoreAuthentication (`coreauthd`, 88% CPU on a Pi 5 desktop in
  Sven Guenther's measurement). The desktop can then no longer ask for an administrator password; `sudo`
  and SSH still work.
- with `--root-ssh-key`, enables sshd with that key for root and `UsePAM no` (sshd drops the connection in
  PAM's account stage here).
- adds a LaunchDaemon (`local.malum.netsetup`) that runs `networksetup -detectnewhardware` at boot, which
  creates the Ethernet service so en0 gets a DHCP lease, enables `timed` NTP sync (`--ntp-server`, default
  `time.apple.com`; opt out with `--no-ntp`), sets the computer, Bonjour (`.local`), and host names
  (`--hostname`, default `malum`; macOS would call itself `Apple-Virtual-Machine-1`), and with `--timezone`
  sets the time zone (otherwise Pacific).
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
  (`malum_install.py` writes these files; see `macos_account.py`). The account also gets a still-image
  wallpaper choice instead of the default Aerial video, and disabled overrides for `AppSSODaemon` and
  its `ScreenTimeAgent`, which crash-loop without a SEP.

Install the matching firmware and tryboot files as described above before the first NVMe boot.
When the build prints `no single-user pass needed`, skip the rest of this section. With
`--no-xart-role`, or if the build reports that System and Data are not grouped, the first boot is a
single-user pass. On the Pi, pack with `-s` and both tools' CDHashes:

```bash
python3 boards/raspberry-pi-5/boot/malum_pack.py --trustcaches "$(ls build/macos27-rootfs/*.trustcache | paste -sd, -)" \
  --extra-bins build/work/apfs_grow,build/work/apfs_grow_xart --root-dev system \
  --extra-args "malum_pi5=1 pi5_pcie_gen=3 -s"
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
python3 boards/raspberry-pi-5/boot/malum_pack.py --trustcaches "$(ls build/macos27-rootfs/*.trustcache | paste -sd, -)" \
  --extra-bins build/work/apfs_grow,build/work/apfs_grow_xart --root-dev system \
  --extra-args "malum_pi5=1 pi5_pcie_gen=3"
sudo cp build/work/kernel_2712_macos27.img /boot/firmware/malum/kernel_2712.img
sudo reboot '0 tryboot'
```

## Checking emulated instructions against real hardware

`insncheck/` runs ARMv8.3+ instructions that Apple's compilers emit and a Cortex-A76 lacks (FJCVTZS, LDAPUR/STLUR, EOR3/BCAX/RAX1/XAR, FRINT32/64, FCMLA/FCADD, FMLAL/FMLSL, LDRAA/LDRAB and others, plus a few natively supported controls) on random register and memory contents, and records every register, NZCV, FPSR, the touched memory and any signal. The inputs are a fixed pseudo-random sequence, so the same binary run on an Apple Silicon Mac and on the system under test must produce identical files.

```bash
# On an Apple Silicon Mac (reference). The binary is plain arm64, so it also runs on the target.
python3 core/kernel/insncheck/gen_stubs.py > build/work/insncheck_stubs.s
clang -arch arm64 -O1 core/kernel/insncheck/insncheck.c core/kernel/insncheck/run.s \
  build/work/insncheck_stubs.s -o build/work/insncheck
build/work/insncheck build/work/insncheck_mac.out

# Copy build/work/insncheck to the system under test, run it there, copy the result back, then:
python3 core/kernel/insncheck/compare.py build/work/insncheck_mac.out build/work/insncheck_test.out
```

`compare.py` lists the instruction kinds that match in every case and, for each that does not, how many cases differ and whether the difference is a signal, FPSR only, or register/memory values. Each result file is about 200 MB at the default 200 cases per stub; pass a smaller count as the second argument to `insncheck` for a quick run.

Some differences are expected and are not emulation bugs:

- **LDRAA/LDRAB:** the test's base register is not a signed pointer, so real hardware fails the authentication and faults, while a translation that drops the authentication performs the load.
- **XPACI/XPACD:** real hardware clears the PAC field; a core without pointer authentication leaves the value alone.
- **Instructions nothing handles** (SIGILL on the system under test): a gap rather than a wrong result. Whether it matters depends on whether shipped code uses the instruction.

Anything reported as `values` for an instruction the shim emulates is a wrong result delivered to the application.

insncheck runs with the default FPCR. `insncheck/fpcheck.c` goes further for FEAT_FRINTTS and FEAT_JSCVT: on the Mac it runs every FRINT32/64 Z/X form (scalar and vector) and FJCVTZS natively and through the shim's emulation code (`el0_translate.h`) for every FPCR.RMode with FZ off and on, and compares Vd or Wd, NZCV and FPSR. An M1 sets NZCV.Z for FJCVTZS of a positive subnormal with FZ; Arm's pseudocode, an M4 and an M5 Max don't, and neither does the shim, so on an M1 `fpcheck` lists that case as a known difference and still passes. `insncheck/fcmacheck.c` does the same for every form of FCMLA, FCADD, FMLAL and FMLSL (`fcma_emulate.h`, `fcma_fp.S`), with FZ16 and DN as well. `insncheck/trapbench.c` times a trapped FRINT32Z or FJCVTZS on the system under test, from a normal text page and from a MAP_JIT page, against a native control, to compare shim builds.

```bash
# On an Apple Silicon Mac:
clang -O2 -I core/kernel core/kernel/insncheck/fpcheck.c core/kernel/insncheck/fprun.s -o build/work/fpcheck
build/work/fpcheck            # prints PASS, or the first mismatches and a count per form
clang -O2 -DMALUM_FP_AT_EL0 -I core/kernel core/kernel/insncheck/fcmacheck.c core/kernel/fcma_fp.S -o build/work/fcmacheck
build/work/fcmacheck          # the same
clang -O2 core/kernel/insncheck/trapbench.c core/kernel/insncheck/tbrun.s -o build/work/trapbench
# Copy build/work/trapbench to the system under test and run it there with the trap census off.
```

## Notes

- With `HCR_EL2.VM = 0`, macOS owns the MMU, page tables, exceptions and physical RAM directly, at the
  Cortex-A76's full clock speed.
- Shutdown and restart go through PSCI. `inject_el1_shim.py` patches XNU's `halt_all_cpus(reboot)` (in fresh and
  `--reinject` modes) to issue `HVC #0` with PSCI `SYSTEM_OFF` (`0x84000008`) or `SYSTEM_RESET` (`0x84000009`).
  `malum_el2.c` flushes the PL011 UART, then forwards the call to the Pi 5 firmware with `SMC #0`.
- No Apple binaries are distributed. Every script works on a legally obtained macOS 27.2.1 IPSW / `vma2`
  kernelcache that you supply.
- Together with [`malum-kext`](../../drivers/README.md), every kernel hook is resolved from the target kernelcache's
  symbols and Mach-O layout.
