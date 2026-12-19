# Installing Malum

`malum-install` puts macOS 27.2.1 (26B131) for a Raspberry Pi 5 on an image file or on a drive: an
SD card, a USB drive or an NVMe drive in a USB enclosure. An Apple silicon Mac builds the disk. Linux
writes a base image a Mac built, with its own boot files on it.

The installer follows Pectin's guided installer (github.com/Cosmo/pectin) and is used with its
author's permission.

This is an experimental port. Use a spare drive and a Pi with nothing on it you need. Read the
[security notes](../README.md#security) first.

## Quick start

On an Apple silicon Mac, from the repository root:

```bash
./malum-install doctor
./malum-install list-drives
./malum-install --disk disk4 --account cam --ssh-key ~/.ssh/id_ed25519.pub --hostname malum
```

On Linux, build a base image on a Mac first, then copy it and its `.json` manifest over:

```bash
# on the Mac
./malum-install --out ~/malum-base.img --size 29g --account cam --ssh-key ~/.ssh/id_ed25519.pub --hostname malum
gzip -1 -k ~/malum-base.img          # optional; the installer unpacks .gz and .xz

# on Linux
./malum-install doctor --base-image ~/malum-base.img.gz
./malum-install list-drives
./malum-install --base-image ~/malum-base.img.gz --disk sdb
```

`--base-image` also takes an `http://`, `https://` or `file://` URL. The manifest is looked up next
to it (`<image>.json`, without the `.gz`/`.xz`), or pass `--base-manifest`.

Add `--dry-run` to any command to see every step and every disk it would touch.

## What runs where

| Step | Apple silicon Mac | Linux |
|---|---|---|
| Download and check the IPSW, decrypt the images | yes | not needed |
| Build the APFS volumes: System, Data, Preboot, VM, the iSC container, xART role, System+Data group | yes | no |
| Account, SSH keys, host name, time zone, static IP, Metal bundle | yes | only what the base image has |
| Compose a drive image from a base: new GUIDs, iSC moved to the end, fresh BOOT | yes | yes |
| BOOT with this machine's kernel, armstub, `config.txt`, device trees and `cmdline.txt` | yes | yes |
| Write a drive and read it back | yes | yes |

### Why Linux needs a base image

Linux can fetch and decrypt the 26B131 images. `malum-xlate/fetch_macos27_rootfs.py` does it with the
`cryptography` package and liblzfse (the kernel build uses it), and the installer's own key unwrap
(standard library plus the `openssl` command) works on Linux too. On 2026-12-18 both unwrapped the
same keys for the OS and SystemOS images from Apple's CDN.

What Linux can't do is build the APFS side. The Mac build block-copies the sealed System volume,
grows the container, adds Data, Preboot and VM with their roles, seeds Data from the System
template with ownership kept, edits files on System, copies both cryptexes into Preboot, groups
System and Data with Apple's private APFS calls (`apfs_grow`) and runs `fsck_apfs` on the result.
None of that has a Linux equivalent we can use:

- apfsprogs `mkapfs` (0.2.1 on Arch) makes a new container with one volume. It has no roles, volume
  groups or resizing.
- The linux-apfs-rw kernel module calls its write support experimental, with "a real risk of data
  corruption", and mounts snapshots read-only. It's also a kernel module, which WSL2 can't load here.
- Pectin's `tools/prepare/apfs.py` patches only the xART role field in a volume superblock (Malum has
  it as `apfs_xart.py`). Everything else in Pectin's prepare tool runs `diskutil`, `hdiutil` and
  `apfs_grow` on a Mac. A Python APFS writer would need the B-trees, space manager and checkpoints,
  and we haven't tried.

Linux does the per-drive parts. A base image holds Apple's macOS and your account, so keep it on
your own machines.

### What composing does

`install_compose.py` turns a base image into an image for one drive:

- copies the APFS container to the same offset and moves the 2 GiB iSC container to the end of the
  drive. APFS addresses are relative to the container, so the bytes don't change;
- gives the disk and all three partitions new GUIDs, so two drives from one base don't share a
  `root=PARTUUID=`. `--keep-guids` keeps the base's;
- writes BOOT as FAT32 in Python (`fat32.py`, no mounting, no root) with the kernel, armstub,
  `config.txt`, device trees, a `cmdline.txt` naming the new APFS partition and the receipt.
  `--boot-from-base` reuses the base image's boot files instead of `--kernel`/`--armstub`/`--config`;
- reads it all back: GPT, BOOT contents, both containers and the xART role.

