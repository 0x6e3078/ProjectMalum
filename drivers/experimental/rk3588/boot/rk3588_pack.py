# SPDX-License-Identifier: MIT
"""Makes the boot image for an RK3588 board: one file for U-Boot's booti with the loader and everything that it copies.

Used by the pack_*.py of each board, which knows the board's name. Needs aarch64-linux-gnu-gcc, and Apple's files as
core/kernel/README.md says. The image has Apple's kernel in it, so it must not be given to others.
"""
from __future__ import annotations

import argparse
import hashlib
import os
import struct
import subprocess
import sys
import tempfile
from dataclasses import dataclass
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import rk3588_boot_data as data  # noqa: E402
import rk3588_console  # noqa: E402
import rk3588_timer_irq  # noqa: E402
from extract_ipsw import unwrap_im4p  # noqa: E402  (core/kernel, which rk3588_boot_data adds to the path)

DEVICE_TREE = Path(os.environ.get("MALUM_DOWNLOADS_DIR", "build/downloads/macos27-27.2.1-26B131")) / "DeviceTree.vma2macosap.bin"
CFLAGS = ["-ffreestanding", "-nostdlib", "-Os", "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-march=armv8.2-a",
          "-mgeneral-regs-only", "-mstrict-align", "-fno-jump-tables", "-fno-tree-loop-distribute-patterns",
          "-fno-stack-protector", "-fno-asynchronous-unwind-tables", "-Wl,--build-id=none", "-Wl,-z,noexecstack"]
# struct plan and struct copy of rk3588_loader.c
PLAN, PLAN_MAGIC = struct.Struct("<IIQQQQ"), 0x31534B52
COPY, MOST_COPIES = struct.Struct("<QQQ"), 8
LINE = 64
BEHIND = 0x1_0000  # what is copied starts at a multiple of this in the image
FIRST_PA = data.EL2_PA - 0x10_0000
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


def build_loader(machine: Machine, work: Path) -> tuple[bytes, int, int]:
    """The loader, where its struct plan is in it, and how much memory it uses."""
    elf, binary = work / "loader.elf", work / "loader.bin"
    _run("aarch64-linux-gnu-gcc", *CFLAGS, *machine.flags, f"-DUART_BASE={machine.uart:#x}ULL", f"-DFDT_PA={data.FDT_PA:#x}ULL",
         f"-DFDT_MAX={data.FDT_MAX:#x}ULL", "-fpie", "-fno-plt", "-static-pie",
         "-Wl,--no-dynamic-linker", "-Wl,-z,text", "-Wl,--no-warn-rwx-segments", "-Wl,-T", HERE / "rk3588_loader.ld",
         HERE / "rk3588_start.S", HERE / "rk3588_loader.c", "-o", elf)
    if "R_AARCH64" in _run("aarch64-linux-gnu-readelf", "-rW", elf):
        raise PackError("the loader has relocations, and nobody applies them: booti puts it anywhere")
    drop = [f"--remove-section={s}" for s in (".dynamic", ".rela.dyn", ".got", ".got.plt")]
    _run("aarch64-linux-gnu-objcopy", "-O", "binary", *drop, elf, binary)
    symbols = _symbols(elf)
    return binary.read_bytes(), symbols["loader_plan"], symbols["__bss_end"]


def build_el2(machine: Machine, work: Path, entry: int | None = None) -> bytes:
    elf, binary = work / "el2.elf", work / "el2.bin"
    entry = data.kernel_entry() if entry is None else entry
    _run("aarch64-linux-gnu-gcc", *CFLAGS, *machine.flags, f"-DUART_BASE={machine.uart:#x}ULL", f"-DKERNEL_ENTRY_PA={entry:#x}",
         f"-DBOOT_ARGS_PA={data.BA_PA:#x}", f"-Wl,--defsym=el2_pa={data.EL2_PA:#x}", "-static", "-Wl,-T", HERE / "rk3588_el2.ld",
         HERE / "rk3588_el2.S", HERE / "rk3588_el2.c", "-o", elf)
    _run("aarch64-linux-gnu-objcopy", "-O", "binary", elf, binary)
    if _symbols(elf)["__bss_end"] > data.FDT_PA:
        raise PackError("the EL2 stub runs into the place of U-Boot's device tree")
    return binary.read_bytes()


