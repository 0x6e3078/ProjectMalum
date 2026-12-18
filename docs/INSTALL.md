# Installing Malum

`malum-install` builds a macOS 27.2.1 (26B131) disk for a Raspberry Pi 5 on an Apple silicon Mac.
It writes the result to an image file or to an SD card, USB drive or NVMe drive in a USB enclosure.

The installer follows Pectin's guided installer (github.com/Cosmo/pectin) and is used with its
author's permission.

This is an experimental port. Use a spare drive and a Pi with nothing on it you need. Read the
[security notes](../README.md#security-posture-read-before-using-this-for-anything-real) first.

## What you need

- An Apple silicon Mac with the Xcode command line tools (`xcode-select --install`). The installer
  uses the system `/usr/bin/python3`, `aea`, `openssl`, `curl`, `hdiutil`, `diskutil`, `newfs_msdos`
  and `clang`, and stops if one is missing. Nothing from Homebrew or pip is needed. It has been run on
  macOS 27.4 beta only.
- About 80 GB free on the Mac: 25.6 GB for the IPSW, 17 GB for the decrypted images and up to 30 GB
  for the built disk.
- Network access. Apple's key server provides the image keys even if you already have the IPSW.
- A Mac administrator password for `sudo`. The build mounts and edits disk images as root.
- A kernel and armstub built on Linux (next section). They can't be built on the Mac.
- A drive of at least 32 GB with 512-byte sectors, for a drive install.

## 1. Build the kernel and armstub on Linux

The kernel translator, the driver suite and the armstub need an `aarch64-linux-gnu` toolchain, so
they are built on Linux (a Raspberry Pi running Raspberry Pi OS works). Follow
[malum-xlate/README.md](../malum-xlate/README.md#preparing-the-kernelcache-from-a-local-ipsw), steps
1 to 3 and 5. Then pack the kernel without `--root-dev` and without `-s`:

```bash
python3 malum-xlate/malum_pack.py --trustcaches "$(ls build/macos27-rootfs/*.trustcache | paste -sd, -)" \
  --extra-args "ravyn_pi5=1"
```

Add `pi5_pcie_gen=3` to `--extra-args` for an NVMe drive. For the graphics desktop, add the Metal
plug-in to the trust cache as described in step 4 there, and pass the bundle to the installer with
`--metal-bundle`.

The kernel finds its root volume from `root=PARTUUID=` in `cmdline.txt` on the BOOT partition. A
kernel packed with `--root-dev system` ignores that line and picks the first System volume it sees.
The installer warns about this.

Copy these files from the Linux machine to the Mac's checkout, into `build/work/`:

- `kernel_2712_macos27.img`
- `malum-24mhz.bin`
- `malum-24mhz-notices.txt`

Build them from the same commit as the Mac checkout. The installer refuses an armstub whose notices
file differs from the checkout's.

## 2. Run the installer

From the repository root on the Mac:

```bash
./malum-install --list-drives
./malum-install --disk disk4 --account cam --ssh-key ~/.ssh/id_ed25519.pub --hostname malum
```

To build an image file instead of writing a drive:

```bash
./malum-install --out ~/malum.img --size 64g
```

Without `--out` or `--disk`, the installer asks where to write. Add `--dry-run` to any command to
print each step and every disk it would touch without changing anything.

The installer then does this:

1. Downloads the 26B131 IPSW into the cache (`build/install` by default; change it with `--cache`)
   and checks its SHA-256 and its BuildManifest. An interrupted download resumes. To use an IPSW you
   already have, pass `--ipsw PATH`.
2. Decrypts the OS, SystemOS and AppOS images with `/usr/bin/aea` and checks each against a pinned
   SHA-256.
3. Fetches the five Pi 5 device trees from raspberrypi/firmware at a pinned commit and checks
   their SHA-256.
4. Stages BOOT: the kernel as `kernel_2712.img`, the armstub and its notices, `config.txt` from
   `config/pi5-usb.txt` (change it with `--config`) and the device trees.
5. Builds the disk image with `sudo` and `malum-xlate/build_nvme_image.py`. This sets the xART
   volume role and the System+Data volume group on the Mac, so the Pi needs no single-user pass.
   It formats the first partition as FAT32 `BOOT`, copies the staged files and writes `cmdline.txt`
   with `root=PARTUUID=` set to the new APFS partition.
6. For a drive, asks you to type `ERASE diskN`, writes the image, reads it back and ejects the drive.
7. Writes a receipt to `<cache>/receipts/` and to `BOOT/malum-install.json`.

Every completed download and decrypted image is recorded in a `.verified` file next to it. Running
the same command again skips finished steps and starts the image build over.

## Accounts and SSH

`--account NAME` creates an administrator (uid 501) and skips Setup Assistant. The installer asks
for the password twice and never prints it. For scripts, `--password-file PATH` reads the first line
of a file. The password is never stored in the receipt or the logs. The Mac stages a salted hash in
a private directory under the cache and removes it when the build ends.

`--auto-login` signs the account in at startup. This stores a recoverable copy of the password on
the drive (`/etc/kcpassword`), so anyone with the drive can sign in. Leave it off unless the Pi is
yours alone. It only matters with the graphics desktop.

`--ssh-key PATH` adds an OpenSSH public key for the account and turns on Remote Login. `--root-ssh-key
PATH` does the same for root. Without either, SSH stays off.

`--hostname`, `--timezone`, `--ip`, `--ntp-server` and `--no-ntp` are passed to
`build_nvme_image.py`. See [malum-xlate/README.md](../malum-xlate/README.md#full-macos-on-the-nvme-ssd)
for what they do and for the other changes the build makes to the system.

## Which drives can be written

`--list-drives` shows the drives the installer accepts and why it refuses the others. It accepts a
whole disk only when all of these hold:

- it is a physical disk, not a disk image or APFS container
- it is external, or it is the Mac's built-in SD card reader
- it is writable, uses 512-byte sectors and holds at least 32 GB
- it does not hold the running macOS, the cache or the IPSW

Before erasing, the installer shows the model, size and current partitions and waits for you to
type `ERASE diskN`. For scripts, pass `--confirm "ERASE diskN"`. It checks that the disk is still the
same one before and after unmounting it and again after opening it. It writes only the parts of the
image that hold data, plus both partition tables and the APFS metadata areas. It writes the
primary partition table last, so an interrupted write leaves a drive that won't boot rather than one
that looks valid. `--skip-verify` skips the read-back. `--keep-image` keeps the built image in the
cache after writing.

## First boot

Put the drive in the Pi and power it on. The Pi 5 firmware loads `kernel_2712.img` from BOOT. If
more than one drive is connected, the
[boot order](https://www.raspberrypi.com/documentation/computers/raspberry-pi.html#BOOT_ORDER)
in the bootloader configuration decides which one starts. The installer does not change it.

For a serial console, connect a 3.3 V adapter at 115200 8N1. The UART is chosen when the kernel is
packed: `--console rp1` (default) uses GPIO14/15 on the 40-pin header, `--console debug` uses the
3-pin debug connector. The wiring is in
[malum-xlate/README.md](../malum-xlate/README.md#booting-from-raspberry-pi-os-with-tryboot). Changing
the console means repacking the kernel; `cmdline.txt` does not select it.

## Changing BOOT later

BOOT is a FAT32 partition. Mount it on a Mac or Linux machine to replace the kernel or edit
`config.txt`. Keep `root=PARTUUID=...` in `cmdline.txt` unchanged. `malum-install.json` records the
hashes of the files as they were written.

## When something fails

- `no kernel at ...`: build and copy the kernel (step 1), or pass `--kernel`.
- `... does not match this checkout's notices`: rebuild the armstub from the same commit as the
  checkout.
- `... is single-user`: the kernel was packed with `-s`. Repack without it.
- `the image build failed`: the build output above the message names the failing command. Delete
  the partial image file and run the same command again.
- `diskN can't be used: ...`: the reason is the rule from the list above that the drive fails.
- `diskN is now a different disk`: the drive was swapped or reconnected after you chose it. Nothing
  was written. Run the command again.
- A checksum mismatch on the IPSW or an image: delete that file and its `.verified` file from the
  cache and run again.

## Not covered

- Building the kernel or armstub on the Mac.
- Writing a drive from Linux. Build an image file with `--out` and write it with your own tools.
- Setup Assistant on the Pi. It has not been tried with this build. Use `--account` or
  `--root-ssh-key` so there is a way to sign in.
