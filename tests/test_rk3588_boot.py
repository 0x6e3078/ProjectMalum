# SPDX-License-Identifier: MIT
"""drivers/experimental/rk3588/boot/: the boot image, and its loader and EL2 stub in QEMU with rk3588_el1_check.c in the
kernel's place. The tests of the patches and of the device tree need Apple's files and skip without them."""
from __future__ import annotations

import os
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
CHIP = ROOT / "drivers/experimental/rk3588"
sys.path.insert(0, str(ROOT / "tests"))
sys.path.insert(0, str(CHIP / "boot"))
import rk3588_boot_data as data  # noqa: E402
import rk3588_console as console  # noqa: E402
import rk3588_pack as pack  # noqa: E402
import rk3588_timer_irq as timer  # noqa: E402
from appledt import DeviceTree  # noqa: E402
from test_rk3588_ram import build_fdt  # noqa: E402

KERNEL = Path(os.environ.get("MALUM_WORK_DIR", ROOT / "build/work")) / "vma2_arm64_e.img"
GCC = shutil.which("aarch64-linux-gnu-gcc")
QEMU = shutil.which("qemu-system-aarch64")
LOAD_AT = 0x1_0000_0000
COUNTERS = 6  # of a Cortex-A76 in QEMU
ALIGN = 0x20_0000  # where booti puts an image


