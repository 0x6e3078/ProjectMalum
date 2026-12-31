# Boards

Malum runs on one board, the Raspberry Pi 5. The code is sorted so that others can be added without making the Pi worse.

## Where things are

| Folder | What belongs there |
|---|---|
| `core/kext/` | Kernel code that works on any board, the headers the drivers share, and the script that builds the kernel extension |
| `core/kernel/` | Rewriting Apple's kernel, the EL1 shim, Rosetta |
| `core/installer/` | Disks, file systems and accounts for the installer |
| `drivers/<chip>/` | The drivers for one chip: `bcm2712`, `rp1`, `cyw43455`, `v3d71` (with the Metal plug-in and its compiler) |
| `boards/<board>/` | What only this board has: `board.toml`, its kernel entry (`kext/`), boot code (`boot/`), installer, firmware settings |
| `drivers/experimental/`, `boards/experimental/` | Ports that don't pass all tests yet: the [Orange Pi 5](../boards/experimental/orange-pi-5/README.md) and [Orange Pi 5 Plus](../boards/experimental/orange-pi-5-plus/README.md), whose kernels print to serial; the second reads an NVMe drive. The [System76 Thelio Astra](../boards/experimental/thelio-astra/README.md) starts to a shell from an NVMe drive |

The parts keep their names. `malum-xlate` is what makes and packs the kernel, `malum-kext` is all kernel drivers together,
`malum-metal` is the Metal plug-in and `malum-air2v3d` is its shader compiler.

`boards/<board>/board.toml` says what a board is built from:

| Field | |
|---|---|
| `name`, `owner` | The board, and the GitHub name of the person who has one and tests it |
| `boot` | How it starts: `pi-firmware`, `u-boot` or `uefi`. Only a note for now, no script reads it |
| `drivers` | Folders in `drivers/`. Only these are searched for files and headers |
| `sources` | The C++ files, in link order |
| `fast`, `small` | Files built with `-O2` and `-Oz`. The others get `-Os` |
| `far_text`, `far_bss` | Files whose code or data goes into the second memory range |

## Rules

1. Core never names a board or a chip. Comments may, for example to say where a number was measured.
2. A driver belongs to a chip, not to a board. Two boards with the same chip share it.
3. A board is built only from core, the drivers on its list and its own folder.
4. Adding a board doesn't change the Pi's kernel. If a port needs a change in core, that change is a pull request of its
   own and gets the full test on a Pi first.
5. Every board has an owner who has the hardware and tests each release on it. Without one it goes back to experimental.
6. New code is MIT, and every new file says so in its first lines (`SPDX-License-Identifier: MIT`).

`scripts/check_boards.py` checks rules 1, 3 and 4, that a board has an owner, that no two files have the same name, and
that a supported board uses nothing experimental. `scripts/check.sh` runs it, and so does CI.

For rule 4 it compiles the Pi's drivers before and after a change that is for another board, and they have to be the same.
That needs none of Apple's files, so it can't build the whole kernel. With two finished kernels,
`scripts/check_boards.py --same-kernel A B` compares them. They are the same apart from 256 random bytes that every
build makes new.

## Experimental boards

| | |
|---|---|
| Getting in | Something of ours has run on the real board, and a serial log shows it. Until then the port stays in a fork or a branch |
| Building | Only with `--board NAME --experimental`. Without the second option the build stops and says why |
| Never | In a release, in the installer's list, called "supported", or used by a supported board |
| Tests | It has to compile. If it doesn't, that holds up the port and not a release for the Pi |
| Getting out | The desktop comes up in 3 of 3 starts on the real board, it has an owner, and it passes the feature tests. Then its folders move up one level |
| Standing still | After 90 days without progress it moves to a branch, and this page keeps a link to it |

## A new port, for example an RK3588 board

An Orange Pi 5 has the same kind of CPU as the Pi 5 (Cortex-A76, next to four smaller cores), and everything around it is
different. Its files would go here:

| | |
|---|---|
| `drivers/experimental/rk3588/` | Interrupts, clocks, SD card, PCIe, USB, HDMI, and its own `malum_platform.hpp` with the register addresses |
| `drivers/experimental/mali-g610/` | The GPU's kernel driver |
| `boards/experimental/orange-pi-5/board.toml` | `drivers = ["experimental/rk3588", "experimental/mali-g610"]`, and the sources in link order |
| `boards/experimental/orange-pi-5/kext/` | The entry that starts the drivers, the fan, shutdown |
| `boards/experimental/orange-pi-5/boot/` | From its boot loader to our kernel: device tree, EL2 stub, packing |

Then:

```bash
python3 core/kext/build_malum_kext.py --board orange-pi-5 --experimental --compile-only --synthetic-kpi
```

A few things to know:

- Start with a serial log: the kernel's first lines, then a disk, then the screen. The GPU comes last.
- List `kext_runtime.cpp` in `sources`: `klog()` needs it, and so does code in which clang calls `memcpy()` by itself.
- File names have to be different everywhere, because a header is found by its name alone. Put the chip into the name.
  `malum_platform.hpp` is the one exception: each main chip has its own, and a board lists only one of them. It includes core's
  `platform_helpers.hpp`: barriers, waits, locks and memory for DMA.
