# SPDX-License-Identifier: MIT
"""Makes the boot image for an RK3588 board: one file for U-Boot's booti with the loader and everything that it copies.

Used by the pack_*.py of each board, which knows the board's name. Needs aarch64-linux-gnu-gcc, and Apple's files as
core/kernel/README.md says. The image has Apple's kernel in it, so it must not be given to others.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import struct
import subprocess
import sys
import tempfile
from dataclasses import dataclass
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
sys.path.insert(0, str(HERE.parents[1] / "mali-g610"))
import g610_firmware  # noqa: E402
import rk3588_boot_data as data  # noqa: E402
import rk3588_console  # noqa: E402
import rk3588_timer_irq  # noqa: E402
from extract_ipsw import unwrap_im4p  # noqa: E402  (core/kernel, which rk3588_boot_data adds to the path)

DEVICE_TREE = Path(os.environ.get("MALUM_DOWNLOADS_DIR", "build/downloads/macos27-27.2.1-26B131")) / "DeviceTree.vma2macosap.bin"
CFLAGS = ["-ffreestanding", "-nostdlib", "-Os", "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-march=armv8.2-a",
          "-mgeneral-regs-only", "-mstrict-align", "-fno-jump-tables", "-fno-tree-loop-distribute-patterns",
          "-fno-stack-protector", "-fno-asynchronous-unwind-tables", "-Wl,--build-id=none", "-Wl,-z,noexecstack"]
# struct plan, struct copy, and struct rk3588_ram_plan of rk3588_loader.c / rk3588_ram.h
PLAN, PLAN_MAGIC = struct.Struct("<IIQQQQ"), 0x31534B52
COPY, MOST_COPIES = struct.Struct("<QQQ"), 8
RAM_PLAN, RAM_PLAN_MAGIC = struct.Struct("<II28Q"), 0x334D5252
RAM_PLAN_DT_GPU_INDEX = 26
LINE = 64
BEHIND = 0x1_0000  # what is copied starts at a multiple of this in the image
FIRST_PA = data.EL2_PA - 0x10_0000
EL2_RESERVE = 0x2_0000  # 128 KiB reserved for EL2 image + BSS/stack
KERNEL_BYTES = 81_674_240  # vma2_arm64.img of 26B131


class PackError(ValueError):
    pass


@dataclass(frozen=True)
class Machine:
    """What the code before the kernel has to know: an RK3588, or QEMU's virt machine for the tests."""
    uart: int
    flags: tuple[str, ...] = ()


RK3588 = Machine(uart=data.UART2[0])
QEMU = Machine(uart=0x0900_0000, flags=("-DUART_PL011",))


@dataclass(frozen=True)
class Piece:
    name: str
    at: int
    content: bytes


def _run(*command: object) -> str:
    done = subprocess.run([str(c) for c in command], capture_output=True, text=True)
    if done.returncode:
        raise PackError(f"{command[0]} failed:\n{done.stderr}")
    return done.stdout


def _symbols(elf: Path) -> dict[str, int]:
    lines = (line.split() for line in _run("aarch64-linux-gnu-nm", elf).splitlines())
    return {fields[2]: int(fields[0], 16) for fields in lines if len(fields) == 3}


def build_loader(machine: Machine, work: Path, *, dynamic_ram: bool = False) -> tuple[bytes, int, int]:
    """The loader, where its struct plan is in it, and how much memory it uses."""
    tag = "_dyn" if dynamic_ram else ""
    elf, binary = work / f"loader{tag}.elf", work / f"loader{tag}.bin"
    extra_flags = ("-DRK3588_DYNAMIC_RAM",) if dynamic_ram else ()
    extra_srcs = (HERE / "rk3588_ram.c",) if dynamic_ram else ()
    _run("aarch64-linux-gnu-gcc", *CFLAGS, *machine.flags, *extra_flags, f"-DUART_BASE={machine.uart:#x}ULL",
         f"-DFDT_PA={data.FDT_PA:#x}ULL", f"-DFDT_MAX={data.FDT_MAX:#x}ULL", "-fpie", "-fno-plt", "-static-pie", "-Wl,--no-dynamic-linker", "-Wl,-z,text", "-Wl,--no-warn-rwx-segments", "-Wl,-T", HERE / "rk3588_loader.ld",
         HERE / "rk3588_start.S", HERE / "rk3588_loader.c", *extra_srcs, "-o", elf)
    if "R_AARCH64" in _run("aarch64-linux-gnu-readelf", "-rW", elf):
        raise PackError("the loader has relocations, and nobody applies them: booti puts it anywhere")
    got = re.search(r" \.got +PROGBITS +\w+ +\w+ +(\w+)", _run("aarch64-linux-gnu-readelf", "-SW", elf))
    if got and int(got[1], 16) > 8:  # the linker's own entry
        raise PackError("the loader reads a global offset table, which is left out of the image: a function in another file must be hidden")
    drop = [f"--remove-section={s}" for s in (".dynamic", ".rela.dyn", ".got", ".got.plt")]
    _run("aarch64-linux-gnu-objcopy", "-O", "binary", *drop, elf, binary)
    symbols = _symbols(elf)
    return binary.read_bytes(), symbols["loader_plan"], symbols["__bss_end"]