class Layout(unittest.TestCase):
    def test_the_header_has_the_same_addresses(self) -> None:
        text = (CHIP / "malum_platform.hpp").read_text()
        there = {name: int(value, 0) for name, value in re.findall(r"(k\w+) =\s+(0x[0-9A-F]+|\d+)U?L*u?;", text)}
        self.assertEqual((there["kUart2Base"], there["kGicdBase"], there["kGicrBase"], there["kGicItsBase"], there["kTimerHz"]),
                         (data.UART2[0], data.GICD[0], data.GICR[0], data.GIC_ITS[0], data.TIMER_HZ))
        self.assertEqual((there["kGicdBytes"], there["kFirmwareFdtPhys"], there["kFirmwareFdtMaxBytes"]), (data.GICD[1], data.FDT_PA, data.FDT_MAX))
        self.assertEqual(there["kScanoutPhys"], data.SCANOUT_PA)
        self.assertEqual(data.SCANOUT_PA + (16 << 20), data.FDT_PA)
        self.assertEqual(there["kDmaPhys"], data.DMA_PA)
        self.assertTrue(data.FDT_PA + data.FDT_MAX <= data.DMA_PA and data.DMA_PA + there["kDmaBytes"] <= data.PHYS_BASE)
        self.assertEqual(there["kLowRamEnd"], data.LOW_RAM_END)
        self.assertEqual((there["kPcie3Window"], there["kPcie3WindowBytes"]), data.PCIE3_WINDOW)
        self.assertEqual((there["kPcie3Mem64Window"], there["kPcie3Mem64WindowBytes"]), data.PCIE3_MEM64_WINDOW)

    def test_drive_address(self) -> None:
        self.assertEqual(data.drive_address("0xf0300000"), 0xF030_0000)
        self.assertEqual(data.drive_address("0x900100000"), 0x9_0010_0000)
        self.assertEqual(data.drive_address("0x93fff0000"), 0x9_3FFF_0000)
        for wrong in ("0xf0308000", "0xf0100000", "0xf1000000", "0x8ffff0000", "0x940000000", "0x900108000", "0", "0xffffffffffffffff", "disk"):
            with self.assertRaises(ValueError, msg=wrong):
                data.drive_address(wrong)

    def test_the_link_as_the_pcie_port_tells_it(self) -> None:
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            raise unittest.SkipTest("no host C++ compiler")
        with tempfile.TemporaryDirectory() as directory:
            driver = Path(directory) / "driver"
            subprocess.run([cxx, "-std=c++20", "-Wall", "-Wextra", "-Werror", f"-I{CHIP}", ROOT / "tests/pcie_link_rk3588_driver.cpp",
                            "-o", driver], check=True)
            self.assertEqual(subprocess.run([driver], capture_output=True, text=True, timeout=30).stdout, "ok\n")

    def test_only_a_board_with_the_driver_takes_the_address(self) -> None:
        """Without the driver the kernel would wait for a disk for ever."""
        for name, wanted in (("orange-pi-5", False), ("orange-pi-5-plus", True), ("rock-5b", True)):
            board = ROOT / "boards/experimental" / name
            with self.subTest(board=name):
                self.assertEqual("nvme_rk3588.cpp" in (board / "board.toml").read_text(), wanted)
                script = board / "boot" / f"pack_{name.replace('-', '_')}.py"
                shown = subprocess.run([sys.executable, script, "--help"], capture_output=True, text=True, check=True, timeout=30).stdout
                self.assertEqual("--nvme-bar" in shown, wanted)

    def test_packer_and_driver_mean_the_same_boot_arg(self) -> None:
        asked = re.findall(r'PE_parse_boot_argn\("(\w+)"', (CHIP / "nvme_rk3588.cpp").read_text())
        self.assertEqual(asked, ["malum_nvme_bar"])
        self.assertIn(f'f"{asked[0]}={{nvme_bar:#x}} ', (CHIP / "boot/rk3588_pack.py").read_text())

    def test_the_drive_is_read_only(self) -> None:
        self.assertIn("inline constexpr bool kReadOnly = true;", (CHIP / "nvme_rk3588.cpp").read_text())

    def test_kernel_is_where_its_addresses_say(self) -> None:
        self.assertEqual(data.KC_PA - data.PHYS_BASE, timer.VIRT_BASE - data.VIRT_BASE)
        self.assertEqual(console.IMAGE_VA_BASE, timer.VIRT_BASE)
        self.assertEqual((data.PHYS_BASE - data.VIRT_BASE) % (32 << 20), 0, "XNU maps itself with blocks of 32 MiB")

    def test_memory(self) -> None:
        data.check_layout(358 << 20)
        with self.assertRaisesRegex(data.LayoutError, "RAM disk ends"):
            data.check_layout(data.MEM_SIZE)

    def test_boot_args(self) -> None:
        args = data.boot_args(1234, 358 << 20, "malum=1")
        self.assertEqual(struct.unpack_from("<HH", args), (2, 2))
        virt, phys, size, free = struct.unpack_from("<QQQQ", args, 8)
        self.assertEqual((virt, phys, size), (data.VIRT_BASE, data.PHYS_BASE, data.MEM_SIZE))
        self.assertTrue(data.RD_PA + (358 << 20) <= free < data.PHYS_BASE + data.MEM_SIZE and free % (4 << 20) == 0)
        self.assertEqual(struct.unpack_from("<QI", args, 0x60), (data.VIRT_BASE + data.DT_PA - data.PHYS_BASE, 1234))
        line = args[0x6C:args.index(b"\0", 0x6C)].decode()
        self.assertTrue(line.endswith(" malum=1 rd=disk1s1 -s"), line)
        with self.assertRaisesRegex(data.LayoutError, "room for 1023"):
            data.boot_args(0, 0, "x" * 1024)

    def test_trust_cache(self) -> None:
        self.assertEqual(pack.trustcache(None), struct.pack("<III16sI", 1, 8, 1, bytes(16), 0))
        cache = b"\2" + bytes(23)
        self.assertEqual(pack.trustcache(cache), b"\1\0\0\0\x08\0\0\0" + cache)
        for wrong in (bytes(24), b"", b"\1\0\0\0"):
            with self.subTest(wrong), self.assertRaisesRegex(pack.PackError, "version"):
                pack.trustcache(wrong)


