# SPDX-License-Identifier: MIT
"""Host tests for RK3588 boot-time RAM detection (drivers/experimental/rk3588/boot/rk3588_ram.c).

Exercises synthetic firmware FDTs for 4, 8, 16, and 32 GB boards (16 GB banks from the logged board;
4, 8, and 32 GB bank ends are explicit guesses), broken/fuzzed FDTs under ASan/UBSan, Apple
DeviceTree + boot_args patching without stray writes, and verifies Orange Pi 5 Plus stays fixed.
"""
from __future__ import annotations

import dataclasses
import random
import re
import runpy
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
BOOT_DIR = ROOT / "drivers/experimental/rk3588/boot"
sys.path.insert(0, str(ROOT / "tests"))
sys.path.insert(0, str(BOOT_DIR))
import rk3588_boot_data as data  # noqa: E402
import rk3588_pack as pack  # noqa: E402
from appledt import DeviceTree  # noqa: E402

FDT_BEGIN_NODE, FDT_END_NODE, FDT_PROP, FDT_NOP, FDT_END = 1, 2, 3, 4, 9


def _pad4(b: bytes) -> bytes:
    return b + bytes(-len(b) % 4)


def build_fdt(
    nodes: list,
    *,
    root_props: list[tuple[bytes, bytes]] | None = None,
    memreserve: list[tuple[int, int]] = (),
    nops: bool = False,
) -> bytes:
    """Build a flattened device tree (v17) with explicit root properties and optional memreserve entries."""
    if root_props is None:
        root_props = [(b"#address-cells", struct.pack(">I", 2)), (b"#size-cells", struct.pack(">I", 2))]
    strings = bytearray()
    offsets: dict[bytes, int] = {}

    def name_off(name: bytes) -> int:
        if name not in offsets:
            offsets[name] = len(strings)
            strings.extend(name + b"\0")
        return offsets[name]

    def emit(name: bytes, props: list, children: list) -> bytes:
        out = struct.pack(">I", FDT_BEGIN_NODE) + _pad4(name + b"\0")
        for prop, value in props:
            if nops:
                out += struct.pack(">I", FDT_NOP)
            out += struct.pack(">III", FDT_PROP, len(value), name_off(prop)) + _pad4(value)
        for child in children:
            out += emit(*child)
        return out + struct.pack(">I", FDT_END_NODE)

    body = emit(b"", root_props, nodes) + struct.pack(">I", FDT_END)
    rsv = b"".join(struct.pack(">QQ", s, e - s) for s, e in memreserve) + bytes(16)
    off_rsv = 40
    off_struct = off_rsv + len(rsv)
    off_strings = off_struct + len(body)
    total = off_strings + len(strings)
    header = struct.pack(">10I", 0xD00DFEED, total, off_struct, off_strings, off_rsv, 17, 16, 0,
                         len(strings), len(body))
    return header + rsv + body + bytes(strings)

SOURCE = BOOT_DIR / "rk3588_ram.c"

OK = 0
NO_FDT = 1
BAD_FDT = 2
NO_MEMORY = 3
OVERLAP_BANKS = 4
BAD_RESERVED = 5
EL2_UNCOVERED = 6
TOO_LITTLE = 7
IMAGE_OVERLAP = 8
BAD_PACKED_LAYOUT = 9
BANK_TOO_HIGH = 10