def _up(value: int, to: int) -> int:
    return (value + to - 1) // to * to


def pack(loader: tuple[bytes, int, int], pieces: list[Piece], entry: int = data.EL2_PA,
         inside: tuple[int, int] = (FIRST_PA, data.PHYS_BASE + data.MEM_SIZE)) -> bytes:
    """The image: the loader, the pieces behind it, and the plan that says where they go."""
    code, plan_at, memory = loader
    if len(pieces) > MOST_COPIES:
        raise PackError(f"{len(pieces)} pieces; the loader copies at most {MOST_COPIES}")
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
    PLAN.pack_into(image, plan_at, PLAN_MAGIC, len(copies), len(image), *inside, entry)
    for i, copy in enumerate(copies):
        COPY.pack_into(image, plan_at + PLAN.size + i * COPY.size, *copy)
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


def make_image(board: data.Board, kernel: bytes, stock_tree: bytes, work: Path, ramdisk: bytes = b"", trusted: bytes | None = None,
               extra_args: str = "") -> bytes:
    data.check_layout(len(ramdisk))
    if len(kernel) < KERNEL_BYTES:
        raise PackError(f"the kernel has {len(kernel)} bytes, and macOS 27.2.1 (26B131) at least {KERNEL_BYTES}: the file is cut off")
    trust = trustcache(trusted)
    tree = data.device_tree(stock_tree, board, len(trust), len(ramdisk))
    kernel = rk3588_console.patch_image(rk3588_timer_irq.patch_image(kernel))
    pieces = [Piece("EL2 stub", data.EL2_PA, build_el2(RK3588, work)), Piece("trust cache", data.TC_PA, trust),
              Piece("kernel", data.KC_PA, kernel), Piece("device tree", data.DT_PA, tree),
              Piece("boot_args", data.BA_PA, data.boot_args(len(tree), len(ramdisk), extra_args))]
    if ramdisk:
        pieces.append(Piece("RAM disk", data.RD_PA, ramdisk))
    return pack(build_loader(RK3588, work), pieces)


def main(board: data.Board, name: str, argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=f"Make the boot image for the {board.name}.")
    ap.add_argument("--kernel", type=Path, default=Path(f"build/work/{name}/kernel.img"),
                    help="with Malum's drivers in it, from core/kext/build_malum_kext.py (default: %(default)s)")
    ap.add_argument("--device-tree", type=Path, default=DEVICE_TREE)
    ap.add_argument("--ramdisk", type=Path, help="Apple's RAM disk, for a shell. Without it the kernel waits for a disk")
    ap.add_argument("--trustcache", type=Path, help="the RAM disk's, as Apple gives it")
    ap.add_argument("--extra-args", default="", help="more boot-args")
    ap.add_argument("--out", type=Path, default=Path(f"build/work/{name}/{name}.img"))
    args = ap.parse_args(argv)
    if (args.ramdisk is None) != (args.trustcache is None):
        ap.error("--ramdisk and --trustcache belong together")
    try:
        with tempfile.TemporaryDirectory() as work:
            image = make_image(board, args.kernel.read_bytes(), args.device_tree.read_bytes(), Path(work),
                               args.ramdisk.read_bytes() if args.ramdisk else b"",
                               args.trustcache.read_bytes() if args.trustcache else None, args.extra_args)
    except (OSError, ValueError) as error:
        raise SystemExit(f"{Path(sys.argv[0]).name}: {error}") from None
    args.out.parent.mkdir(parents=True, exist_ok=True)
    new = args.out.with_name(args.out.name + ".new")
    new.write_bytes(image)
    new.replace(args.out)
    print(f"{args.out}: {len(image) / 2**20:.1f} MiB, SHA-256 {hashlib.sha256(image).hexdigest()}\n"
          f"Load it so that it ends below {FIRST_PA:#x}, then: booti ADDRESS - ${{fdtcontroladdr}}\n"
          f"(From {data.PHYS_BASE + data.MEM_SIZE:#x} on there is too little RAM below 4 GiB: {(data.LOW_RAM_END - data.PHYS_BASE - data.MEM_SIZE) / 2**20:.0f} MiB. "
          "Above that it works on a board with more RAM)")
    return 0