class Patches(unittest.TestCase):
    def test_another_kernel_is_refused(self) -> None:
        with self.assertRaisesRegex(console.PatchError, "does not match"):
            console.patch_image(bytes(console._block_offset() + console.BLOCK_LEN))
        with self.assertRaisesRegex(timer.PatchError, "unexpected instruction"):
            timer.patch_image(bytes(timer.HOOK_VA - timer.VIRT_BASE + 4))

    def test_a_kernel_that_is_cut_off(self) -> None:
        board = data.Board("A board", "LPDDR5")
        for size in (0, 100, pack.KERNEL_BYTES - 4):
            with self.subTest(size), self.assertRaisesRegex(pack.PackError, "cut off"):
                pack.make_image(board, bytes(size), b"", Path("nowhere"))

    def test_the_trampoline_overwrites_nothing(self) -> None:
        kernel = bytearray(timer.SLEH_FIQ_RTCLOCK_BL_VA + 0x1_0000 - timer.VIRT_BASE)
        length = len(timer.trampoline())

        def put(va: int, *words: int) -> None:
            struct.pack_into(f"<{len(words)}I", kernel, va - timer.VIRT_BASE, *words)

        put(timer.HOOK_VA, timer.HOOK_ORIG)
        put(timer.SLEH_FIQ_RTCLOCK_BL_VA, timer._bl(timer.SLEH_FIQ_RTCLOCK_BL_VA, timer.RTCLOCK_INTR_VA))
        put(timer.SHIM_IRQ_HOOK_VA, timer._bl(timer.SHIM_IRQ_HOOK_VA, timer.SHIM_END_VA - 0x4000))
        put(timer.TRAMP_VA, *[timer.NOP] * length)
        timer.patch_image(bytes(kernel))
        for word in (0, length - 1):  # code of a76_cache.S that has grown so far
            with self.subTest(word):
                put(timer.TRAMP_VA + 4 * word, 0xD65F_03C0)
                with self.assertRaisesRegex(timer.PatchError, "in use"):
                    timer.patch_image(bytes(kernel))
                put(timer.TRAMP_VA + 4 * word, timer.NOP)

    @unittest.skipUnless(shutil.which("aarch64-linux-gnu-objdump"), "needs aarch64-linux-gnu-objdump")
    def test_timer_trampoline(self) -> None:
        words = timer.trampoline()
        with tempfile.TemporaryDirectory() as directory:
            raw = Path(directory) / "code"
            raw.write_bytes(struct.pack(f"<{len(words)}I", *words))
            text = subprocess.run(["aarch64-linux-gnu-objdump", "-D", "-b", "binary", "-m", "aarch64",
                                   f"--adjust-vma={timer.TRAMP_VA:#x}", str(raw)], check=True, capture_output=True, text=True).stdout
        lines = [re.sub(r"\s*//.*", "", line.split("\t", 2)[2]).replace("\t", " ") for line in text.splitlines() if line.count("\t") > 1]
        end = f"{timer.TRAMP_VA + 0x30:#x}"
        self.assertEqual(lines, ["cmp w0, #0x1b", f"b.ne {end}", "stp x29, x30, [sp, #-16]!", "mov x29, sp", "mrs x8, tpidr_el1",
                                 "ldr x8, [x8, #408]", f"cbz x8, {timer.TRAMP_VA + 0x24:#x}", "mov w9, #0xffffffff",
                                 "str w9, [x8, #112]", f"bl {timer.RTCLOCK_INTR_VA:#x}", "ldp x29, x30, [sp], #16",
                                 "mov w0, #0x1b", "cmp w0, #0x3ff", "ret"])

    @unittest.skipUnless(KERNEL.is_file(), f"needs {KERNEL}")
    def test_only_these_words_change(self) -> None:
        kernel = KERNEL.read_bytes()
        patched = console.patch_image(timer.patch_image(kernel))
        changed = {i for page in range(0, len(kernel), 4096) if kernel[page:page + 4096] != patched[page:page + 4096]
                   for i in range(page, page + 4096, 4) if kernel[i:i + 4] != patched[i:i + 4]}
        allowed = {va - console.IMAGE_VA_BASE for va, _, _ in console.REWRITES} | {timer.HOOK_VA - timer.VIRT_BASE}
        at = timer.TRAMP_VA - timer.VIRT_BASE
        self.assertEqual(changed - set(range(at, at + 4 * len(timer.trampoline()), 4)), allowed)
        for again in (console, timer):
            with self.assertRaisesRegex(again.PatchError, "already patched"):
                again.patch_image(patched)

    @unittest.skipUnless(pack.DEVICE_TREE.is_file(), f"needs {pack.DEVICE_TREE}")
    def test_orange_pi_5(self) -> None:
        board = runpy.run_path(str(ROOT / "boards/experimental/orange-pi-5/boot/pack_orange_pi_5.py"))["BOARD"]
        self.assertTrue(board.dynamic_ram)
        tree = DeviceTree(data.device_tree(pack.DEVICE_TREE.read_bytes(), board, 32))
        self.assertEqual(tree.get("/device-tree/product", "product-soc-name"), b"Rockchip RK3588S\0")
        self.assertEqual(struct.unpack("<QQ", tree.get("/device-tree/memory", "reg")), (data.PHYS_BASE, data.MEM_SIZE))
        self.assertEqual(struct.unpack("<Q", tree.get("/device-tree/chosen", "dram-size")), (data.MEM_SIZE,))
        gic = struct.unpack("<6Q", tree.get("/device-tree/arm-io/gic", "reg"))
        self.assertEqual(gic[4] + data.ARM_IO[0], data.GIC_ITS[0])
        self.assertNotIn("/device-tree/arm-io/mali", tree.nodes)

    @unittest.skipUnless(pack.DEVICE_TREE.is_file(), f"needs {pack.DEVICE_TREE}")
    def test_mali_interrupts(self) -> None:
        tree = DeviceTree(pack.DEVICE_TREE.read_bytes())
        data.add_gpu(tree)
        with self.assertRaises(data.LayoutError):
            data.add_gpu(tree)
        tree = DeviceTree(tree.serialize_indexed()[0])
        path = "/device-tree/arm-io/mali"
        self.assertEqual(tree.get(path, "interrupt-parent"), tree.get("/device-tree/arm-io/gic", "AAPL,phandle"))
        self.assertEqual(struct.unpack("<6I", tree.get(path, "interrupts")), (124, 1, 125, 1, 126, 1))

    @unittest.skipUnless(pack.DEVICE_TREE.is_file(), f"needs {pack.DEVICE_TREE}")
    def test_device_tree(self) -> None:
        tree = DeviceTree(data.device_tree(pack.DEVICE_TREE.read_bytes(), data.Board("A board", "LPDDR5"), 32, 358 << 20))
        io = data.ARM_IO[0]
        self.assertEqual(struct.unpack("<QQ", tree.get("/device-tree/arm-io/uart0", "reg")), (data.UART2[0] - io, data.UART2[1]))
        gic = struct.unpack("<6Q", tree.get("/device-tree/arm-io/gic", "reg"))
        self.assertEqual(gic, (data.GICD[0] - io, data.GICD[1], data.GICR[0] - io, data.GICR[1], data.GIC_ITS[0] - io, data.GIC_ITS[1]))
        self.assertEqual(tree.children["/device-tree/cpus"], ["/device-tree/cpus/cpu0"])
        self.assertEqual(tree.get("/device-tree/product", "product-name"), b"A board\0")
        self.assertFalse(set(tree.nodes) & {f"/device-tree/arm-io/{name}" for name in data.NOT_THERE})
        self.assertNotIn("root-matching", tree.nodes["/device-tree/chosen"])
        tree = DeviceTree(data.device_tree(pack.DEVICE_TREE.read_bytes(), data.Board("A board", "LPDDR5"), 32, from_drive=True))
        self.assertEqual(tree.get("/device-tree/chosen", "root-matching"), data.FROM_SYSTEM_VOLUME)
        # and with the places that a board with `dynamic_ram` has filled in at the start
        indexed, places = data.device_tree_indexed(pack.DEVICE_TREE.read_bytes(), data.Board("A board", "LPDDR5"), 32, from_drive=True)
        self.assertEqual(DeviceTree(indexed).get("/device-tree/chosen", "root-matching"), data.FROM_SYSTEM_VOLUME)
        self.assertEqual([struct.unpack_from("<Q", indexed, places[name])[0] for name in ("dram_base", "dram_size")], [data.PHYS_BASE, data.MEM_SIZE])