def build_el2(machine: Machine, work: Path, entry: int | None = None, *, dynamic_ram: bool = False) -> bytes:
    tag = "_dyn" if dynamic_ram else ""
    elf, binary = work / f"el2{tag}.elf", work / f"el2{tag}.bin"
    entry = data.kernel_entry() if entry is None else entry
    extra_flags = ("-DRK3588_DYNAMIC_RAM",) if dynamic_ram else ()
    _run("aarch64-linux-gnu-gcc", *CFLAGS, *machine.flags, *extra_flags, f"-DUART_BASE={machine.uart:#x}ULL",
         f"-DKERNEL_ENTRY_PA={entry:#x}", f"-DBOOT_ARGS_PA={data.BA_PA:#x}", f"-Wl,--defsym=el2_pa={data.EL2_PA:#x}",
         "-static", "-Wl,-T", HERE / "rk3588_el2.ld", HERE / "rk3588_el2.S", HERE / "rk3588_el2.c", "-o", elf)
    _run("aarch64-linux-gnu-objcopy", "-O", "binary", elf, binary)
    if _symbols(elf)["__bss_end"] > data.EL2_PA + EL2_RESERVE:
        raise PackError("the EL2 stub is larger than the memory set aside for it")
    return binary.read_bytes()


def make_ram_plan(dt_offsets: dict[str, int], dt_bytes: int, ramdisk_bytes: int = 0, *,
                  entry_pa: int | None = None, min_mem_size: int | None = None) -> bytes:
    """Serialize struct rk3588_ram_plan for boot-time FDT RAM detection."""
    top_kd_off = ((data.RD_PA + ramdisk_bytes + 0x3F_FFFF) & ~0x3F_FFFF) - data.PHYS_BASE
    min_mem = max(top_kd_off + data.RAM_HEADROOM, data.MIN_RAM_SIZE) if min_mem_size is None else min_mem_size
    entry = data.kernel_entry() if entry_pa is None else entry_pa
    return RAM_PLAN.pack(
        RAM_PLAN_MAGIC,
        1 if ramdisk_bytes else 0,
        data.EL2_PA,
        data.EL2_PA + EL2_RESERVE,
        FIRST_PA,
        data.PHYS_BASE,
        data.HIGH_PHYS_BASE,
        data.HIGH_BANK_BASE,
        data.LOW_RAM_END,
        min_mem,
        data.VIRT_BASE,
        data.PHYS_BASE,
        data.MEM_SIZE,
        entry - data.PHYS_BASE,
        data.DT_PA - data.PHYS_BASE,
        dt_bytes,
        data.BA_PA - data.PHYS_BASE,
        data.TC_PA - data.PHYS_BASE,
        data.RD_PA - data.PHYS_BASE,
        top_kd_off,
        dt_offsets["dram_base"],
        dt_offsets["dram_size"],
        dt_offsets["memory"],
        dt_offsets["trustcache"],
        dt_offsets["ramdisk"] if ramdisk_bytes else 0,
        data.SCANOUT_PA,
        dt_offsets.get("gpu", 0),
        dt_offsets.get("usb_pcie", 0),
        dt_offsets.get("usb_gic", 0),
        dt_offsets.get("usb_msi_base", 0),
    )


def _up(value: int, to: int) -> int:
    return (value + to - 1) // to * to