The APFS container keeps the base image's size. On a bigger drive the rest is free space between it
and the iSC container. Growing the container on the Pi hasn't been tried. A 29g base (31.1 GB)
fits every drive the installer accepts and leaves about 12 GB free inside APFS. The base must be
no bigger than the drive.

## What you need

On the Mac:

- The Xcode command line tools (`xcode-select --install`). The installer uses the system
  `/usr/bin/python3`, `aea`, `openssl`, `curl`, `hdiutil`, `diskutil`, `newfs_msdos` and `clang`, and
  stops if one is missing. Nothing from Homebrew or pip. It has been run on macOS 27.4 beta only.
- About 80 GB free: 25.6 GB for the IPSW, 17 GB for the decrypted images and up to 30 GB for the
  built disk.
- Network access. Apple's key server provides the image keys even if you already have the IPSW.
- `sudo`. The build mounts and edits disk images as root.

On Linux:

- python3 3.9 or newer, standard library only. `lsblk` (util-linux) to list drives and `sudo` to
  write one. Image files need neither.
- Free space for one composed image's data, about 18 GB, plus the unpacked base if it came packed
  or by URL.
- Network access for the five device trees, unless they're cached or you pass `--boot-from-base`.

Both:

- A kernel and armstub built on Linux (next section), unless you use `--boot-from-base`.
- For a drive install, a drive of at least 32 GB with 512-byte sectors.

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
plug-in to the trust cache as described in step 4 there, and pass the bundle to the Mac build with
`--metal-bundle`.

The kernel finds its root volume from `root=PARTUUID=` in `cmdline.txt` on the BOOT partition. A
kernel packed with `--root-dev system` ignores that line and picks the first System volume it sees.
The installer warns about this.

The installer looks for these in `build/work/` (or pass `--kernel` and `--armstub`):

- `kernel_2712_macos27.img`
- `malum-24mhz.bin`
- `malum-24mhz-notices.txt`

On a Mac, copy them over from the Linux machine. Build them from the same commit as the checkout
that runs the installer: it refuses an armstub whose notices file differs from the checkout's.

## 2. What a run does

On the Mac without `--base-image`:

1. Downloads the 26B131 IPSW into the cache (`build/install` by default; change it with `--cache`)
   and checks its SHA-256 and its BuildManifest. An interrupted download resumes. `--ipsw PATH` uses
   an IPSW you already have.
2. Decrypts the OS, SystemOS and AppOS images with `/usr/bin/aea` and checks each against a pinned
   SHA-256.
3. Fetches the five Pi 5 device trees from raspberrypi/firmware at a pinned commit and checks
   their SHA-256.
4. Stages BOOT: the kernel as `kernel_2712.img`, the armstub and its notices, `config.txt` from
   `config/pi5-usb.txt` (change it with `--config`) and the device trees.
5. Builds the disk image with `sudo` and `malum-xlate/build_nvme_image.py` (log in
   `<cache>/logs/`). This sets the xART volume role and the System+Data volume group on the Mac, so
   the Pi needs no single-user pass. It formats the first partition as FAT32 `BOOT`, copies the
   staged files and writes `cmdline.txt` with `root=PARTUUID=` set to the new APFS partition.
6. For `--out`, hashes the image and writes `<image>.json`, the manifest Linux needs.
7. For a drive, writes the image, reads it back and ejects the drive.
8. Writes a receipt to `<cache>/receipts/` and to `BOOT/malum-install.json`.

With `--base-image` (Linux, or a Mac that skips the build): check the base (size, SHA-256 once,
layout, xART role, System+Data group), fetch the device trees, stage BOOT, compose, then steps 6 to 8.

## Accounts and SSH

These are Mac build options. With `--base-image` they're an error (exit 2): they change what's
inside APFS, so pass them when you build the base.

`--account NAME` creates an administrator (uid 501) and skips Setup Assistant. The installer asks
for the password twice and never prints it. For scripts, `--password-file PATH` reads the first line
of a file, and `--password-file -` reads it from stdin. The password is never stored in the receipt,
the manifest, the logs or the JSON output. The Mac stages a salted hash in a private directory under
the cache and removes it when the build ends.

`--auto-login` signs the account in at startup. This stores a recoverable copy of the password on
the drive (`/etc/kcpassword`), so anyone with the drive can sign in. Leave it off unless the Pi is
yours alone. It only matters with the graphics desktop.

`--ssh-key PATH` adds an OpenSSH public key for the account and turns on Remote Login. `--root-ssh-key
PATH` does the same for root. Without either, SSH stays off.

