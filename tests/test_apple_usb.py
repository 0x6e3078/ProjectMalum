#!/usr/bin/env python3
"""Host tests for the Apple-USB boot image and kernelcache patch tools (apple_usb_*.py), plus the
C++ bridge, xHCI handoff and RP1 MSI-X router (tests/apple_usb_driver.cpp)."""
from __future__ import annotations

import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

REPO_ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(Path(__file__).resolve().parent))
import source_tree  # noqa: E402

import apple_usb_dt as dt  # noqa: E402
import apple_usb_patches as patches  # noqa: E402

VIRT_BASE, PHYS_BASE = 0xFFFFFE0006F04000, 0x42F04000


def node(name: str, props: dict[str, bytes], children: list[dt.Node] | None = None) -> dt.Node:
    n = dt.Node(props=[dt.prop("name", name.encode() + b"\0")] + [dt.prop(k, v) for k, v in props.items()])
    n.children = children or []
    return n


def sample_tree() -> dt.Node:
    gic = node("gic", {
        "AAPL,phandle": dt.u32s(0x39),
        "reg": dt.u64s(0x7FFF9000, 0x1000, 0x7FFFA000, 0x2000),
    })
    arm_io = node("arm-io", {"ranges": dt.u64s(0, 0x10_0000_0000, 0x10_0000_0000)}, [gic])
    return node("device-tree", {"AAPL,phandle": dt.u32s(1)}, [arm_io, node("chosen", {"AAPL,phandle": dt.u32s(4)})])


