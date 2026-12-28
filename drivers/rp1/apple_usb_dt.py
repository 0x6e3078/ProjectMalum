#!/usr/bin/env python3
"""Add Apple-USB device tree state to a raw Pi 5 boot image (docs/APPLE-USB-STACK.md).

usage: apple_usb_dt.py <in.raw> <out.raw> --layout <build-dir>/apple_usb.json [--usb-mode apple|apple-poll]

Pair it with a kernelcache built by build_malum_kext.py --apple-usb. It makes these changes:
  - adds /arm-io/pcie ('pcie,vmapple1'), whose 2 MiB BAR window maps onto RP1's two xHCI controllers;
  - adds a RAM alias to /arm-io ranges, because arm-io addresses otherwise only reach device space;
  - adds a GIC reg[2] pointing at the kext's fake MSI frame (bridge msi-frame-index 2);
  - sets malum_usb=apple (or apple-poll, --usb-mode) in the boot-args.
The image layout is stage1 | ... | DT | boot_args | kernelcache. The DT may grow, so the later regions and
their stage1 copy literals move with it. Images with a radio firmware slot hold more offsets that would have to
move; malum_pack.py --apple-usb-layout makes the same changes while it packs those.
"""

from __future__ import annotations

import argparse
import json
import struct
from dataclasses import dataclass, field
from pathlib import Path

DT_PA, BA_PA, KC_PA = 0x48200000, 0x48280000, 0x43004000
BA_VIRT_BASE, BA_PHYS_BASE, BA_DT_LEN, BA_CMDLINE, CMDLINE_LEN = 0x08, 0x10, 0x68, 0x6C, 608

RAM_ALIAS = 0x20_0000_0000  # arm-io address of physical 0
RAM_ALIAS_SIZE = 0x10_0000_0000
PCI_WINDOW = 0x40000000
RP1_XHCI_ARMIO = 0x0C_0020_0000  # CPU 0x1c00200000 through arm-io's 0x10_0000_0000 offset
WINDOW_SIZE = 0x200000
FRAME_SIZE = 0x1000
BOOT_ARG_KEY = "malum_usb="
# apple: Apple's driver with RP1 MSI-X interrupts (polls a controller whose MSI-X setup fails).
# apple-poll: Apple's driver with the 1 ms polled interrupt path only.
USB_MODES = ("apple", "apple-poll")


@dataclass
class Prop:
    name: bytes
    flags: int  # high bit of the length word
    value: bytes


@dataclass
class Node:
    props: list[Prop] = field(default_factory=list)
    children: list[Node] = field(default_factory=list)

    def get(self, name: str) -> Prop | None:
        key = name.encode()
        return next((p for p in self.props if p.name == key), None)

    def name(self) -> str:
        p = self.get("name")
        return p.value.split(b"\0")[0].decode() if p else "?"

    def child(self, name: str) -> Node | None:
        return next((c for c in self.children if c.name() == name), None)


def parse(buf: bytes, off: int = 0) -> tuple[Node, int]:
    nprops, nchild = struct.unpack_from("<II", buf, off)
    off += 8
    node = Node()
    for _ in range(nprops):
        name = buf[off:off + 32].split(b"\0")[0]
        word = struct.unpack_from("<I", buf, off + 32)[0]
        length = word & 0x7FFFFFFF
        node.props.append(Prop(name, word & 0x80000000, bytes(buf[off + 36:off + 36 + length])))
        off += 36 + ((length + 3) & ~3)
    for _ in range(nchild):
        child, off = parse(buf, off)
        node.children.append(child)
    return node, off


def serialize(node: Node) -> bytes:
    out = bytearray(struct.pack("<II", len(node.props), len(node.children)))
    for p in node.props:
        out += p.name.ljust(32, b"\0") + struct.pack("<I", len(p.value) | p.flags)
        out += p.value + bytes(-len(p.value) % 4)
    for c in node.children:
        out += serialize(c)
    return bytes(out)


def prop(name: str, value: bytes) -> Prop:
    return Prop(name.encode(), 0, value)


def u32s(*vals: int) -> bytes:
    return b"".join(struct.pack("<I", v) for v in vals)


def u64s(*vals: int) -> bytes:
    return b"".join(struct.pack("<Q", v) for v in vals)  # Apple DT: 64-bit cells are (lo, hi)


