#!/usr/bin/env python3
"""Deterministic unit tests for core/kernel/appledt.py and core/kernel/nvram.py."""
from __future__ import annotations

import struct
import sys
import unittest
import zlib
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(Path(__file__).resolve().parent))
import source_tree  # noqa: E402,F401

import appledt  # noqa: E402
import nvram  # noqa: E402


def prop(name: str, value: bytes, placeholder: bool = False) -> bytes:
    length = len(value) | (appledt.PLACEHOLDER if placeholder else 0)
    return name.encode().ljust(32, b"\0") + struct.pack("<I", length) + value + bytes(-len(value) & 3)


def node(props: list[bytes], kids: list[bytes] = ()) -> bytes:
    return struct.pack("<2I", len(props), len(kids)) + b"".join(props) + b"".join(kids)


def sample_dt() -> bytes:
    uart = node([prop("name", b"uart0\0"), prop("reg", struct.pack("<2Q", 0x1000, 0x100))])
    dup = node([prop("name", b"cpu\0")])
    arm_io = node([prop("name", b"arm-io\0"), prop("ranges", bytes(24))], [uart, dup, dup])
    chosen = node([prop("name", b"chosen\0"),
                   prop("mac-address-wifi0", b"macaddr/wifiaddr\0", True),
                   prop("serial-number", b"syscfg/SrNm/0x20\0", True),
                   prop("unknown", b"syscfg/Mystery\0", True)])
    return node([prop("name", b"device-tree\0"), prop("compatible", b"VMA2MACOS\0x\0")], [arm_io, chosen])