def ldr_literal(rt: int, pc: int, lit: int) -> int:
    return 0x58000000 | (((lit - pc) // 4) << 5) | rt


def sample_image(tree: dt.Node) -> bytes:
    """stage1 with DT/BA/KC copy triplets, then DT | boot_args | kernelcache."""
    blob = dt.serialize(tree) + b"\0" * 4
    dt_slot = (len(blob) + 63) & ~63
    dt_src, ba_len, kc = 0x1000, 0x1000, b"KC" * 0x80
    ba = bytearray(ba_len)
    struct.pack_into("<QQ", ba, dt.BA_VIRT_BASE, VIRT_BASE, PHYS_BASE)
    struct.pack_into("<I", ba, dt.BA_DT_LEN, len(blob))
    ba[dt.BA_CMDLINE:dt.BA_CMDLINE + 4] = b"-v x"

    img = bytearray(dt_src)
    lits = 0x200
    regions = ((dt.DT_PA, dt_src, dt_slot), (dt.BA_PA, dt_src + dt_slot, ba_len),
               (dt.KC_PA, dt_src + dt_slot + ba_len, len(kc)))
    for i, (pa, src, length) in enumerate(regions):
        pc, lit = 0x10 + i * 0x20, lits + i * 0x18
        struct.pack_into("<IIII", img, pc, ldr_literal(11, pc, lit), 0xD503201F,
                         ldr_literal(1, pc + 8, lit + 8), ldr_literal(2, pc + 12, lit + 16))
        struct.pack_into("<QQQ", img, lit, src, pa, length)
    return bytes(img + blob + bytes(dt_slot - len(blob)) + ba + kc)


class TestAppleUsbDt(unittest.TestCase):
    def test_round_trip(self) -> None:
        tree = sample_tree()
        blob = dt.serialize(tree)
        parsed, end = dt.parse(blob)
        self.assertEqual(end, len(blob))
        self.assertEqual(dt.serialize(parsed), blob)

    def test_patch_image(self) -> None:
        frame_va = VIRT_BASE + 0x1F_E000 + 0x100000
        out = dt.patch_image(sample_image(sample_tree()), frame_va)
        copies = dt.stage1_copies(out)
        rd = lambda lit: struct.unpack_from("<Q", out, lit)[0]  # noqa: E731
        dt_src, dt_slot = rd(copies[dt.DT_PA][0]), rd(copies[dt.DT_PA][1])
        ba_src, kc_src = rd(copies[dt.BA_PA][0]), rd(copies[dt.KC_PA][0])
        self.assertEqual(ba_src, dt_src + dt_slot)
        self.assertEqual(out[kc_src:], b"KC" * 0x80)

        ba = out[ba_src:ba_src + 0x1000]
        root, _ = dt.parse(out[dt_src:dt_src + struct.unpack_from("<I", ba, dt.BA_DT_LEN)[0]])
        arm_io = root.child("arm-io")
        frame = dt.RAM_ALIAS + frame_va - VIRT_BASE + PHYS_BASE
        self.assertEqual(arm_io.get("ranges").value[24:], dt.u64s(dt.RAM_ALIAS, 0, dt.RAM_ALIAS_SIZE))
        self.assertEqual(arm_io.child("gic").get("reg").value[32:], dt.u64s(frame, 0x1000))
        pcie = arm_io.child("pcie")
        self.assertEqual(pcie.get("compatible").value, b"pcie,vmapple1\0")
        self.assertEqual(pcie.get("AAPL,phandle").value, dt.u32s(0x3A))
        self.assertEqual(pcie.get("device-interrupt-parent").value, dt.u32s(0x39))
        self.assertEqual(pcie.get("ranges").value,
                         dt.u32s(0x02000000) + dt.u64s(0x40000000, 0x0C_0020_0000, 0x200000))
        self.assertIn(b"-v x malum_usb=apple\0", ba)

    def test_refuses_image_with_radio_slot(self) -> None:
        with self.assertRaisesRegex(SystemExit, "--apple-usb-layout"):
            dt.patch_image(sample_image(sample_tree()) + bytes(64), VIRT_BASE + 0x200000)

    def test_pack_adds_bridge_and_reindexes(self) -> None:
        import malum_pack
        from appledt import DeviceTree
        tree = sample_tree()
        tree.child("chosen").props.append(dt.prop("firmware-fdt", b"F" * 16))
        before = DeviceTree(dt.serialize(tree))
        with tempfile.TemporaryDirectory() as tmp:
            layout = Path(tmp) / "apple_usb.json"
            layout.write_text('{"msi_frame_va": "%#x"}' % (malum_pack.VIRT_BASE + 0x200000))
            after = malum_pack.add_apple_usb(before, layout)
        blob, offs = after.serialize_indexed()
        off, size = offs["/device-tree/chosen/firmware-fdt"]
        self.assertGreater(off, before.serialize_indexed()[1]["/device-tree/chosen/firmware-fdt"][0])
        self.assertEqual(blob[off:off + size], b"F" * 16)
        root, _ = dt.parse(blob)
        self.assertIsNotNone(root.child("arm-io").child("pcie"))
        frame = dt.RAM_ALIAS + malum_pack.PHYS_BASE + 0x200000
        self.assertEqual(root.child("arm-io").child("gic").get("reg").value[32:], dt.u64s(frame, 0x1000))

    def test_refuses_second_run(self) -> None:
        once = dt.patch_image(sample_image(sample_tree()), VIRT_BASE + 0x200000)
        with self.assertRaises(SystemExit):
            dt.patch_image(once, VIRT_BASE + 0x200000)

    def test_usb_mode(self) -> None:
        self.assertEqual(dt.boot_args_with_mode("-v x", "apple"), "-v x malum_usb=apple")
        self.assertEqual(dt.boot_args_with_mode("malum_usb=apple -v", "apple-poll"), "-v malum_usb=apple-poll")
        with self.assertRaises(SystemExit):
            dt.boot_args_with_mode("-v", "malum")
        out = dt.patch_image(sample_image(sample_tree()), VIRT_BASE + 0x200000, "apple-poll")
        self.assertIn(b"-v x malum_usb=apple-poll\0", out)


class TestAppleUsbHost(unittest.TestCase):
    """C++ host cases for the bridge, xHCI handoff and RP1 MSI-X router (tests/apple_usb_driver.cpp)."""

    @classmethod
    def setUpClass(cls) -> None:
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            raise unittest.SkipTest("no host C++ compiler")
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        cls.exe = Path(tmp.name) / "apple_usb_driver"
        subprocess.run([cxx, "-std=c++20", "-O2", "-Wall", "-Wextra", "-Werror", *source_tree.KEXT.includes,
                        str(REPO_ROOT / "tests" / "apple_usb_driver.cpp"), "-o", str(cls.exe)], check=True)

    def run_case(self, name: str) -> None:
        subprocess.run([str(self.exe), name], check=True)

    def test_bridge(self) -> None:
        self.run_case("bridge")

    def test_probe(self) -> None:
        self.run_case("probe")

    def test_handoff(self) -> None:
        self.run_case("handoff")

    def test_message_window(self) -> None:
        self.run_case("message_window")

    def test_msix_routing(self) -> None:
        self.run_case("msix_routing")


class TestAppleUsbPatches(unittest.TestCase):
    def test_branch_encoding(self) -> None:
        for pc, target in ((0x1000, 0x2000), (0x8000000, 0x10), (0x10, 0x7FFFFFC)):
            self.assertEqual(patches.b_target(pc, patches.enc_b(pc, target)), target)
        with self.assertRaises(ValueError):
            patches.enc_b(0, 1 << 28)

    def test_coherent_controller_gets_only_the_bridge(self) -> None:
        sites = {p.target: patches.VIRT_BASE + 0x100 + 4 * i for i, p in enumerate(patches.BRANCH_PATCHES)}
        syms = sites | {patches.RESOLVE_LEGACY: 0, patches.SET_DEVICE_INTERRUPTS: 0}
        ref = bytearray(0x1000)
        for p in patches.BRANCH_PATCHES:
            struct.pack_into("<I", ref, sites[p.target] - patches.VIRT_BASE, p.expected[0])
        hooks = {name: patches.VIRT_BASE + 0x800 + 4 * i for i, name in enumerate(sorted(patches.BRIDGE_HOOKS))}
        kc = bytearray(ref)
        with mock.patch.multiple(patches, check_iodmacommand_layout=mock.DEFAULT, check_pcidevice_layout=mock.DEFAULT,
                                 check_perfop_noop=mock.DEFAULT):
            patches.apply(kc, bytes(ref), syms, sites[patches.SET_SPECIFICATION], hooks, 0, 1 << 64, coherent=True)
            with self.assertRaises(KeyError):  # without the option it wants all hooks
                patches.apply(bytearray(ref), bytes(ref), syms, sites[patches.SET_SPECIFICATION], hooks, 0, 1 << 64)
        for p in patches.BRANCH_PATCHES:
            site = sites[p.target]
            self.assertEqual(patches.b_target(site, patches.u32(kc, site)), hooks.get(p.hook), p.hook)

    def test_got_slots(self) -> None:
        kc = bytearray(0x4000)
        entry_hdr, got_addr = 0x1000, patches.VIRT_BASE + 0x3000
        name = b"com.example.kext\0"
        fileset = struct.pack("<IIQQII", patches.LC_FILESET_ENTRY, 32 + len(name), patches.VIRT_BASE + entry_hdr, 0,
                              32, 0) + name
        struct.pack_into("<IIIIII", kc, 0, 0xFEEDFACF, 0, 0, 0, 1, len(fileset))
        kc[32:32 + len(fileset)] = fileset
        sect = b"__auth_got".ljust(16, b"\0") + b"__DATA_CONST".ljust(16, b"\0") + struct.pack(
            "<QQIIIIIIII", got_addr, 24, 0, 0, 0, 0, 0, 0, 0, 0)
        seg = struct.pack("<II16sQQQQIIII", patches.LC_SEGMENT_64, 72 + 80, b"__DATA_CONST", 0, 0, 0, 0, 0, 0, 1, 0)
        struct.pack_into("<IIIIII", kc, entry_hdr, 0xFEEDFACF, 0, 0, 0, 1, len(seg) + len(sect))
        kc[entry_hdr + 32:entry_hdr + 32 + len(seg) + len(sect)] = seg + sect
        self.assertEqual(patches.got_slots(kc, "com.example.kext"), [got_addr, got_addr + 8, got_addr + 16])
        with self.assertRaises(KeyError):
            patches.got_slots(kc, "com.example.missing")


if __name__ == "__main__":
    unittest.main()