`--hostname`, `--timezone`, `--ip`, `--ntp-server` and `--no-ntp` are passed to
`build_nvme_image.py`. See [malum-xlate/README.md](../malum-xlate/README.md#full-macos-on-the-nvme-ssd)
for what they do and for the other changes the build makes to the system.

## Which drives can be written

`list-drives` shows the drives the installer accepts and why it refuses the others. Every platform
needs a whole disk that's writable, uses 512-byte sectors, holds at least 32 GB, and doesn't hold the
running system, the cache, the IPSW or the base image.

On macOS it also has to be a physical disk, not a disk image or APFS container, and external or the
Mac's built-in SD card reader.

On Linux (from `lsblk -J -b` and `/sys/block`) it also has to be:

- on a USB bus (sticks, card readers, NVMe enclosures), or an SD card in a built-in reader
  (`mmcblkN` whose `device/type` is `SD`). Internal NVMe, SATA, eMMC and virtual disks are refused.
- unmounted, swap included, with no LVM, RAID or dm-crypt on it. Unmount it yourself; the installer
  won't.

Before erasing, the installer shows the model, size and current partitions and waits for you to
type `ERASE <disk>`. Scripts pass `--confirm-erase <disk>` (the older `--confirm "ERASE diskN"` still
works). `--yes` never confirms an erase.

The write runs as root through `sudo` and drops back to your user right after opening the disk. It
checks that the disk is still the same one (size and a fingerprint of model, serial, bus and more)
before and after unmounting and again after opening it. On Linux it also opens the disk with
`O_EXCL`, which fails if anything has it mounted, and checks that `/dev/<disk>` is the device
`lsblk` described. It writes only the parts of the image that hold data, plus both partition tables,
the whole BOOT partition and the APFS checkpoint areas. It writes the primary partition table last,
so a drive whose write was interrupted has no valid primary table and won't boot. On Linux it
drops the page cache before reading back, so the check reads the drive. `--skip-verify` skips the
read-back. `--keep-image` keeps the work image in the cache after writing.

## Resuming and cleaning up

Every finished download and decrypted image gets a `.verified` stamp (size, mtime, inode, digest),
so a rerun doesn't hash it again. A built or composed image gets a manifest with the inputs it was
made from: kernel, armstub, config, device trees, options, base image, installer code. Running the
same command again reuses an image whose inputs match and only does what's left, such as writing the
drive. `--rebuild` builds it again. An unfinished `<out>.malum-partial` from a crash is removed and
started over.

`--out` never replaces a file it didn't build from the same inputs (exit 10). Remove it or pick
another path.

`--clean` removes `<cache>/work`, `<cache>/logs` and partial downloads before the run.
`--clean all` also removes the IPSW, the images, the device trees and unpacked base images. Receipts
stay. Without a target, `--clean` (or `malum-install clean`) cleans and stops. It honours
`--dry-run`.

## For scripts and agents

Run `doctor` first, then the install with `--json --non-interactive`:

```bash
./malum-install doctor --json --base-image base.img.gz
./malum-install --json --non-interactive --base-image base.img.gz --disk sdb --dry-run
./malum-install --json --non-interactive --base-image base.img.gz --disk sdb --confirm-erase sdb
```

- `--non-interactive` never prompts. It's implied by `--json` and when stdin isn't a terminal. A
  missing input stops the run with exit 2 and the flag to pass in `hint`: `--out FILE or --disk
  DISK`, `--confirm-erase sdb`, `--password-file PATH`, `--base-image PATH|URL`.
- `--dry-run` runs every check, then lists the plan, the disks it would touch and, under `requires`,
  the flags the real run still needs.
- Non-interactive runs use `sudo -n`. If sudo would ask for a password, the run stops before doing
  anything (exit 3). Run `sudo -v` in a terminal first or allow sudo without a password.
- `--yes` only skips the "Continue?" question a terminal run asks.

### Exit codes

| Code | Meaning |
|---|---|
| 0 | done, or nothing left to do |
| 1 | unexpected error (a bug); the traceback goes to stderr |
| 2 | usage: a bad or missing option; `hint` names the flag |
| 3 | preflight: host, tools, free space, sudo, kernel or armstub, cache busy |
| 4 | download or verification: IPSW, images, device trees, base image |
| 5 | building or composing the image |
| 6 | writing the drive or reading it back |
| 10 | refused for safety: drive not allowed, confirmation mismatch, drive changed, `--out` exists |
| 130 | interrupted |

`doctor` exits 0 when nothing failed (warnings are fine) and 3 otherwise.

### JSON events

With `--json`, stdout carries only JSON objects, one per line. Human text and tracebacks go to
stderr. Every object has:

| Field | Type | |
|---|---|---|
| `v` | int | schema version, 1 |
| `t` | float | Unix time |
| `step` | string | `ipsw`, `images`, `boot`, `build`, `hash`, `base`, `compose`, `write`, `verify`, `eject`, `clean`, `doctor.<check>`, `result`, ... |
| `status` | string | `planned`, `start`, `progress`, `info`, `warning`, `done`, `skipped`, `failed`; `ok` or `failed` on the result |
| `pct` | int or null | 0 to 100 |
| `message` | string | one line for a human |

`progress` events add `done` and `total` (bytes). Some events add a `data` object. The last line is
always the result, also after a usage error or an interrupt:

```json
{"v": 1, "t": 1797574213.99, "step": "result", "status": "ok", "pct": 100, "exit_code": 0, "kind": "ok",
 "message": "Done. disk4 is ready: put it in the Pi and power it on. Receipt: ...",
 "data": {"target": "disk4", "root_partuuid": "8984894F-5D52-412A-8D0D-5A2F19154D88", "receipt": "...",
          "reused": false, "manifest": null}}
```

On failure `status` is `failed`, `kind` is the name from the exit code table (`usage`, `preflight`,
`media`, `build`, `write`, `refused`, `interrupted`, `error`) and `hint` says what to pass or run next.
Results carry this `data`:

- install: `target`, `root_partuuid`, `receipt`, `manifest`, `reused`.
- `--dry-run`: `dry_run`, `plan` (step and message), `touches`, `drive`, `requires`, `reuse`, and
  on a Mac build `build_command`.
- `list-drives`: `drives` (name, device, model, bus, size, partitions, fingerprint) and `refused`
  (name, reason).
- `doctor`: `checks` (name, status `ok`/`warn`/`fail`/`skip`, message, data), `capabilities`
  (`build`, `compose`, `write_drives`), `drives`, `refused`.
- `clean`: `removed`.

## First boot

Put the drive in the Pi and power it on. The Pi 5 firmware loads `kernel_2712.img` from BOOT. If
more than one drive is connected, the
[boot order](https://www.raspberrypi.com/documentation/computers/raspberry-pi.html#BOOT_ORDER)
in the bootloader configuration decides which one starts. The installer does not change it.

For a serial console, connect a 3.3 V adapter at 115200 8N1. The UART is chosen when the kernel is
packed: `--console rp1` (default) uses GPIO14/15 on the 40-pin header, `--console debug` uses the
3-pin debug connector. The wiring is in
[malum-xlate/README.md](../malum-xlate/README.md#booting-from-raspberry-pi-os-with-tryboot). Changing
the console means repacking the kernel; `cmdline.txt` does not select it, but `quiet` there turns
the macOS serial log off. To capture a boot log,
see [UART debugging](uart.md).

## Changing BOOT later

BOOT is a FAT32 partition. Mount it on a Mac or Linux machine to replace the kernel or edit
`config.txt`. Keep `root=PARTUUID=...` in `cmdline.txt` unchanged. `malum-install.json` records the
hashes of the files as they were written.

## When something fails

- `no kernel at ...`: build and copy the kernel (step 1), or pass `--kernel`.
- `... does not match this checkout's notices`: rebuild the armstub from the same commit as the
  checkout.
- `... is single-user`: the kernel was packed with `-s`. Repack without it.
- `the image build failed`: the message ends with the last lines of the build log and its path. Fix
  the cause and run the same command; finished downloads are reused.
- `<disk> can't be used: ...`: the reason is the rule from the drive list above that the drive fails.
- `<disk> is now a different disk`: the drive was swapped or reconnected after you chose it. Nothing
  was written. Run the command again.
- `writing <disk> failed`: run the same command again. The composed or built image is reused.
- A checksum mismatch on the IPSW, an image or the base: delete that file and its `.verified` file
  and run again, or copy the base again.
- `sudo needs a password and there's no terminal`: run `sudo -v` first.

## Not covered or not tried

- Building the kernel or armstub on the Mac.
- Writing a physical drive. The drive code ran against attached disk images (macOS) and file-backed
  loop devices (Linux) only. Real USB, SD and NVMe-enclosure drives are covered by tests with fake
  `diskutil` and `lsblk` output.
- Booting a composed or Linux-written drive on a Pi, and growing its APFS container there.
- Setup Assistant on the Pi. Use `--account` or `--root-ssh-key` so there is a way to sign in.
- The interactive prompts (target menu, password, `ERASE`, `Continue?`) in a terminal.