DRIVER = r"""
#include "rk3588_ram.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Modes:
 *   select: stdin records <plan(192B), image_base(u64), image_bytes(u64), misalign(u32), fdt_len(u32), fdt[fdt_len]>
 *           stdout: <err> <is_high> <phys_base> <mem_size> <delta> <entry_pa> <ba_pa> <dt_pa> <bank_end>
 *   patch:  stdin single <plan(192B), choice(64B), dt_len(u32), dt[dt_len], ba[4096]>
 *           stdout: <err> <stray_ba> <patched_dt_hex> <ba_1> <ba_2> <ba_3> <ba_4> <ba_0x60> <ba_0x478>
 */
static int run_select(void) {
    struct rk3588_ram_plan plan;
    uint64_t image_base, image_bytes;
    uint32_t misalign, fdt_len;
    while (fread(&plan, sizeof plan, 1, stdin) == 1) {
        if (fread(&image_base, 8, 1, stdin) != 1 || fread(&image_bytes, 8, 1, stdin) != 1 ||
            fread(&misalign, 4, 1, stdin) != 1 || fread(&fdt_len, 4, 1, stdin) != 1)
            return 2;
        uint8_t *raw = NULL;
        const uint8_t *fdt = NULL;
        if (fdt_len > 0) {
            raw = malloc(fdt_len + 16u);
            if (!raw) return 2;
            uint8_t *aligned = (uint8_t *)(((uintptr_t)raw + 7u) & ~(uintptr_t)7u);
            fdt = aligned + (misalign & 7u);
            if (fread((void *)fdt, 1, fdt_len, stdin) != fdt_len) {
                free(raw);
                return 2;
            }
        } else if (misalign) {
            raw = malloc(16u);
            if (!raw) return 2;
            fdt = (const uint8_t *)(((uintptr_t)raw + 7u) & ~(uintptr_t)7u) + (misalign & 7u);
        }
        struct rk3588_ram_choice choice;
        memset(&choice, 0xaa, sizeof choice);
        const int err = rk3588_ram_select(&plan, fdt, fdt_len ? (uint64_t)fdt_len : (uint64_t)RK3588_FDT_MAX,
                                          image_base, image_bytes, &choice);
        if (err == RK3588_RAM_OK) {
            printf("%d %u %llu %llu %llu %llu %llu %llu %llu\n", err, choice.is_high,
                   (unsigned long long)choice.phys_base, (unsigned long long)choice.mem_size,
                   (unsigned long long)choice.delta, (unsigned long long)choice.kernel_entry_pa,
                   (unsigned long long)choice.boot_args_pa, (unsigned long long)choice.dt_pa,
                   (unsigned long long)choice.bank_end);
        } else {
            printf("%d 0 0 0 0 0 0 0 0\n", err);
        }
        free(raw);
    }
    return 0;
}

static int run_patch(void) {
    struct rk3588_ram_plan plan;
    struct rk3588_ram_choice choice;
    uint32_t dt_len;
    uint64_t ba[512];
    uint64_t ba_orig[512];
    if (fread(&plan, sizeof plan, 1, stdin) != 1 || fread(&choice, sizeof choice, 1, stdin) != 1 ||
        fread(&dt_len, 4, 1, stdin) != 1)
        return 2;
    uint8_t *dt = calloc(dt_len + 16u, 1);
    uint8_t *dt_orig = calloc(dt_len + 16u, 1);
    if (!dt || !dt_orig) return 2;
    if (fread(dt, 1, dt_len, stdin) != dt_len || fread(ba, 1, sizeof ba, stdin) != sizeof ba) return 2;
    memcpy(dt_orig, dt, dt_len);
    memcpy(ba_orig, ba, sizeof ba);
    const int err = rk3588_ram_patch(&plan, &choice, dt, ba);
    /* Verify no unexpected boot_args words changed. */
    int stray_ba = 0;
    for (unsigned i = 0; i < 512u; ++i) {
        if (err == RK3588_RAM_OK && (i == 2u || i == 3u || i == 4u || i == 0x478u / 8u)) continue;
        if (ba[i] != ba_orig[i]) stray_ba = 1;
    }
    /* Verify no unexpected DT bytes changed. */
    int stray_dt = 0;
    for (uint32_t i = 0; i < dt_len; ++i) {
        if (err == RK3588_RAM_OK) {
            if (i >= plan.dt_dram_base && i < plan.dt_dram_base + 8u) continue;
            if (i >= plan.dt_dram_size && i < plan.dt_dram_size + 8u) continue;
            if (i >= plan.dt_memory && i < plan.dt_memory + 16u) continue;
            if (i >= plan.dt_trustcache && i < plan.dt_trustcache + 8u) continue;
            if (plan.dt_gpu && i >= plan.dt_gpu && i < plan.dt_gpu + 16u) continue;
            if (plan.dt_usb_pcie && i >= plan.dt_usb_pcie && i < plan.dt_usb_pcie + 8u) continue;
            if (plan.dt_usb_gic && i >= plan.dt_usb_gic && i < plan.dt_usb_gic + 8u) continue;
            if (plan.has_ramdisk && i >= plan.dt_ramdisk && i < plan.dt_ramdisk + 8u) continue;
        }
        if (dt[i] != dt_orig[i]) stray_dt = 1;
    }
    printf("%d %d %d %llu %llu %llu %llu %llu %llu\n", err, stray_ba, stray_dt,
           (unsigned long long)ba[1], (unsigned long long)ba[2], (unsigned long long)ba[3],
           (unsigned long long)ba[4], (unsigned long long)ba[0x60 / 8], (unsigned long long)ba[0x478 / 8]);
    if (fwrite(dt, 1, dt_len, stderr) != dt_len) return 2;
    free(dt);
    free(dt_orig);
    return 0;
}

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    if (strcmp(argv[1], "select") == 0) return run_select();
    if (strcmp(argv[1], "patch") == 0) return run_patch();
    if (strcmp(argv[1], "errors") == 0) {
        for (int e = 0; e <= RK3588_RAM_BANK_TOO_HIGH + 1; ++e) {
            const char *s = rk3588_ram_error_text(e);
            if (!s || !s[0]) return 3;
            printf("%d:%s\n", e, s);
        }
        return 0;
    }
    return 2;
}
"""


def cells(*ranges: tuple[int, int]) -> bytes:
    return b"".join(struct.pack(">QQ", start, end - start) for start, end in ranges)


def fdt_tree(
    banks: list[tuple[int, int]],
    *,
    reserved: list[tuple[int, int]] = (),
    memreserve: list[tuple[int, int]] = (),
    extra_rsv_children: list = (),
    extra_nodes: list = (),
    root_cells: tuple[int, int] = (2, 2),
    rsv_cells: tuple[int, int] = (2, 2),
    mem_status: bytes | None = None,
) -> bytes:
    root_props = [
        (b"#address-cells", struct.pack(">I", root_cells[0])),
        (b"#size-cells", struct.pack(">I", root_cells[1])),
    ]
    rsv_children = [
        (b"r@%x" % i, [(b"reg", cells(r))], []) for i, r in enumerate(reserved)
    ] + list(extra_rsv_children)
    nodes = []
    if rsv_children or rsv_cells != (2, 2):
        rsv_props = [
            (b"#address-cells", struct.pack(">I", rsv_cells[0])),
            (b"#size-cells", struct.pack(">I", rsv_cells[1])),
        ]
        nodes.append((b"reserved-memory", rsv_props, rsv_children))
    if banks is not None:
        mem_props = [(b"device_type", b"memory\0"), (b"reg", cells(*banks))]
        if mem_status is not None:
            mem_props.append((b"status", mem_status))
        nodes.append((b"memory@0", mem_props, []))
    nodes.extend(extra_nodes)
    return build_fdt(nodes, root_props=root_props, memreserve=memreserve)