class TestDeviceTree(unittest.TestCase):
    def test_pi5_timebase(self):
        from malum_pack import set_pi5_timebase

        cpus = [node([prop("name", f"cpu{i}\0".encode()), prop("clock-frequency", struct.pack("<Q", 2700000000)),
                      prop("fixed-frequency", struct.pack("<Q", 54000000))]) for i in range(4)]
        root = [prop("name", b"device-tree\0"), prop("clock-frequency", struct.pack("<I", 54000000))]
        for count in (3, 4):
            dt = appledt.DeviceTree(node(root, [node([prop("name", b"cpus\0")], cpus[:count])]))
            if count == 3:
                before = dt.serialize()
                with self.assertRaises(ValueError):
                    set_pi5_timebase(dt)
                self.assertEqual(dt.serialize(), before)
                continue
            set_pi5_timebase(dt)
            tree = appledt.DeviceTree(dt.serialize())
            self.assertEqual(tree.get("/device-tree", "clock-frequency"), struct.pack("<I", 24000000))
            for i in range(4):
                path = f"/device-tree/cpus/cpu{i}"
                self.assertEqual(tree.get(path, "clock-frequency"), struct.pack("<Q", 2700000000))
                for name in ("timebase-frequency", "fixed-frequency"):
                    self.assertEqual(tree.get(path, name), struct.pack("<Q", 24000000))

    def test_v3d_device_tree(self):
        from malum_pack import add_v3d_node

        gic = node([prop("name", b"gic\0"), prop("AAPL,phandle", b"bad")])
        bus = node([prop("name", b"arm-io\0")], [gic])
        dt = appledt.DeviceTree(node([prop("name", b"device-tree\0")], [bus]))
        with self.assertRaises(ValueError):
            add_v3d_node(dt)
        dt.set_u32("/device-tree/arm-io/gic", "AAPL,phandle", 17)
        add_v3d_node(dt)
        gpu = "/device-tree/arm-io/v3d"
        tree = appledt.DeviceTree(dt.serialize())
        self.assertEqual(tree.get(gpu, "compatible"), b"malum,pi5-v3d\0")
        self.assertEqual(tree.get(gpu, "interrupt-parent"), struct.pack("<I", 17))
        self.assertEqual(tree.get(gpu, "interrupts"), struct.pack("<4I", 282, 1, 281, 1))
        self.assertEqual(tree.get(gpu, "reg"), struct.pack("<4Q", 0x2000000, 0x4000, 0x2008000, 0x6000))
        with self.assertRaises(ValueError):
            add_v3d_node(tree)

    def test_bluetooth_uart_device_tree(self):
        from malum_pack import add_bt_uart_node

        gic = node([prop("name", b"gic\0"), prop("AAPL,phandle", struct.pack("<I", 17))])
        bus = node([prop("name", b"arm-io\0")], [gic])
        dt = appledt.DeviceTree(node([prop("name", b"device-tree\0")], [bus]))
        add_bt_uart_node(dt)
        tree = appledt.DeviceTree(dt.serialize())
        uart = "/device-tree/arm-io/bt-uart"
        # 0x10_7d50_c000 behind the 0x10_0000_0000 bus window; GIC SPI 276 is INTID 308, level-triggered.
        self.assertEqual(tree.get(uart, "reg"), struct.pack("<QQ", 0x7d50c000, 0x20))
        self.assertEqual(tree.get(uart, "interrupts"), struct.pack("<II", 308, 1))
        self.assertEqual(tree.get(uart, "interrupt-parent"), struct.pack("<I", 17))
        with self.assertRaises(ValueError):
            add_bt_uart_node(tree)

    def test_watchdog_device_tree(self):
        from malum_pack import add_watchdog_node

        gic = node([prop("name", b"gic\0"), prop("AAPL,phandle", struct.pack("<I", 17))])
        bus = node([prop("name", b"arm-io\0")], [gic])
        dt = appledt.DeviceTree(node([prop("name", b"device-tree\0")], [bus]))
        add_watchdog_node(dt)
        tree = appledt.DeviceTree(dt.serialize())
        path = "/device-tree/arm-io/watchdog"
        # The power manager, then the system timer; its channel 3 is GIC SPI 67, INTID 99, level-triggered.
        self.assertEqual(tree.get(path, "reg"), struct.pack("<4Q", 0x7d200000, 0x28, 0x7c003000, 0x1c))
        self.assertEqual(tree.get(path, "interrupts"), struct.pack("<II", 99, 1))
        self.assertEqual(tree.get(path, "interrupt-parent"), struct.pack("<I", 17))
        with self.assertRaises(ValueError):
            add_watchdog_node(tree)

    def test_sd_card_device_tree(self):
        from malum_pack import add_sd_card_node

        gic = node([prop("name", b"gic\0"), prop("AAPL,phandle", struct.pack("<I", 17))])
        bus = node([prop("name", b"arm-io\0")], [gic])
        dt = appledt.DeviceTree(node([prop("name", b"device-tree\0")], [bus]))
        add_sd_card_node(dt)
        tree = appledt.DeviceTree(dt.serialize())
        card = "/device-tree/arm-io/sd-card"
        # 0x10_00ff_f000 behind the 0x10_0000_0000 bus window; GIC SPI 273 is INTID 305, level-triggered.
        self.assertEqual(tree.get(card, "reg"), struct.pack("<QQ", 0xfff000, 0x600))
        self.assertEqual(tree.get(card, "interrupts"), struct.pack("<II", 305, 1))
        self.assertEqual(tree.get(card, "interrupt-parent"), struct.pack("<I", 17))
        with self.assertRaises(ValueError):
            add_sd_card_node(tree)

    def test_nvme_msi_device_tree(self):
        from malum_pack import add_nvme_msi_node

        gic = node([prop("name", b"gic\0"), prop("AAPL,phandle", struct.pack("<I", 17))])
        bus = node([prop("name", b"arm-io\0")], [gic])
        dt = appledt.DeviceTree(node([prop("name", b"device-tree\0")], [bus]))
        add_nvme_msi_node(dt)
        tree = appledt.DeviceTree(dt.serialize())
        mip = "/device-tree/arm-io/nvme-msi"
        self.assertEqual(tree.get(mip, "reg"), struct.pack("<QQ", 0x131000, 0xc0))
        self.assertEqual(tree.get(mip, "interrupts"), struct.pack("<II", 287, 0))
        self.assertEqual(tree.get(mip, "interrupt-parent"), struct.pack("<I", 17))
        with self.assertRaises(ValueError):
            add_nvme_msi_node(tree)

    def test_drop_product_util(self):
        from malum_pack import drop_product_util

        util = node([prop("name", b"util\0"), prop("regions", bytes(84))], [node([prop("name", b"part\0")])])
        usb = node([prop("name", b"usb-device\0")])
        product = node([prop("name", b"product\0"), prop("product-name", b"x\0")], [usb, util])
        dt = appledt.DeviceTree(node([prop("name", b"device-tree\0")], [product]))
        self.assertIn("/device-tree/product/util/part", dt.nodes)
        self.assertTrue(drop_product_util(dt))
        tree = appledt.DeviceTree(dt.serialize())
        self.assertEqual(tree.children["/device-tree/product"], ["/device-tree/product/usb-device"])
        self.assertFalse(any(p.startswith("/device-tree/product/util") for p in tree.nodes))
        self.assertEqual(tree.get("/device-tree/product", "product-name"), b"x\0")
        self.assertFalse(drop_product_util(tree))

    def test_debug_ack_timeout(self):
        from malum_pack import set_debug_ack_timeout

        timeouts = node([prop("name", b"machine-timeouts\0"), prop("debug-ack-scale", bytes(4))])
        chosen = node([prop("name", b"chosen\0")])
        dt = appledt.DeviceTree(node([prop("name", b"device-tree\0")], [timeouts, chosen]))
        set_debug_ack_timeout(dt)
        set_debug_ack_timeout(dt)  # idempotent: one node, same values
        tree = appledt.DeviceTree(dt.serialize())
        path = "/device-tree/chosen/machine-timeouts"
        self.assertEqual(tree.children["/device-tree/chosen"], [path])
        self.assertEqual(tree.get(path, "name"), b"machine-timeouts\0")
        self.assertEqual(tree.get(path, "debug-ack"), struct.pack("<Q", 10**12))  # 1 s in picoseconds
        self.assertEqual(tree.get(path, "debug-ack-scale"), struct.pack("<I", 1))
        self.assertEqual(tree.get("/device-tree/machine-timeouts", "debug-ack-scale"), bytes(4))

    def test_panic_region_layout(self):
        import malum_pack as mp

        self.assertEqual(mp.PANIC_SIZE, 0x100000)
        for mem_gb, mem_size in mp.MEM_PROFILES.items():
            fb_pa = mp.PHYS_BASE + mem_size - mp.FB_RESERVE
            panic_pa, managed, dram = mp.panic_region_layout(mem_size)
            self.assertEqual(panic_pa % 0x4000, 0)
            self.assertEqual(panic_pa + mp.PANIC_SIZE, fb_pa)  # directly below the fallback framebuffer
            self.assertEqual(mp.PHYS_BASE + managed, panic_pa)  # VM-managed RAM ends where it starts
            self.assertEqual(dram, mem_size - mp.FB_RESERVE)  # dram-size is unchanged by the carve-out
            self.assertGreater(panic_pa, mp.RD_PA)
            self.assertLess(mp.PHYS_BASE + mem_size, (mem_gb + 1) << 30)  # inside a 4, 8 or 16 GB board's RAM
        with self.assertRaises(ValueError):
            mp.panic_region_layout(mp.MEM_SIZE, mp.FB_RESERVE + 0x1000)

    def test_panic_region_device_tree(self):
        import malum_pack as mp

        pram = node([prop("name", b"pram\0"), prop("reg", bytes(16)), prop("device_type", b"pram\0")])
        chosen = node([prop("name", b"chosen\0")])
        dt = appledt.DeviceTree(node([prop("name", b"device-tree\0")], [chosen, pram]))
        panic_pa, _, _ = mp.panic_region_layout(0x1BC000000)
        mp.set_panic_region(dt, panic_pa)
        tree = appledt.DeviceTree(dt.serialize())
        self.assertEqual(tree.get("/device-tree/pram", "reg"), struct.pack("<QQ", 0x1FEA04000, 0x100000))
        self.assertEqual(tree.get("/device-tree/chosen", "embedded-panic-log-size"), struct.pack("<I", 0x100000))
        no_pram = appledt.DeviceTree(node([prop("name", b"device-tree\0")], [chosen]))
        with self.assertRaises(KeyError):
            mp.set_panic_region(no_pram, panic_pa)

    def test_round_trip_is_identical(self) -> None:
        blob = sample_dt()
        self.assertEqual(appledt.DeviceTree(blob).serialize(), blob)

    def test_paths_and_duplicate_names(self) -> None:
        dt = appledt.DeviceTree(sample_dt())
        self.assertEqual(dt.root, "/device-tree")
        self.assertEqual(dt.children["/device-tree/arm-io"],
                         ["/device-tree/arm-io/uart0", "/device-tree/arm-io/cpu", "/device-tree/arm-io/cpu#2"])
        self.assertEqual(dt.get("/device-tree/arm-io/uart0", "reg"), struct.pack("<2Q", 0x1000, 0x100))

    def test_edits_survive_serialization(self) -> None:
        dt = appledt.DeviceTree(sample_dt())
        dt.set_u32("/device-tree", "clock-frequency", 54000000)
        dt.put_u64("/device-tree/chosen", "dram-base", 0x42F04000)
        dt.set("/device-tree/arm-io/uart0", "reg", b"\1\2\3")  # unaligned value gets padded
        del dt.nodes["/device-tree/arm-io/cpu#2"]
        dt.children["/device-tree/arm-io"].remove("/device-tree/arm-io/cpu#2")
        again = appledt.DeviceTree(dt.serialize())
        self.assertEqual(again.get("/device-tree", "clock-frequency"), struct.pack("<I", 54000000))
        self.assertEqual(again.get("/device-tree/chosen", "dram-base"), struct.pack("<Q", 0x42F04000))
        self.assertEqual(again.get("/device-tree/arm-io/uart0", "reg"), b"\1\2\3")
        self.assertEqual(len(again.children["/device-tree/arm-io"]), 2)

    def test_serialize_indexed_matches_serialize(self) -> None:
        dt = appledt.DeviceTree(sample_dt())
        dt.put("/device-tree/chosen", "firmware-fdt", bytes(16))
        out, offs = dt.serialize_indexed()
        self.assertEqual(out, dt.serialize())
        off, length = offs["/device-tree/chosen/firmware-fdt"]
        self.assertEqual(off % 4, 0)
        self.assertEqual(length, 16)
        self.assertEqual(out[off : off + length], bytes(16))

    def test_set_on_missing_node_fails(self) -> None:
        with self.assertRaises(KeyError):
            appledt.DeviceTree(sample_dt()).set("/device-tree/nope", "x", b"")

    def test_resolve_placeholders(self) -> None:
        dt = appledt.DeviceTree(sample_dt())
        log = dt.resolve_placeholders()
        chosen = dt.nodes["/device-tree/chosen"]
        self.assertEqual(chosen["mac-address-wifi0"].value, bytes(6))
        self.assertEqual(chosen["serial-number"].value, bytes(0x20))
        self.assertNotIn("unknown", chosen)
        self.assertEqual(len(log), 3)
        self.assertFalse(any(p.placeholder for props in dt.nodes.values() for p in props.values()))

    def test_rejects_truncated(self) -> None:
        with self.assertRaises(ValueError):
            appledt.DeviceTree(sample_dt()[:-5])