def pack(loader: tuple[bytes, int, int], pieces: list[Piece], entry: int = data.EL2_PA,
         inside: tuple[int, int] = (FIRST_PA, data.PHYS_BASE + data.MEM_SIZE),
         ram_plan: bytes | None = None, firmware: bytes | None = None) -> bytes:
    """The image: the loader, the pieces behind it, and the plan that says where they go."""
    code, plan_at, memory = loader
    if len(pieces) > MOST_COPIES:
        raise PackError(f"{len(pieces)} pieces; the loader copies at most {MOST_COPIES}")
    if ram_plan is not None and len(ram_plan) != RAM_PLAN.size:
        raise PackError(f"RAM plan has {len(ram_plan)} bytes, expected {RAM_PLAN.size}")
    image = bytearray(code) + bytes(_up(memory, BEHIND) - len(code))
    placed: list[tuple[int, int, str]] = []
    copies = []
    for piece in pieces:
        size = _up(len(piece.content), LINE)
        first, last = piece.at, piece.at + size
        if first % LINE or first < inside[0] or last > inside[1]:
            raise PackError(f"{piece.name} ({first:#x}..{last:#x}) is not in {inside[0]:#x}..{inside[1]:#x}, or not at a multiple of {LINE}")
        for other_first, other_last, other in placed:
            if first < other_last and other_first < last:
                raise PackError(f"{piece.name} ({first:#x}..{last:#x}) overlaps {other}")
        placed.append((first, last, piece.name))
        copies.append((len(image), first, size))
        image += piece.content + bytes(size - len(piece.content))
    if bool(ram_plan and RAM_PLAN.unpack(ram_plan)[RAM_PLAN_DT_GPU_INDEX]) != (firmware is not None):
        raise PackError("firmware and GPU reservation must be provided together")
    if firmware is not None:
        g610_firmware.verify(firmware)
        image += firmware  # Last in the image. Its destination depends on the FDT at boot.
    PLAN.pack_into(image, plan_at, PLAN_MAGIC, len(copies), len(image), *inside, entry)
    for i, copy in enumerate(copies):
        COPY.pack_into(image, plan_at + PLAN.size + i * COPY.size, *copy)
    if ram_plan is not None:
        ram_at = plan_at + PLAN.size + MOST_COPIES * COPY.size
        image[ram_at:ram_at + RAM_PLAN.size] = ram_plan
    if image[0x38:0x3C] != b"ARM\x64":
        raise PackError("the loader does not start with the header of an arm64 Image")
    struct.pack_into("<Q", image, 0x10, len(image))
    return bytes(image)


def trustcache(raw: bytes | None) -> bytes:
    """The programs that the kernel lets run, as iBoot passes them: a table of one list. Without a RAM disk an empty list."""
    if raw is None:
        raw = struct.pack("<I16sI", 1, bytes(16), 0)
    if raw[:1] == b"\x30":  # as it comes from Apple
        raw = unwrap_im4p(raw)
    if len(raw) < 24 or struct.unpack_from("<I", raw)[0] not in (1, 2):
        raise PackError("not a trust cache of version 1 or 2")
    return struct.pack("<II", 1, 8) + raw


def make_image(board: data.Board, kernel: bytes, stock_tree: bytes, work: Path, ramdisk: bytes = b"",
               trusted: bytes | None = None, extra_args: str = "", nvme_bar: int | None = None,
               firmware: bytes | None = None, apple_usb_frame_va: int | None = None) -> bytes:
    data.check_layout(len(ramdisk))
    if nvme_bar is not None:
        extra_args = f"malum_nvme_bar={nvme_bar:#x} {extra_args}"
    if len(kernel) < KERNEL_BYTES:
        raise PackError(f"the kernel has {len(kernel)} bytes, and macOS 27.2.1 (26B131) at least {KERNEL_BYTES}: the file is cut off")
    if firmware is not None:
        if not board.dynamic_ram:
            raise PackError("GPU firmware requires a dynamic RAM plan")
        g610_firmware.verify(firmware)
    trust = trustcache(trusted)
    from_drive = nvme_bar is not None and not ramdisk
    if board.dynamic_ram:
        tree, dt_offsets = data.device_tree_indexed(stock_tree, board, len(trust), len(ramdisk), from_drive,
                                                    apple_usb_frame_va=apple_usb_frame_va,
                                                    gpu=firmware is not None)
        ram_plan = make_ram_plan(dt_offsets, len(tree), len(ramdisk))
    else:
        tree = data.device_tree(stock_tree, board, len(trust), len(ramdisk), from_drive,
                                apple_usb_frame_va=apple_usb_frame_va)
        ram_plan = None
    kernel = rk3588_console.patch_image(rk3588_timer_irq.patch_image(kernel))
    pieces = [Piece("EL2 stub", data.EL2_PA, build_el2(RK3588, work, dynamic_ram=board.dynamic_ram)),
              Piece("trust cache", data.TC_PA, trust),
              Piece("kernel", data.KC_PA, kernel), Piece("device tree", data.DT_PA, tree),
              Piece("boot_args", data.BA_PA, data.boot_args(len(tree), len(ramdisk), extra_args))]
    if ramdisk:
        pieces.append(Piece("RAM disk", data.RD_PA, ramdisk))
    return pack(build_loader(RK3588, work, dynamic_ram=board.dynamic_ram), pieces, ram_plan=ram_plan, firmware=firmware)