- If the port needs something from a Pi driver, don't copy it and don't include it. Move the shared part to core in a pull
  request of its own.
- An NVMe drive: `core/kext/nvme_drive_code.hpp` is the driver, and its first lines say what it needs from the chip's file.
  `drivers/bcm2712/nvme_bcm2712.cpp` is the example.
- The Metal plug-in only knows the V3D GPU so far. Its shared part has to come out of `drivers/v3d71/metal/` before a
  second GPU can use it. That is a separate piece of work, so please ask before you start it.
- The Compute Module 5 has the Pi 5's chips and uses its code. One person has started v0.3.5 on one three
  times, from its NVMe drive alone. We don't have a board to check that on, so it stays experimental. It has no folder of its
  own yet; its firmware settings are in `boards/raspberry-pi-5/config/cm5-nvme.txt`.

## Still mixed

Moving files didn't change any code, so some files still hold two things. Splitting one is a good small pull request. It
needs a test on a Pi, because it can change the Pi's kernel.

| File | What is mixed |
|---|---|
| `core/kext/nvram_store.cpp`, `core/kext/addon_slot.h` | A file name (`PI5NVRAM.BIN`) and a magic number that existing installations use |
| `core/kext/nvme_smart_uc.cpp` | A class name and a log line |
| `core/kext/build_malum_kext.py` | The default board, the name of the entry function, names of output files |
| `core/kernel/hw_crypt.S` | A key text with the chip's name. Changing it makes existing data unreadable |
| `drivers/bcm2712/malum_platform.hpp` | Registers of BCM2712 and RP1 |
| `drivers/bcm2712/sdhci_bcm2712.cpp`, `display_bcm2712.cpp`, `display_edid.cpp`, `trap_census.cpp`, `freeze_probe.*`, `sd_cid.*` | General logic and this chip's registers or defaults |
| `drivers/rp1/netdisk.cpp`, `usb_storage_rp1.cpp`, `xhci_rp1.cpp` | The same |
| `drivers/cyw43455/` | Includes the SDIO header of `bcm2712` |
| `drivers/v3d71/metal/`, `drivers/v3d71/air2v3d/` | The Metal API, and the V3D GPU |
| `boards/raspberry-pi-5/boot/malum_pack.py`, `malum_el2.c` | Packing and the EL2 stub for any board, and the Pi's device tree and addresses |
| `boards/raspberry-pi-5/installer/` | The whole installer, and the Pi's boot partition and pictures |

`scripts/check_boards.py` has the list of exceptions for core. An entry that isn't needed any more is an error, so the list
only gets shorter.

## Old paths

[moved-files.txt](moved-files.txt) lists every old path with its new one. The commands from our older docs still work at
their old paths, through links in `malum-xlate/`, `malum-kext/`, `malum-metal/`, `malum-air2v3d/` and `config/`. Nothing
else belongs in those folders any more.

## Branches from before the move

Two tags mark the move: `before-boards` is the last commit with the old folders, and `boards-moved` is the one where
everything is in its new place. To bring an older branch over, commit everything and go in these steps:

1. `git merge before-boards`. Any conflict here is about code that changed on both sides and not about folders.
2. `git -c merge.directoryRenames=false merge boards-moved`. Git follows the renames, so your changes to existing files
   arrive in the new place. Without the option git also guesses a folder for each file that your branch adds, and mostly
   the wrong one.
3. Files that your branch adds are still in the old folders. This moves them and corrects the paths in them:

   ```bash
   scripts/move_to_boards.py --also malum-kext/new.cpp drivers/experimental/rk3588/new.cpp
   ```

   Repeat `--also OLD NEW` for each file, or for a folder with `/` at the end. The script stops and lists the ones you
   forgot, except in `malum-metal/` and `malum-air2v3d/`: those moved as a whole, so a new file there goes to
   `drivers/v3d71/` unless you say otherwise. Commit the result.
4. If your branch adds a driver to the build, put it into `sources` of the `board.toml`. The lists are no longer in
   `build_malum_kext.py`.
5. `scripts/move_to_boards.py --old-names` shows lines that still name an old folder.
6. `git merge main`.

`git rebase` works in the same three steps, with the same option for the second. Don't skip from step 1 to 6: `main` has
links at some of the old paths, and git follows a rename only when the old path is gone.

## The old research

`arm64/`, `tools/` and `patches/` hold about 1,050 files from before Malum ran. Nothing builds from them. They could move to
a branch `archive/early-research`, so that they stay readable and are no longer in every download. That hasn't been done.
It would need:

- `tools/boot/` has to stay, because `tests/test_malum_boot.py` tests it.
- `REUSE.toml`, `THIRD_PARTY_NOTICES.md` and `tests/test_notices.py` name many of these files. Their entries go to the branch
  with them, and what the notices of the plug-in and the boot files use has to stay.
- `docs/ARM64E-PI5-TRANSLATION-ARCHITECTURE.md` and a few other pages and comments link to them. Those links have to point
  to the branch.