class TestNvram(unittest.TestCase):
    spec = nvram.NVRAMBootSpec(format="chrp-v2", bank_size=0x4000, bank_count=1, common_end=0x2000)

    def test_layout_and_adler(self) -> None:
        bank = nvram.empty_bank(self.spec)
        self.assertEqual(len(bank), 0x4000)
        self.assertEqual(bank[4:16].rstrip(b"\0"), b"2nvram")
        self.assertEqual(struct.unpack_from("<H", bank, 2)[0], 2)  # 32-byte header partition
        self.assertEqual(bank[0x20 + 4 : 0x30].rstrip(b"\0"), b"2common")
        self.assertEqual(struct.unpack_from("<H", bank, 0x22)[0], (0x2000 - 0x20) // 16)
        self.assertEqual(bank[0x2000 + 4 : 0x2010].rstrip(b"\0"), b"2system")
        self.assertEqual(struct.unpack_from("<H", bank, 0x2002)[0], 0x2000 // 16)
        self.assertEqual(struct.unpack_from("<I", bank, 20)[0], 1)
        self.assertEqual(struct.unpack_from("<I", bank, 16)[0], zlib.adler32(bank[20:]))

    def test_header_checksums_verify(self) -> None:
        bank = nvram.empty_bank(self.spec)
        for off in (0, 0x20, 0x2000):
            self.assertEqual(bank[off + 1], nvram.chrp_checksum(bank[off : off + 16]))

    def test_checksum_end_around_carry(self) -> None:
        self.assertEqual(nvram.chrp_checksum(bytes([0xFF, 0, 0x02]) + bytes(13)), 0x02)

    def test_v1_names_and_bad_specs(self) -> None:
        self.assertEqual(nvram.empty_bank(nvram.NVRAMBootSpec(format="chrp-v1"))[4:9], b"nvram")
        with self.assertRaises(ValueError):
            nvram.empty_bank(nvram.NVRAMBootSpec(format="v3"))
        with self.assertRaises(ValueError):
            nvram.empty_bank(nvram.NVRAMBootSpec(common_end=0x4000))


if __name__ == "__main__":
    unittest.main()