def synthetic_apple_dt() -> bytes:
    """Minimal MIT-constructed Apple flattened DeviceTree covering every node rk3588_boot_data touches."""
    def emit_node(name: str, props: list[tuple[str, bytes]], children: list[bytes]) -> bytes:
        all_props = [("name", name.encode("latin1") + b"\0"), *props]
        out = bytearray(struct.pack("<2I", len(all_props), len(children)))
        for k, v in all_props:
            out += k.encode("latin1").ljust(32, b"\0")
            out += struct.pack("<I", len(v))
            out += v + bytes(-len(v) & 3)
        for child in children:
            out += child
        return bytes(out)

    chosen = emit_node("chosen", [], [emit_node("memory-map", [], [])])
    memory = emit_node("memory", [("reg", struct.pack("<QQ", 0, 0))], [])
    product = emit_node("product", [("product-name", b"stock\0"), ("product-description", b"stock\0")], [])
    cpus = emit_node("cpus", [], [
        emit_node("cpu0", [("reg", bytes(4)), ("cpu-id", bytes(4)), ("state", b"stopped\0"),
                           ("timebase-frequency", bytes(8)), ("fixed-frequency", bytes(8)),
                           ("clock-frequency", bytes(8))], []),
        emit_node("cpu1", [("reg", struct.pack("<I", 1))], []),
    ])
    arm_io = emit_node("arm-io", [("ranges", bytes(24))], [
        emit_node("uart0", [("reg", bytes(16))], []),
        emit_node("gic", [("reg", bytes(48)), ("AAPL,phandle", struct.pack("<I", 3))], []),
        emit_node("pcie", [("reg", bytes(16)), ("ranges", bytes(28)), ("msi-frame-index", bytes(4))], []),
        emit_node("pl031-rtc", [("reg", bytes(16))], []),
    ])
    defaults = emit_node("defaults", [("has-xart", bytes(4)), ("force-sep-nonce", bytes(4))], [])
    fs_props = emit_node("filesystems-props", [("isc_size", bytes(4))], [])
    port1 = emit_node("port-virtual-1", [], [])
    return emit_node("device-tree", [("clock-frequency", bytes(4)), ("platform-name", b"stock\0")],
                     [chosen, memory, product, cpus, arm_io, defaults, fs_props, port1])