def _drive_address(text: str) -> int:
    try:
        return data.drive_address(text)
    except ValueError as error:
        raise argparse.ArgumentTypeError(str(error)) from None


def main(board: data.Board, name: str, argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=f"Make the boot image for the {board.name}.")
    ap.add_argument("--kernel", type=Path, default=Path(f"build/work/{name}/kernel.img"),
                    help="with Malum's drivers in it, from core/kext/build_malum_kext.py (default: %(default)s)")
    ap.add_argument("--device-tree", type=Path, default=DEVICE_TREE)
    ap.add_argument("--ramdisk", type=Path, help="Apple's RAM disk, for a shell. Without it the kernel waits for a disk")
    ap.add_argument("--trustcache", type=Path, help="the RAM disk's, as Apple gives it")
    ap.set_defaults(nvme_bar=None)
    if board.nvme:
        ap.add_argument("--nvme-bar", type=_drive_address, metavar="ADDRESS",
                        help="look for an NVMe drive: BAR0 of U-Boot's `pci bar`, after `pci enum`. The kernel then starts from the macOS on it")
    ap.add_argument("--mali-firmware", type=Path, help="include the pinned arch10.8 mali_csffw.bin")
    ap.add_argument("--apple-usb-layout", type=Path,
                    help="apple_usb.json from build_malum_kext.py --apple-usb to expose RK3588 DWC3 xHCI")
    ap.add_argument("--usb-mode", choices=data.USB_MODES, default="apple",
                    help="malum_usb mode when --apple-usb-layout is given (default: %(default)s)")
    ap.add_argument("--extra-args", default="", help="more boot-args")
    ap.add_argument("--out", type=Path, default=Path(f"build/work/{name}/{name}.img"))
    args = ap.parse_args(argv)
    if (args.ramdisk is None) != (args.trustcache is None):
        ap.error("--ramdisk and --trustcache belong together")
    apple_usb_frame_va: int | None = None
    extra_args = args.extra_args
    if args.apple_usb_layout is not None:
        layout = json.loads(args.apple_usb_layout.read_text())
        apple_usb_frame_va = int(layout["msi_frame_va"], 0)
        extra_args = f"{extra_args} malum_usb={args.usb_mode}".strip()
    try:
        firmware = None
        if args.mali_firmware:
            with args.mali_firmware.open("rb") as stream:
                firmware = stream.read(g610_firmware.SIZE + 1)
        with tempfile.TemporaryDirectory() as work:
            image = make_image(board, args.kernel.read_bytes(), args.device_tree.read_bytes(), Path(work),
                               args.ramdisk.read_bytes() if args.ramdisk else b"",
                               args.trustcache.read_bytes() if args.trustcache else None, extra_args,
                               args.nvme_bar, firmware, apple_usb_frame_va=apple_usb_frame_va)
    except (OSError, ValueError) as error:
        raise SystemExit(f"{Path(sys.argv[0]).name}: {error}") from None
    args.out.parent.mkdir(parents=True, exist_ok=True)
    new = args.out.with_name(args.out.name + ".new")
    new.write_bytes(image)
    new.replace(args.out)
    if board.dynamic_ram:
        print(f"{args.out}: {len(image) / 2**20:.1f} MiB, SHA-256 {hashlib.sha256(image).hexdigest()}\n"
              f"Load it so that it ends below {FIRST_PA:#x}, then: booti ADDRESS - FDT_ADDR\n"
              "RAM base and size are read from U-Boot's device tree at boot (high bank >= 4 GiB if present, else low).")
    else:
        print(f"{args.out}: {len(image) / 2**20:.1f} MiB, SHA-256 {hashlib.sha256(image).hexdigest()}\n"
              f"Load it so that it ends below {FIRST_PA:#x}, then: booti ADDRESS - ${{fdtcontroladdr}}\n"
              f"(From {data.PHYS_BASE + data.MEM_SIZE:#x} on there is too little RAM below 4 GiB: {(data.LOW_RAM_END - data.PHYS_BASE - data.MEM_SIZE) / 2**20:.0f} MiB. "
              "Above that it works on a board with more RAM)")
    return 0