def phandles(node: Node) -> list[int]:
    p = node.get("AAPL,phandle")
    own = [struct.unpack_from("<I", p.value)[0]] if p else []
    return own + [h for c in node.children for h in phandles(c)]


def add_usb_nodes(root: Node, frame_pa: int) -> None:
    arm_io = root.child("arm-io")
    gic = arm_io.child("gic") if arm_io else None
    if not arm_io or not gic:
        raise SystemExit("device tree has no /arm-io/gic")
    if arm_io.child("pcie"):
        raise SystemExit("device tree already has /arm-io/pcie")

    ranges = arm_io.get("ranges")
    if ranges is None or len(ranges.value) % 24:
        raise SystemExit("unexpected /arm-io ranges")
    entries = [struct.unpack_from("<QQQ", ranges.value, i) for i in range(0, len(ranges.value), 24)]
    for child, _, size in entries:
        if child < RAM_ALIAS + RAM_ALIAS_SIZE and RAM_ALIAS < child + size:
            raise SystemExit("/arm-io ranges already cover the RAM alias")
    ranges.value += u64s(RAM_ALIAS, 0, RAM_ALIAS_SIZE)

    reg = gic.get("reg")
    if reg is None or len(reg.value) != 32:
        raise SystemExit("expected exactly two GIC reg entries")
    frame = RAM_ALIAS + frame_pa
    reg.value += u64s(frame, FRAME_SIZE)

    gic_phandle = gic.get("AAPL,phandle")
    if gic_phandle is None:
        raise SystemExit("GIC has no AAPL,phandle")
    pcie = Node(props=[
        prop("name", b"pcie\0"),
        prop("compatible", b"pcie,vmapple1\0"),
        prop("device_type", b"pci\0"),
        prop("AAPL,phandle", u32s(max(phandles(root)) + 1)),
        prop("#address-cells", u32s(3)),
        prop("#size-cells", u32s(2)),
        # ECAM is never dereferenced: the config accessors are redirected to the kext's emulator.
        prop("reg", u64s(frame, FRAME_SIZE)),
        prop("ranges", u32s(0x02000000) + u64s(PCI_WINDOW, RP1_XHCI_ARMIO, WINDOW_SIZE)),
        prop("bus-range", u32s(0, 8)),
        prop("dev-range", u32s(0, 0xFF)),
        prop("interrupt-base", u32s(0x40)),  # unused: resolvePCIInterrupt is redirected
        prop("msi-frame-index", u32s(2)),
        prop("device-interrupt-parent", gic_phandle.value),
    ])
    arm_io.children.append(pcie)


def frame_phys(frame_va: int, virt_base: int, phys_base: int) -> int:
    pa = frame_va - virt_base + phys_base
    if pa % FRAME_SIZE or not 0 < pa < RAM_ALIAS_SIZE:
        raise SystemExit(f"bad MSI frame PA {pa:#x}")
    return pa


def layout_frame_va(layout: Path) -> int:
    return int(json.loads(layout.read_text())["msi_frame_va"], 0)


def add_usb_to_blob(blob: bytes, frame_pa: int) -> bytes:
    root, end = parse(blob)
    if root.name() != "device-tree":
        raise SystemExit("no device tree")
    add_usb_nodes(root, frame_pa)
    return serialize(root) + blob[end:]  # keep the trailing bytes boot_args counts


def literal_addr(img: bytes, pc: int) -> int:
    w = struct.unpack_from("<I", img, pc)[0]
    if (w & 0xFF000000) != 0x58000000:
        raise SystemExit(f"no LDR literal at {pc:#x}")
    imm = (w >> 5) & 0x7FFFF
    return pc + (imm - (1 << 19) if imm & (1 << 18) else imm) * 4


def stage1_copies(img: bytes) -> dict[int, tuple[int, int]]:
    """dst PA -> (src literal, len literal) for each `ldr x11,=src; ..; ldr x1,=dst; ldr x2,=len`."""
    copies: dict[int, tuple[int, int]] = {}
    for pc in range(8, 0x200, 4):
        w, prev, nxt = (struct.unpack_from("<I", img, a)[0] for a in (pc, pc - 8, pc + 4))
        if ((w & 0xFF00001F) == 0x58000001 and (prev & 0xFF00001F) == 0x5800000B
                and (nxt & 0xFF00001F) == 0x58000002):
            dst = struct.unpack_from("<Q", img, literal_addr(img, pc))[0]
            copies.setdefault(dst, (literal_addr(img, pc - 8), literal_addr(img, pc + 4)))
    return copies