@unittest.skipUnless(GCC, "needs aarch64-linux-gnu-gcc")
class Image(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.directory = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.directory.cleanup)
        cls.work = Path(cls.directory.name)
        cls.loader = pack.build_loader(pack.QEMU, cls.work)
        cls.el2 = pack.build_el2(pack.QEMU, cls.work, entry=data.KC_PA)
        cls.dyn_loader = pack.build_loader(pack.QEMU, cls.work, dynamic_ram=True)
        cls.dyn_el2 = pack.build_el2(pack.QEMU, cls.work, entry=data.KC_PA, dynamic_ram=True)
        elf, program = cls.work / "el1.elf", cls.work / "el1.bin"
        subprocess.run([GCC, *pack.CFLAGS, "-DUART_PL011", f"-DUART_BASE={pack.QEMU.uart:#x}ULL", f"-DBOOT_ARGS_PA={data.BA_PA:#x}",
                        f"-DCOUNTERS={COUNTERS}", f"-DFDT_PA={data.FDT_PA:#x}ULL", "-I", str(CHIP / "boot"), "-static", f"-Wl,--defsym=el2_pa={data.KC_PA:#x}",
                        "-Wl,-T", str(CHIP / "boot/rk3588_el2.ld"),
                        str(ROOT / "tests/rk3588_el1_check.c"), "-o", str(elf)], check=True)
        subprocess.run(["aarch64-linux-gnu-objcopy", "-O", "binary", str(elf), str(program)], check=True)
        cls.pieces = [pack.Piece("EL2 stub", data.EL2_PA, cls.el2), pack.Piece("program", data.KC_PA, program.read_bytes())]
        # PIE-clean EL1 stub for dynamic-RAM QEMU tests: prints boot_args fields and powers off via PSCI.
        dyn_src = cls.work / "el1_dyn.c"
        dyn_src.write_text(
            '#include "rk3588_uart.h"\n'
            '__asm__(".section .text.head, \\"ax\\"\\n.global _start\\n_start: adrp x1, stack_end\\n"'
            '"add x1, x1, :lo12:stack_end\\nmov sp, x1\\nb check_dyn\\n"'
            '".bss\\n.balign 16\\n.space 4096\\nstack_end:\\n.text\\n");\n'
            'void check_dyn(uint64_t ba_pa) {\n'
            '    const volatile uint64_t *ba = (const volatile uint64_t *)(uintptr_t)ba_pa;\n'
            '    uart_puts("EL1-DYN ba="); uart_hex(ba_pa);\n'
            '    uart_puts(" phys="); uart_hex(ba[2]);\n'
            '    uart_puts(" size="); uart_hex(ba[3]);\n'
            '    uart_puts(" top="); uart_hex(ba[4]);\n'
            '    uart_puts(" actual="); uart_hex(ba[0x478 / 8]); uart_puts("\\n"); uart_flush();\n'
            '    register uint64_t x0 __asm__("x0") = 0x84000008u;\n'
            '    __asm__ volatile("hvc #0" : "+r"(x0) :: "x1","x2","x3","memory");\n'
            '    for (;;) __asm__ volatile("wfe");\n'
            '}\n'
        )
        dyn_elf, dyn_bin = cls.work / "el1_dyn.elf", cls.work / "el1_dyn.bin"
        subprocess.run([GCC, *pack.CFLAGS, "-DUART_PL011", f"-DUART_BASE={pack.QEMU.uart:#x}ULL",
                        "-I", str(CHIP / "boot"), "-fpie", "-fno-plt", "-static-pie", "-Wl,--no-dynamic-linker",
                        "-Wl,-z,text", "-Wl,--no-warn-rwx-segments", "-Wl,--defsym=el2_pa=0",
                        "-Wl,-T", str(CHIP / "boot/rk3588_el2.ld"), str(dyn_src), "-o", str(dyn_elf)], check=True)
        relocs = subprocess.run(["aarch64-linux-gnu-readelf", "-rW", str(dyn_elf)], check=True,
                                capture_output=True, text=True).stdout
        if "R_AARCH64" in relocs:
            raise AssertionError(f"el1_dyn.elf has relocations:\n{relocs}")
        subprocess.run(["aarch64-linux-gnu-objcopy", "-O", "binary", "--remove-section=.dynamic",
                        "--remove-section=.rela.dyn", "--remove-section=.got", "--remove-section=.got.plt",
                        str(dyn_elf), str(dyn_bin)], check=True)
        cls.dyn_program = dyn_bin.read_bytes()

    def run_at(self, image: bytes, at: int, before: str = "", extra_args: tuple[str, ...] = ()) -> tuple[int | None, str]:
        """The machine's exit status (None if it had to be stopped) and what it wrote. `before`: what a boot loader does first."""
        file, code = self.work / "image", self.work / "before"
        if before:
            code.with_suffix(".S").write_text(f"{before}\nisb\nb .\n")
            subprocess.run([GCC, "-c", str(code.with_suffix(".S")), "-o", str(code.with_suffix(".o"))], check=True)
            subprocess.run(["aarch64-linux-gnu-objcopy", "-O", "binary", str(code.with_suffix(".o")), str(code)], check=True)
            first = bytearray(code.read_bytes())
            struct.pack_into("<I", first, len(first) - 4, 0x1400_0000 | (ALIGN - len(first) + 4) // 4)  # b to the image
            image, at = bytes(first) + bytes(ALIGN - len(first)) + image, at - ALIGN
        file.write_bytes(image)
        machine = subprocess.Popen([QEMU, "-M", "virt,virtualization=on,gic-version=3", "-cpu", "cortex-a76", "-m", "8G", "-nographic",
                                    "-monitor", "none", "-serial", "stdio", *extra_args, "-device",
                                    f"loader,file={file},addr={at:#x},cpu-num=0,force-raw=on"],
                                   stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        try:
            out, _ = machine.communicate(timeout=self.WAIT)
            return machine.returncode, out.decode(errors="replace")
        except subprocess.TimeoutExpired:
            machine.kill()
            return None, machine.communicate()[0].decode(errors="replace")

    WAIT = 25

    @unittest.skipUnless(QEMU, "needs qemu-system-aarch64")
    def test_from_the_loader_to_el1_and_off(self) -> None:
        status, log = self.run_at(pack.pack(self.loader, self.pieces), LOAD_AT)
        self.assertEqual(status, 0, log)
        self.assertIn("EL1: good", log)
        self.assertNotIn("WRONG", log)
        self.assertRegex(log, r"\[RK3588-LOADER\] entering the EL2 stub at 0x0*40080000\r\n")
        self.assertRegex(log, r"\[RK3588-EL2\] register read iss=0x\w+ pc=0x\w+\r\n")
        self.assertEqual(log.count("[RK3588-EL2] note id=0x0000000000000001 a=0x0000000000000002 b=0x0000000000000003"), 2)
        self.assertIn("[RK3588-EL2] off", log)

    @unittest.skipUnless(QEMU, "needs qemu-system-aarch64")
    def test_interrupts_that_the_boot_loader_left_on(self) -> None:
        status, log = self.run_at(pack.pack(self.loader, self.pieces), LOAD_AT + ALIGN,
                                  "mov x0, #0xf\nmsr S3_4_C12_C9_5, x0\nisb\nmov x0, #1\nmsr S3_0_C12_C12_7, x0")
        self.assertEqual(status, 0, log)
        self.assertIn("EL1: good", log)

    @unittest.skipUnless(QEMU, "needs qemu-system-aarch64")
    def test_device_tree_from_u_boot(self) -> None:
        def number(register: str, value: int) -> str:
            return "\n".join([f"mov {register}, #{value & 0xFFFF}"] + [f"movk {register}, #{value >> n & 0xFFFF}, lsl #{n}" for n in (16, 32, 48)])

        def header(size: int, magic: int = 0xD00DFEED) -> int:
            return int.from_bytes(struct.pack(">II", magic, size), "little")

        last, old = 0x1122_3344_5566_7788, header(0x2000)  # the last word of a tree with 0x1234 bytes; what was there before
        for name, at, first in (("whole", 0x4800_0000, header(0x1234)), ("too long", 0x4800_0000, header(data.FDT_MAX + 1)),
                                ("too short", 0x4800_0000, header(39)), ("no magic", 0x4800_0000, header(0x1000, 0)),
                                ("none", 0, 0), ("in the way", data.FDT_PA, header(0x1000))):
            before = [number("x1", old), number("x2", data.FDT_PA), "str x1, [x2]", number("x0", at)]
            if at:
                before += [number("x1", first), "str x1, [x0]", number("x1", last), "mov x2, #0x1230", "str x1, [x0, x2]"]
            with self.subTest(name):
                status, log = self.run_at(pack.pack(self.loader, self.pieces), LOAD_AT + ALIGN, "\n".join(before))
                self.assertEqual(status, 0, log)
                self.assertIn("EL1: good", log)
                if name == "whole":
                    self.assertIn(f"EL1: device tree {first:#018x} {last:#018x}", log)
                else:
                    self.assertIn("[RK3588-LOADER] no usable device tree from U-Boot", log)
                    self.assertIn(f"EL1: device tree {0:#018x} ", log)

    @unittest.skipUnless(QEMU, "needs qemu-system-aarch64")
    def test_loader_refuses_caches_that_are_on(self) -> None:
        self.WAIT = 5  # it says so and waits 10 s
        _, log = self.run_at(pack.pack(self.loader, self.pieces), LOAD_AT + ALIGN,
                             "mrs x0, sctlr_el2\norr x0, x0, #4\nmsr sctlr_el2, x0")
        self.assertIn("[RK3588-LOADER] FAIL the MMU or the data cache is on: start it with booti", log)
        self.assertNotIn("copy", log)

    @unittest.skipUnless(QEMU, "needs qemu-system-aarch64")
    def test_loader_refuses_to_overwrite_itself(self) -> None:
        self.WAIT = 13  # it waits 10 s and restarts the machine, which then has the image no more
        _, log = self.run_at(pack.pack(self.loader, self.pieces), data.PHYS_BASE + (0x100_0000 - data.PHYS_BASE % 0x20_0000))
        self.assertIn("[RK3588-LOADER] FAIL load the image lower", log)
        self.assertNotIn("copy", log)

    def _dynamic_ram_image(self) -> bytes:
        # Synthetic Apple DT padded into DT_PA so rk3588_ram_patch verifies and relocates both DT and boot_args.
        dt = bytearray(0x100)
        struct.pack_into("<Q", dt, 0x10, data.PHYS_BASE)
        struct.pack_into("<Q", dt, 0x20, data.MEM_SIZE)
        struct.pack_into("<QQ", dt, 0x30, data.PHYS_BASE, data.MEM_SIZE)
        struct.pack_into("<QQ", dt, 0x40, data.TC_PA, 32)
        offsets = {"dram_base": 0x10, "dram_size": 0x20, "memory": 0x30, "trustcache": 0x40, "ramdisk": 0}
        ba = data.boot_args(len(dt))
        ram_plan = pack.make_ram_plan(offsets, len(dt), entry_pa=data.KC_PA)
        pieces = [
            pack.Piece("EL2 stub", data.EL2_PA, self.dyn_el2),
            pack.Piece("program", data.KC_PA, self.dyn_program),
            pack.Piece("device tree", data.DT_PA, bytes(dt)),
            pack.Piece("boot_args", data.BA_PA, ba),
        ]
        return pack.pack(self.dyn_loader, pieces, ram_plan=ram_plan)

    def test_plan(self) -> None:
        image = pack.pack(self.loader, self.pieces)
        _, plan_at, memory = self.loader
        magic, count, size, first, last, entry = pack.PLAN.unpack_from(image, plan_at)
        self.assertEqual((magic, count, size, entry), (pack.PLAN_MAGIC, 2, len(image), data.EL2_PA))
        self.assertEqual((first, last), (data.EL2_PA - 0x10_0000, data.PHYS_BASE + data.MEM_SIZE))
        for i, piece in enumerate(self.pieces):
            at, to, length = pack.COPY.unpack_from(image, plan_at + pack.PLAN.size + i * pack.COPY.size)
            self.assertGreaterEqual(at, memory, "the loader's stack is there")
            self.assertEqual((to, image[at:at + len(piece.content)]), (piece.at, piece.content))
            self.assertEqual(length % pack.LINE, 0)
        dyn_image = self._dynamic_ram_image()
        _, dyn_plan_at, _ = self.dyn_loader
        ram_at = dyn_plan_at + pack.PLAN.size + pack.MOST_COPIES * pack.COPY.size
        ram_fields = pack.RAM_PLAN.unpack_from(dyn_image, ram_at)
        self.assertEqual(ram_fields[0], pack.RAM_PLAN_MAGIC)
        self.assertEqual((ram_fields[5], ram_fields[6], ram_fields[7], ram_fields[8]),
                         (data.PHYS_BASE, data.HIGH_PHYS_BASE, data.HIGH_BANK_BASE, data.LOW_RAM_END))

    @unittest.skipUnless(QEMU, "needs qemu-system-aarch64")
    def test_dynamic_ram_low_and_high_qemu(self) -> None:
        image = self._dynamic_ram_image()
        fdt_path = self.work / "virt.dtb"
        root_props = [(b"#address-cells", struct.pack(">I", 2)), (b"#size-cells", struct.pack(">I", 2))]
        for label, banks, want_ba, want_phys, want_size in (
            ("low-4GB-guess", [(0x4000_0000, 0xF000_0000)], data.BA_PA, data.PHYS_BASE, data.LOW_RAM_END - data.PHYS_BASE),
            ("high-8GB-guess", [(0x4000_0000, 0xF000_0000), (0x1_0000_0000, 0x1_FC00_0000)],
             data.BA_PA + (data.HIGH_PHYS_BASE - data.PHYS_BASE), data.HIGH_PHYS_BASE,
             0x1_FC00_0000 - data.HIGH_PHYS_BASE),
        ):
            with self.subTest(label=label):
                reg = b"".join(struct.pack(">QQ", s, e - s) for s, e in banks)
                fdt_path.write_bytes(build_fdt([(b"memory@0", [(b"reg", reg)], [])], root_props=root_props))
                status, log = self.run_at(
                    image, 0x4040_0000, "movz x0, #0x4010, lsl #16",
                    extra_args=("-device", f"loader,file={fdt_path},addr=0x40100000,force-raw=on"),
                )
                self.assertEqual(status, 0, log)
                self.assertIn(f"EL1-DYN ba={want_ba:#018x} phys={want_phys:#018x} size={want_size:#018x}", log)

    @unittest.skipUnless(QEMU, "needs qemu-system-aarch64")
    def test_dynamic_ram_missing_fdt_refused_before_copy_qemu(self) -> None:
        self.WAIT = 5
        _, log = self.run_at(self._dynamic_ram_image(), 0x4040_0000, "mov x0, xzr")
        self.assertIn("[RK3588-LOADER] FAIL missing or misaligned firmware device tree", log)
        self.assertNotIn("copy", log)

    def test_pieces_that_do_not_fit(self) -> None:
        at = data.TC_PA
        for message, pieces in {
            "overlaps a": [pack.Piece("a", at, bytes(100)), pack.Piece("b", at + 64, b"x")],
            "is not in": [pack.Piece("a", 0x1000, b"x")],
            "multiple of 64": [pack.Piece("a", at + 8, b"x")],
            "at most 8": [pack.Piece(str(i), at + 64 * i, b"x") for i in range(9)],
        }.items():
            with self.subTest(message), self.assertRaisesRegex(pack.PackError, message):
                pack.pack(self.loader, pieces)

    def test_for_the_chip(self) -> None:
        pack.build_loader(pack.RK3588, self.work)
        pack.build_el2(pack.RK3588, self.work)
        pack.build_loader(pack.RK3588, self.work, dynamic_ram=True)
        pack.build_el2(pack.RK3588, self.work, dynamic_ram=True)
        for name in ("loader.elf", "el2.elf", "loader_dyn.elf", "el2_dyn.elf"):
            code = subprocess.run(["aarch64-linux-gnu-objdump", "-d", str(self.work / name)], check=True, capture_output=True, text=True).stdout
            self.assertIn("#0xfeb5, lsl #16", code, "the console's address")
            self.assertNotRegex(code, r"\t(ldxr|stxr|ldaxr|stlxr|cas|ldadd|swp)\w*\t", "no atomics with the MMU off")


if __name__ == "__main__":
    unittest.main()