class Rk3588RamTests(unittest.TestCase):
    exe: Path
    exe_release: Path
    _tmp: tempfile.TemporaryDirectory[str]

    @classmethod
    def setUpClass(cls) -> None:
        cc = shutil.which("clang") or shutil.which("gcc")
        if cc is None:
            raise unittest.SkipTest("no host C compiler")
        cls._tmp = tempfile.TemporaryDirectory()
        driver = Path(cls._tmp.name) / "driver.c"
        driver.write_text(DRIVER)
        cls.exe = Path(cls._tmp.name) / "rk3588_ram_asan"
        cls.exe_release = Path(cls._tmp.name) / "rk3588_ram_rel"
        common = [cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-I", str(BOOT_DIR), str(SOURCE), str(driver)]
        san = [*common, "-O1", "-g", "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-o", str(cls.exe)]
        if subprocess.run(san, capture_output=True).returncode:
            subprocess.run([*common, "-O1", "-g", "-o", str(cls.exe)], check=True)
        subprocess.run([*common, "-O2", "-DNDEBUG", "-o", str(cls.exe_release)], check=True)
        cls.opi5 = runpy.run_path(str(ROOT / "boards/experimental/orange-pi-5/boot/pack_orange_pi_5.py"))["BOARD"]
        cls.plus = runpy.run_path(str(ROOT / "boards/experimental/orange-pi-5-plus/boot/pack_orange_pi_5_plus.py"))["BOARD"]
        cls.dt_blob, cls.dt_offsets = data.device_tree_indexed(synthetic_apple_dt(), cls.opi5, 32)
        cls.plan = pack.make_ram_plan(cls.dt_offsets, len(cls.dt_blob))

    @classmethod
    def tearDownClass(cls) -> None:
        cls._tmp.cleanup()

    def run_select(
        self,
        records: list[tuple[bytes, int, int, int, bytes]],
        *,
        release: bool = False,
    ) -> list[list[int]]:
        payload = bytearray()
        for plan, img_base, img_bytes, misalign, fdt in records:
            payload += plan + struct.pack("<QQII", img_base, img_bytes, misalign, len(fdt)) + fdt
        exe = self.exe_release if release else self.exe
        res = subprocess.run([str(exe), "select"], input=bytes(payload), capture_output=True)
        self.assertEqual(res.returncode, 0, res.stderr.decode(errors="replace")[-2000:])
        return [[int(x) for x in line.split()] for line in res.stdout.splitlines()]

    def select_one(self, fdt: bytes, *, plan: bytes | None = None, img_base: int = 0x2800_0000,
                   img_bytes: int = 0x0500_0000, misalign: int = 0, release: bool = False) -> list[int]:
        return self.run_select([(self.plan if plan is None else plan, img_base, img_bytes, misalign, fdt)],
                               release=release)[0]

    def run_patch(self, plan: bytes, choice_vals: list[int], dt_blob: bytes, ba_blob: bytes) -> tuple[list[int], bytes]:
        err, is_high, phys_base, mem_size, delta, entry_pa, ba_pa, dt_pa, bank_end = choice_vals
        self.assertEqual(err, OK)
        choice_bin = struct.pack("<7QII", phys_base, mem_size, delta, entry_pa, ba_pa, dt_pa, bank_end, is_high, 0)
        payload = plan + choice_bin + struct.pack("<I", len(dt_blob)) + dt_blob + ba_blob
        res = subprocess.run([str(self.exe), "patch"], input=payload, capture_output=True)
        self.assertEqual(res.returncode, 0)
        return [int(x) for x in res.stdout.strip().split()], res.stderr

    def test_gpu_reservation(self) -> None:
        self.assertNotIn("/device-tree/arm-io/mali", DeviceTree(self.dt_blob).nodes)
        blob, offsets = data.device_tree_indexed(synthetic_apple_dt(), self.opi5, 32, gpu=True)
        args = data.boot_args(len(blob))
        plan = pack.make_ram_plan(offsets, len(blob))
        for high in (False, True):
            banks = [(0x200000, 0xf0000000)]
            if high:
                banks.append((0x100000000, 0x300000000))
            end = banks[-1][1] - 0x400000
            fdt = fdt_tree(banks, reserved=[(end, end + 0x10000)])
            for release in (False, True):
                choice = self.select_one(fdt, plan=plan, release=release)
                self.assertEqual(choice[:2], [OK, int(high)])
                base, size = choice[2:4]
                self.assertEqual(base + size, end - 0xa00000)
                out, patched = self.run_patch(plan, choice, blob, args)
                self.assertEqual(out[:3], [OK, 0, 0])
                self.assertEqual((out[5], out[8]), (size, size))
                tree = DeviceTree(patched)
                self.assertEqual(struct.unpack("<QQ", tree.get("/device-tree/arm-io/mali", "firmware-region")),
                                 (base + size, 0xa00000))
                self.assertEqual(struct.unpack("<QQ", tree.get("/device-tree/memory", "reg")), (base, size))
                corrupt = bytearray(blob)
                corrupt[offsets["gpu"]] = 1
                self.assertEqual(self.run_patch(plan, choice, corrupt, args)[0][:3], [BAD_PACKED_LAYOUT, 0, 0])
            self.assertEqual(self.select_one(fdt, plan=plan, img_base=end - 64, img_bytes=64)[0], IMAGE_OVERLAP)
        # One page less than the smallest window plus the reservation: the next bank, or none.
        low = (0x200000, 0xf0000000)
        for base, banks, spare in ((data.HIGH_PHYS_BASE, [low], [OK, 0]), (data.PHYS_BASE, [], [TOO_LITTLE])):
            start = 0x200000 if base == data.PHYS_BASE else data.HIGH_BANK_BASE
            end = base + data.MIN_RAM_SIZE + 0xa00000
            fits = self.select_one(fdt_tree([*banks, (start, end)]), plan=plan)
            self.assertEqual((fits[0], fits[2], fits[3]), (OK, base, data.MIN_RAM_SIZE))
            self.assertEqual(self.select_one(fdt_tree([*banks, (start, end - 0x4000)]), plan=plan)[:len(spare)], spare)
        with self.assertRaises(data.LayoutError):
            data.device_tree_indexed(synthetic_apple_dt(), dataclasses.replace(self.opi5, dynamic_ram=False), 32, gpu=True)
        with self.assertRaises(ValueError):
            pack.g610_firmware.verify(bytes(pack.g610_firmware.SIZE))

    def test_board_sizes_4_8_16_32gb(self) -> None:
        # The 16 GB banks are what U-Boot reports on an Orange Pi 5.
        # 4, 8, and 32 GB bank ends are explicit guesses (not observed on physical hardware).
        # ramoops and CMA, in both the Orange Pi 5 boot log and its device tree.
        common_rsv = [(0x0011_0000, 0x001F_0000), (0x1000_0000, 0x2000_0000)]
        cases = [
            # (label, banks, reserved, want_high, want_base, want_size, want_bank_end)
            ("4GB guessed low [0x200000,0xf0000000) up to MMIO boundary",
             [(0x0020_0000, 0xF000_0000)], common_rsv,
             0, 0x42F0_4000, 0xF000_0000 - 0x42F0_4000, 0xF000_0000),
            ("4GB guessed low [0x200000,0xe8000000) below ceiling",
             [(0x0020_0000, 0xE800_0000)], common_rsv,
             0, 0x42F0_4000, 0xE800_0000 - 0x42F0_4000, 0xE800_0000),
            ("4GB guessed low with synthetic reservation at 0xe0001000",
             [(0x0020_0000, 0xF000_0000)], [*common_rsv, (0xE000_1000, 0xE100_0000)],
             0, 0x42F0_4000, 0xE000_0000 - 0x42F0_4000, 0xF000_0000),
            ("8GB guessed high [0x100000000,0x1fc000000)",
             [(0x0020_0000, 0xF000_0000), (0x1_0000_0000, 0x1_FC00_0000)], common_rsv,
             1, 0x1_00F0_4000, 0x1_FC00_0000 - 0x1_00F0_4000, 0x1_FC00_0000),
            ("16GB logged banks with detached tails excluded",
             [(0x0020_0000, 0xF000_0000), (0x1_0000_0000, 0x3_FC00_0000),
              (0x3_FC50_0000, 0x3_FFF0_0000), (0x4_F000_0000, 0x5_0000_0000)], common_rsv,
             1, 0x1_00F0_4000, 0x3_FC00_0000 - 0x1_00F0_4000, 0x3_FC00_0000),
            ("32GB guessed contiguous high [0x100000000,0x7fc000000)",
             [(0x0020_0000, 0xF000_0000), (0x1_0000_0000, 0x7_FC00_0000)], common_rsv,
             1, 0x1_00F0_4000, 0x7_FC00_0000 - 0x1_00F0_4000, 0x7_FC00_0000),
            ("32GB guessed high with hole at 0x3fc000000 stops before hole",
             [(0x0020_0000, 0xF000_0000), (0x1_0000_0000, 0x3_FC00_0000),
              (0x4_0000_0000, 0x8_0000_0000)], common_rsv,
             1, 0x1_00F0_4000, 0x3_FC00_0000 - 0x1_00F0_4000, 0x3_FC00_0000),
        ]
        for label, banks, rsv, want_high, want_base, want_size, want_end in cases:
            for release in (False, True):
                with self.subTest(label=label, release=release):
                    row = self.select_one(fdt_tree(banks, reserved=rsv), release=release)
                    delta = want_base - data.PHYS_BASE
                    self.assertEqual(row, [
                        OK, want_high, want_base, want_size, delta,
                        data.kernel_entry(want_base), data.BA_PA + delta, data.DT_PA + delta, want_end,
                    ])

    def test_split_unsorted_touching_banks_and_memreserve(self) -> None:
        # Unsorted touching high banks merge cleanly, while a memreserve at 0x3e00_1234 clamps outward to 0x3e00_0000.
        banks = [(0x2_0000_0000, 0x3_FC00_0000), (0x0020_0000, 0xF000_0000), (0x1_0000_0000, 0x2_0000_0000)]
        fdt = fdt_tree(banks, memreserve=[(0x3_E000_1234, 0x3_E000_2000)])
        row = self.select_one(fdt)
        self.assertEqual(row[:4], [OK, 1, 0x1_00F0_4000, 0x3_E000_0000 - 0x1_00F0_4000])
        # Reservation strictly below high_phys_base does not disturb the window.
        fdt2 = fdt_tree(banks, reserved=[(0x1_0000_0000, 0x1_00F0_4000)])
        row2 = self.select_one(fdt2)
        self.assertEqual(row2[:4], [OK, 1, 0x1_00F0_4000, 0x3_FC00_0000 - 0x1_00F0_4000])
        # A pool that an OS may place in a range later takes nothing of it now.
        dyn = (b"dyn@0", [(b"size", struct.pack(">Q", 0x10_0000)),
                          (b"alloc-ranges", cells((0x3_0000_0000, 0x3_1000_0000)))], [])
        fdt3 = fdt_tree(banks, extra_rsv_children=[dyn])
        row3 = self.select_one(fdt3)
        self.assertEqual(row3[:4], [OK, 1, 0x1_00F0_4000, 0x3_FC00_0000 - 0x1_00F0_4000])
        # Disabled dynamic reservation is ignored.
        dyn_off = (b"dyn-off@0", [(b"size", struct.pack(">Q", 0x10_0000)), (b"status", b"disabled\0")], [])
        row4 = self.select_one(fdt_tree(banks, extra_rsv_children=[dyn_off]))
        self.assertEqual(row4[:4], [OK, 1, 0x1_00F0_4000, 0x3_FC00_0000 - 0x1_00F0_4000])

    def test_high_bank_unusable_falls_back_to_low(self) -> None:
        low_bank = (0x0020_0000, 0xF000_0000)
        want_low = [OK, 0, data.PHYS_BASE, data.LOW_RAM_END - data.PHYS_BASE]
        # High bank present at 0x100000000 but smaller than min_mem_size -> falls back to low bank.
        row_small = self.select_one(fdt_tree([low_bank, (0x1_0000_0000, 0x1_2000_0000)]))
        self.assertEqual(row_small[:4], want_low)
        # High bank present but reservation overlaps high_phys_base -> falls back to low bank.
        row_rsv_base = self.select_one(fdt_tree([low_bank, (0x1_0000_0000, 0x3_FC00_0000)],
                                                reserved=[(0x1_00F0_0000, 0x1_00F0_4001)]))
        self.assertEqual(row_rsv_base[:4], want_low)
        # High bank shrunk below min_mem_size by reservation -> falls back to low bank.
        row_rsv_shrink = self.select_one(fdt_tree([low_bank, (0x1_0000_0000, 0x3_FC00_0000)],
                                                  reserved=[(0x1_2000_0000, 0x1_2100_0000)]))
        self.assertEqual(row_rsv_shrink[:4], want_low)
        # Both high and low banks unusable -> TOO_LITTLE.
        self.assertEqual(self.select_one(fdt_tree([(0x0020_0000, 0x8000_0000), (0x1_0000_0000, 0x1_2000_0000)]))[0],
                         TOO_LITTLE)

    def test_orange_pi_5_plus_16gb(self) -> None:
        # What U-Boot 2026.10 gives macOS on the board: `fdt print /memory` and `/reserved-memory`
        banks = [(0x0020_0000, 0xF000_0000), (0x1_0000_0000, 0x3_FC00_0000), (0x3_FC50_0000, 0x3_FFF0_0000),
                 (0x4_F000_0000, 0x5_0000_0000)]
        hdmi_input = (b"hdmi-receiver-cma", [(b"alloc-ranges", struct.pack(">QQ", 0, 0xFFFF_FFFF)),
                                             (b"size", struct.pack(">Q", 0x0A00_0000)), (b"status", b"okay\0")], [])
        tree = fdt_tree(banks, reserved=[(0x10_F000, 0x10_F100)], memreserve=[(0x8D_60E0, 0x90_8000)],
                        extra_rsv_children=[hdmi_input])
        self.assertEqual(self.select_one(tree)[:4], [OK, 1, 0x1_00F0_4000, 0x3_FC00_0000 - 0x1_00F0_4000])

    def test_unplaced_pool(self) -> None:
        banks = [(0x0020_0000, 0xF000_0000)]
        size = (b"size", struct.pack(">Q", 0x1000_0000))
        unbounded = (b"pool", [size], [])
        self.assertEqual(self.select_one(fdt_tree(banks, extra_rsv_children=[unbounded])),
                         self.select_one(fdt_tree(banks)))
        fixed = (b"fixed", [(b"reg", cells((0x4008_1000, 0x4008_2000)))], [])
        self.assertEqual(self.select_one(fdt_tree(banks, extra_rsv_children=[unbounded, fixed]))[0],
                         EL2_UNCOVERED)

        for props in ([(b"size", bytes(4))], [size, (b"reg", bytes(8))], [size, (b"reg", b"")],
                      [size, (b"alloc-ranges", bytes(8))], [size, (b"alloc-ranges", b"")]):
            with self.subTest(props=props):
                bad = (b"pool", props, [])
                self.assertEqual(self.select_one(fdt_tree(banks, extra_rsv_children=[bad]))[0], BAD_RESERVED)

    def test_bank_end_limit(self) -> None:
        start = 1 << 32
        limit = 36 << 30
        for end, expected in ((limit - 1, OK), (limit, OK), (limit + 1, BANK_TOO_HIGH),
                              (start + (1 << 60), BANK_TOO_HIGH), (1 << 64, BAD_FDT)):
            with self.subTest(end=end):
                banks = [(0x0020_0000, 0xF000_0000), (start, end)]
                self.assertEqual(self.select_one(fdt_tree(banks))[0], expected)

    def test_error_cases(self) -> None:
        base_banks = [(0x0020_0000, 0xF000_0000), (0x1_0000_0000, 0x3_FC00_0000)]
        valid_fdt = fdt_tree(base_banks)

        # Missing or misaligned FDT.
        self.assertEqual(self.select_one(b"")[0], NO_FDT)
        self.assertEqual(self.select_one(valid_fdt, misalign=4)[0], NO_FDT)

        # Bad FDT structures: wrong magic, version < 17, overlapping FDT sections, 1-cell root.
        bad_magic = b"\x00\x00\x00\x00" + valid_fdt[4:]
        self.assertEqual(self.select_one(bad_magic)[0], BAD_FDT)
        bad_ver = bytearray(valid_fdt)
        struct.pack_into(">I", bad_ver, 20, 16)
        self.assertEqual(self.select_one(bytes(bad_ver))[0], BAD_FDT)
        overlap_sec = bytearray(valid_fdt)
        off_rsv = struct.unpack_from(">I", overlap_sec, 16)[0]
        struct.pack_into(">I", overlap_sec, 8, off_rsv)
        self.assertEqual(self.select_one(bytes(overlap_sec))[0], BAD_FDT)
        self.assertEqual(self.select_one(fdt_tree(base_banks, root_cells=(2, 1)))[0], BAD_FDT)

        # Missing or disabled /memory.
        self.assertEqual(self.select_one(fdt_tree(None))[0], NO_MEMORY)
        self.assertEqual(self.select_one(fdt_tree(base_banks, mem_status=b"disabled\0"))[0], NO_MEMORY)

        # Overlapping /memory banks or bank entering RK3588 MMIO [0xf0000000, 0x100000000).
        self.assertEqual(self.select_one(fdt_tree([(0x0020_0000, 0x8000_0000), (0x7000_0000, 0xF000_0000)]))[0],
                         OVERLAP_BANKS)
        self.assertEqual(self.select_one(fdt_tree([(0x0020_0000, 0xF000_4000)]))[0], OVERLAP_BANKS)

        self.assertEqual(self.select_one(fdt_tree(base_banks, reserved=[(0x1000_0000, 0x1100_0000)],
                                                  rsv_cells=(1, 1)))[0], BAD_RESERVED)

        # EL2 stub uncovered or reserved.
        self.assertEqual(self.select_one(fdt_tree([(0x42F0_0000, 0xF000_0000)]))[0], EL2_UNCOVERED)
        self.assertEqual(self.select_one(fdt_tree(base_banks, reserved=[(0x4008_1000, 0x4008_2000)]))[0],
                         EL2_UNCOVERED)

        # So is the drivers' memory, from the first display bank up to the kernel's memory below 4 GiB.
        for start in (data.SCANOUT_PA, data.FDT_PA - 0x4000, data.FDT_PA, data.DMA_PA, data.PHYS_BASE - 0x4000):
            self.assertEqual(self.select_one(fdt_tree(base_banks, reserved=[(start, start + 0x1000)]))[0], EL2_UNCOVERED)
            self.assertEqual(self.select_one(valid_fdt, img_base=start, img_bytes=0x1000)[0], IMAGE_OVERLAP)

        # Too little RAM: tiny low bank, tiny high + tiny low bank, or reservations blocking both banks.
        self.assertEqual(self.select_one(fdt_tree([(0x0020_0000, 0x8000_0000)]))[0], TOO_LITTLE)
        self.assertEqual(self.select_one(fdt_tree([(0x0020_0000, 0x8000_0000),
                                                   (0x1_0000_0000, 0x1_2000_0000)]))[0], TOO_LITTLE)
        self.assertEqual(
            self.select_one(fdt_tree(base_banks,
                                     reserved=[(0x42F0_4000, 0x42F0_8000), (0x1_00F0_0000, 0x1_00F0_4001)]))[0],
            TOO_LITTLE)

        # Loaded image overlapping EL2 protection zone or chosen kernel window.
        self.assertEqual(self.select_one(valid_fdt, img_base=0x3F00_0000, img_bytes=0x0100_0000)[0], IMAGE_OVERLAP)
        self.assertEqual(self.select_one(valid_fdt, img_base=0x1_0000_0000, img_bytes=0x0200_0000)[0], IMAGE_OVERLAP)
        low_fdt = fdt_tree([(0x0020_0000, 0xF000_0000)])
        self.assertEqual(self.select_one(low_fdt, img_base=0x4400_0000, img_bytes=0x0100_0000)[0], IMAGE_OVERLAP)

        # Every error enum value maps to a distinct non-empty diagnostic message for UART output.
        msgs = subprocess.run([str(self.exe), "errors"], check=True, capture_output=True, text=True).stdout.splitlines()
        self.assertEqual(len(msgs), BANK_TOO_HIGH + 2)
        self.assertEqual(len({m.split(":", 1)[1] for m in msgs}), len(msgs))

    def test_patch_apple_dt_and_boot_args_with_and_without_ramdisk(self) -> None:
        for ramdisk_bytes in (0, 358 << 20):
            dt_blob, offsets = data.device_tree_indexed(synthetic_apple_dt(), self.opi5, 64, ramdisk_bytes)
            ba_blob = data.boot_args(len(dt_blob), ramdisk_bytes)
            plan = pack.make_ram_plan(offsets, len(dt_blob), ramdisk_bytes)
            for label, banks, want_base, want_size in (
                ("4GB-low", [(0x0020_0000, 0xF000_0000)], 0x42F0_4000, 0xF000_0000 - 0x42F0_4000),
                ("16GB-high", [(0x0020_0000, 0xF000_0000), (0x1_0000_0000, 0x3_FC00_0000)],
                 0x1_00F0_4000, 0x3_FC00_0000 - 0x1_00F0_4000),
            ):
                with self.subTest(ramdisk_bytes=ramdisk_bytes, label=label):
                    choice = self.select_one(fdt_tree(banks), plan=plan)
                    out, patched_dt = self.run_patch(plan, choice, dt_blob, ba_blob)
                    err, stray_ba, stray_dt, ba_virt, ba_phys, ba_size, ba_top, ba_dt_va, ba_actual = out
                    delta = want_base - data.PHYS_BASE
                    want_top = ((data.RD_PA + ramdisk_bytes + 0x3F_FFFF) & ~0x3F_FFFF) + delta
                    self.assertEqual((err, stray_ba, stray_dt), (OK, 0, 0))
                    self.assertEqual((ba_virt, ba_phys, ba_size, ba_top, ba_actual),
                                     (data.VIRT_BASE, want_base, want_size, want_top, want_size))
                    self.assertEqual(ba_dt_va, data.VIRT_BASE + data.DT_PA - data.PHYS_BASE)
                    parsed = DeviceTree(patched_dt)
                    self.assertEqual(struct.unpack("<Q", parsed.get("/device-tree/chosen", "dram-base")), (want_base,))
                    self.assertEqual(struct.unpack("<Q", parsed.get("/device-tree/chosen", "dram-size")), (want_size,))
                    self.assertEqual(struct.unpack("<QQ", parsed.get("/device-tree/memory", "reg")),
                                     (want_base, want_size))
                    self.assertEqual(struct.unpack("<QQ", parsed.get("/device-tree/chosen/memory-map", "TrustCache")),
                                     (want_base, 64))
                    if ramdisk_bytes:
                        self.assertEqual(
                            struct.unpack("<QQ", parsed.get("/device-tree/chosen", "boot-ramdmg-extents")),
                            (data.RD_PA + delta, ramdisk_bytes))

    def test_patch_refuses_corrupted_packed_buffers_without_writing(self) -> None:
        ba_blob = bytearray(data.boot_args(len(self.dt_blob)))
        choice = self.select_one(fdt_tree([(0x0020_0000, 0xF000_0000), (0x1_0000_0000, 0x3_FC00_0000)]))
        # Corrupt boot_args physBase and confirm patch rejects and writes nothing.
        ba_bad = bytearray(ba_blob)
        struct.pack_into("<Q", ba_bad, 16, 0x1234_0000)
        out, patched_dt = self.run_patch(self.plan, choice, self.dt_blob, bytes(ba_bad))
        self.assertEqual(out[:3], [BAD_PACKED_LAYOUT, 0, 0])
        self.assertEqual(patched_dt, self.dt_blob)
        # Corrupt Apple DT dram-base and confirm patch rejects and writes nothing.
        dt_bad = bytearray(self.dt_blob)
        dt_bad[self.dt_offsets["dram_base"]] ^= 1
        out2, patched_dt2 = self.run_patch(self.plan, choice, bytes(dt_bad), bytes(ba_blob))
        self.assertEqual(out2[:3], [BAD_PACKED_LAYOUT, 0, 0])
        self.assertEqual(patched_dt2, bytes(dt_bad))

    def test_patch_relocates_apple_usb_msi_frame_to_high_bank(self) -> None:
        frame_va = data.VIRT_BASE + 0x01DF_C000
        dt_blob, dt_offsets = data.device_tree_indexed(
            synthetic_apple_dt(), self.plus, 64, apple_usb_frame_va=frame_va
        )
        plan = pack.make_ram_plan(dt_offsets, len(dt_blob))
        ba_blob = data.boot_args(len(dt_blob))
        choice = self.select_one(fdt_tree([(0x0020_0000, 0xF000_0000), (0x1_0000_0000, 0x3_FC00_0000)]), plan=plan)
        self.assertEqual(choice[0], OK)
        self.assertEqual(choice[1], 1)
        out, patched_dt = self.run_patch(plan, choice, dt_blob, ba_blob)
        self.assertEqual(out[:3], [OK, 0, 0])
        parsed = DeviceTree(patched_dt)
        want_armio = data.USB_RAM_ALIAS + (frame_va - data.VIRT_BASE) + data.HIGH_PHYS_BASE
        self.assertEqual(struct.unpack("<QQ", parsed.get("/device-tree/arm-io/pcie", "reg")),
                         (want_armio, data.USB_MSI_FRAME_SIZE))
        gic_regs = struct.unpack("<6Q", parsed.get("/device-tree/arm-io/gic", "reg"))
        self.assertEqual((gic_regs[4], gic_regs[5]), (want_armio, data.USB_MSI_FRAME_SIZE))
        # Corrupt pcie/reg and confirm patch rejects cleanly without writing.
        dt_bad = bytearray(dt_blob)
        dt_bad[dt_offsets["usb_pcie"]] ^= 1
        out_bad, patched_bad = self.run_patch(plan, choice, bytes(dt_bad), ba_blob)
        self.assertEqual(out_bad[:3], [BAD_PACKED_LAYOUT, 0, 0])
        self.assertEqual(patched_bad, bytes(dt_bad))

    def test_a_drive_reaches_all_ram_that_the_loader_may_choose(self) -> None:
        platform = (ROOT / "drivers/experimental/rk3588/malum_platform.hpp").read_text()
        loader = (ROOT / "drivers/experimental/rk3588/boot/rk3588_ram.c").read_text()
        ends = [re.search(pattern, text) for pattern, text in ((r"kRamEnd = (\d+)ULL << 30;", platform), (r"MAX_BANK_END \((\d+)ULL << 30\)", loader))]
        self.assertTrue(all(ends))
        self.assertEqual(*(int(end[1]) for end in ends if end))
        self.assertIn("kMaxDramPhys = platform::kRamEnd;", (ROOT / "drivers/experimental/rk3588/nvme_rk3588.cpp").read_text())

    def test_boards_and_their_packed_tree(self) -> None:
        self.assertTrue(self.plus.dynamic_ram and self.opi5.dynamic_ram)
        self.assertEqual((self.plus.soc, self.opi5.soc), ("RK3588", "RK3588S"))
        dt_plus = DeviceTree(data.device_tree(synthetic_apple_dt(), self.plus, 32))
        self.assertEqual(struct.unpack("<QQ", dt_plus.get("/device-tree/memory", "reg")),
                         (data.PHYS_BASE, data.MEM_SIZE))
        self.assertEqual(struct.unpack("<Q", dt_plus.get("/device-tree/chosen", "dram-base")), (data.PHYS_BASE,))
        self.assertEqual(struct.unpack("<Q", dt_plus.get("/device-tree/chosen", "dram-size")), (data.MEM_SIZE,))
        disp = "/device-tree/arm-io/disp0"
        self.assertNotIn(disp, dt_plus.nodes)
        dt = DeviceTree(data.device_tree(synthetic_apple_dt(), self.opi5, 32))
        self.assertEqual(dt.get(disp, "interrupt-parent"), struct.pack("<I", 3))
        self.assertEqual(dt.get(disp, "interrupts"), struct.pack("<II", 188, 1))
        gic = struct.unpack("<6Q", dt_plus.get("/device-tree/arm-io/gic", "reg"))
        self.assertEqual(gic[4] + data.ARM_IO[0], data.GIC_ITS[0])

    def test_fuzzed_and_truncated_fdts_under_asan(self) -> None:
        rng = random.Random(3588)
        base = fdt_tree(
            [(0x0020_0000, 0xF000_0000), (0x1_0000_0000, 0x3_FC00_0000)],
            reserved=[(0x1000_0000, 0x2000_0000)],
            memreserve=[(0x0011_0000, 0x001F_0000)],
        )
        records = [(self.plan, 0x2800_0000, 0x0500_0000, 0, base[:n]) for n in range(1, len(base))]
        for _ in range(2000):
            buf = bytearray(base)
            for _ in range(rng.randint(1, 6)):
                buf[rng.randrange(len(buf))] = rng.choice((0, 1, 2, 3, 4, 9, 0x7F, 0x80, 0xFF, rng.randrange(256)))
            records.append((self.plan, 0x2800_0000, 0x0500_0000, 0, bytes(buf)))
        rows = self.run_select(records)
        self.assertEqual(len(rows), len(records))
        valid_codes = set(range(OK, BANK_TOO_HIGH + 1))
        for row in rows:
            self.assertIn(row[0], valid_codes)
            if row[0] == OK:
                self.assertIn(row[2], (data.PHYS_BASE, data.HIGH_PHYS_BASE))
                self.assertGreaterEqual(row[3], data.MIN_RAM_SIZE)


if __name__ == "__main__":
    unittest.main()