def boot_args_with_mode(cmdline: str, mode: str) -> str:
    """Set exactly one malum_usb=<mode>, replacing any earlier choice."""
    if mode not in USB_MODES:
        raise SystemExit(f"unknown USB mode {mode!r}; expected one of {', '.join(USB_MODES)}")
    words = [w for w in cmdline.split() if not w.startswith(BOOT_ARG_KEY)]
    return " ".join(words + [BOOT_ARG_KEY + mode])


def patch_image(img: bytes, frame_va: int, mode: str = "apple") -> bytes:
    copies = stage1_copies(img)
    for pa in (DT_PA, BA_PA, KC_PA):
        if pa not in copies:
            raise SystemExit(f"no stage1 copy to {pa:#x}")
    rd = lambda lit: struct.unpack_from("<Q", img, lit)[0]  # noqa: E731
    dt_src, dt_slot = rd(copies[DT_PA][0]), rd(copies[DT_PA][1])
    ba_src, ba_len = rd(copies[BA_PA][0]), rd(copies[BA_PA][1])
    kc_src, kc_len = rd(copies[KC_PA][0]), rd(copies[KC_PA][1])
    if ba_src != dt_src + dt_slot or kc_src != ba_src + ba_len or kc_src + kc_len != len(img):
        raise SystemExit("image is not laid out as DT | boot_args | kernelcache; for an image with a radio firmware "
                         "slot use malum_pack.py --apple-usb-layout")

    ba = bytearray(img[ba_src:ba_src + ba_len])
    virt_base, phys_base = struct.unpack_from("<QQ", ba, BA_VIRT_BASE)
    dt_len = struct.unpack_from("<I", ba, BA_DT_LEN)[0]
    frame_pa = frame_phys(frame_va, virt_base, phys_base)
    new_dt = add_usb_to_blob(img[dt_src:dt_src + dt_len], frame_pa)
    new_slot = (len(new_dt) + 63) & ~63
    if DT_PA + new_slot > BA_PA:
        raise SystemExit("device tree no longer fits below boot_args")

    struct.pack_into("<I", ba, BA_DT_LEN, len(new_dt))
    cmdline = ba[BA_CMDLINE:BA_CMDLINE + CMDLINE_LEN].split(b"\0")[0].decode()
    cmdline = boot_args_with_mode(cmdline, mode)
    if len(cmdline) >= CMDLINE_LEN:
        raise SystemExit("boot-args too long")
    ba[BA_CMDLINE:BA_CMDLINE + CMDLINE_LEN] = cmdline.encode().ljust(CMDLINE_LEN, b"\0")

    out = bytearray(img[:dt_src]) + new_dt + bytes(new_slot - len(new_dt)) + ba + img[kc_src:]
    delta = new_slot - dt_slot
    struct.pack_into("<Q", out, copies[DT_PA][1], new_slot)
    struct.pack_into("<Q", out, copies[BA_PA][0], ba_src + delta)
    struct.pack_into("<Q", out, copies[KC_PA][0], kc_src + delta)
    print(f"DT {dt_len:#x} -> {len(new_dt):#x} B (slot {dt_slot:#x} -> {new_slot:#x}); "
          f"MSI frame PA {frame_pa:#x}; boot-args: {cmdline}")
    return bytes(out)


def main() -> None:
    ap = argparse.ArgumentParser(description="Add Apple-USB device tree state to a raw Pi 5 boot image")
    ap.add_argument("image_in", type=Path)
    ap.add_argument("image_out", type=Path)
    ap.add_argument("--layout", type=Path, required=True, help="apple_usb.json from build_malum_kext.py --apple-usb")
    ap.add_argument("--usb-mode", choices=USB_MODES, default="apple",
                    help="malum_usb boot-arg value (default: apple, MSI-X interrupts)")
    args = ap.parse_args()
    frame_va = layout_frame_va(args.layout)
    args.image_out.write_bytes(patch_image(args.image_in.read_bytes(), frame_va, args.usb_mode))


if __name__ == "__main__":
    main()
