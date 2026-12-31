"""The whole NVMe driver against QEMU's emulated drive (nvme_qemu.cpp says how, and what this can't show).

The default is a short run. MALUM_NVME_QEMU=full adds more rounds, a slow drive and deliberate mistakes in the driver
that the test has to find (some minutes)."""

import array
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

import source_tree

TESTS = Path(__file__).resolve().parent
KEXT = source_tree.KEXT
FULL = os.environ.get("MALUM_NVME_QEMU") == "full"
MIXED, HICCUP, DEAD, GONE, AGAIN, BAD, SILENT, STUBBORN, LONGER, SLOW, LATE = range(1, 12)
START_DRIVE, SECOND_DRIVE, GOING_DOWN = range(1, 4)
FIRST, REGION, TABLES, DISK, CPUS, UNIT = 1 << 20, 8 << 20, 128 << 20, 256 << 20, 8, 512
MASK = (1 << 64) - 1
# The test drives the driver itself, so the start ends before IOKit, with the drive online.
STOP = ('        quarantine_exposed_driver(drv, "IOService provider init failed");\n', "")
# QEMU's GICv2m takes messages at this address for interrupts from 80 on; the Pi's MIP1 has another.
MESSAGE = [("messageAddress = 0xff'ffff'f000", "messageAddress = 0x0802'0040"), ("nvmeVector = 8,", "nvmeVector = 80,")]
# A chip that is read-only but for one drive. The Pi isn't, so it only is in this test.
ONE_DRIVE = ("""inline constexpr bool kReadOnly = false;
inline bool may_write(const char *) noexcept {
    return true;
}
""", """inline constexpr bool kReadOnly = true;
inline bool may_write(const char *serial) noexcept {
    return serial[0] == 't' && serial[1] == 'e' && serial[2] == 's' && serial[3] == 't' && serial[4] == 0;
}
""")
FLAGS = """--target=aarch64-none-elf -std=c++20 -O2 -ffreestanding -nostdinc++ -nostdlib -ffixed-x18 -mcpu=cortex-a76
-mgeneral-regs-only -mstrict-align -fno-pic -fno-exceptions -fno-rtti -fno-stack-protector -fno-threadsafe-statics
-fno-use-cxa-atexit -fno-builtin -Wall -Wextra -Werror""".split()


def replaced(text, changes):
    for old, new in changes:
        assert text.count(old) == 1, old
        text = text.replace(old, new)
    return text


class TestNvmeQemu(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        for tool in ("qemu-system-aarch64", "clang++", "ld.lld"):
            if not shutil.which(tool):
                raise unittest.SkipTest(f"no {tool}")
        cls.tmp = tempfile.TemporaryDirectory(dir=os.environ.get("MALUM_NVME_QEMU_DIR"))
        cls.addClassCleanup(cls.tmp.cleanup)
        cls.work = Path(cls.tmp.name)
        cls.program = cls.build("driver")

    @classmethod
    def build(cls, name, *changes):
        out = cls.work / name
        out.mkdir()
        subprocess.run([sys.executable, KEXT / "gen_vma2_kpi.py", "--synthetic", "--out-dir", out],
                       check=True, capture_output=True)
        files = {name: (KEXT / name).read_text() for name in ("nvme_bcm2712.cpp", "nvme_drive_code.hpp",
                                                              "nvme_smart_uc.hpp", "quiesce_policy.hpp")}
        for old, new in (STOP, *changes):
            assert sum(text.count(old) for text in files.values()) == 1, old
            files = {name: text.replace(old, new) for name, text in files.items()}
        for name, text in files.items():
            (out / name).write_text(text)
        (out / "rp1_msi.hpp").write_text(replaced((KEXT / "rp1_msi.hpp").read_text(), MESSAGE))
        subprocess.run(["clang++", *FLAGS, "-I", out, *KEXT.includes, "-c", TESTS / "nvme_qemu.cpp", "-o",
                        out / "nvme.o"], check=True)
        # What only the unused publishing to IOKit calls stays at address 0, where a call would be a fault.
        subprocess.run(["ld.lld", "-static", "--image-base=0x40080000", "-z", "noseparate-code",
                        "--unresolved-symbols=ignore-all", out / "nvme.o", "-o", out / "nvme.elf"], check=True)
        return out / "nvme.elf"

    def disk(self):
        path = self.work / "disk.img"
        path.unlink(missing_ok=True)
        with path.open("wb") as f:
            f.truncate(DISK)
        return path

    def boot(self, scenario, disk, *, program=None, rounds=60, seed=1, pollers=0, irq=0, start=0, nvme="", drive="",
             serial="test", blockdev=None, timeout=600):
        words = [scenario, rounds, seed, pollers, irq, start]
        done = subprocess.run(
            ["qemu-system-aarch64", "-M", "virt,gic-version=2,virtualization=on,highmem-ecam=off", "-cpu",
             "cortex-a76", "-smp", str(CPUS), "-m", "66G", "-object", "memory-backend-ram,id=ram,size=66G,reserve=off",
             "-machine", "memory-backend=ram", "-accel", "tcg,thread=multi", "-display", "none", "-monitor", "none",
             "-serial", "stdio", "-semihosting", "-nodefaults", "-no-reboot", "-kernel", program or self.program,
             "-drive", blockdev or f"file={disk},format=raw,if=none,id=disk,discard=unmap{drive}",
             "-device", f"nvme,serial={serial},drive=disk,addr=1,mdts=5{nvme}",
             *(x for i, w in enumerate(words)
               for x in ("-device", f"loader,addr={0x4f000000 + 4 * i:#x},data={w},data-len=4"))],
            capture_output=True, text=True, timeout=timeout, stdin=subprocess.DEVNULL)
        numbers = {k: int(v) for k, v in re.findall(r"(\w+)=(\d+)", "".join(
            line for line in done.stdout.splitlines() if line.startswith("RESULT")))}
        if FULL:
            print(f"\n  scenario {scenario} seed {seed}: {numbers}", file=sys.stderr)
        return done, numbers

    def passes(self, *args, **kwargs):
        done, numbers = self.boot(*args, **kwargs)
        self.assertEqual(done.returncode, 0, done.stdout[-6000:] + done.stderr[-2000:])
        self.assertIn("PASSED", done.stdout)
        self.assertEqual(numbers["combined"], 1)
        return numbers

    def check_disk(self, path):
        """The image file itself, without the driver: every unit is where it belongs, whole, and the newest."""
        written = 0
        with path.open("rb") as f:
            for cpu in range(CPUS):
                f.seek(TABLES + cpu * REGION // UNIT * 4)
                table = array.array("I", f.read(REGION // UNIT * 4))
                f.seek(FIRST + cpu * REGION)
                data = f.read(REGION)
                for n, generation in enumerate(table):
                    unit = (FIRST + cpu * REGION) // UNIT + n
                    have = data[n * UNIT:(n + 1) * UNIT]
                    if not generation:
                        self.assertFalse(any(have), f"unit {unit} should be empty")
                        continue
                    base = unit * 0x9e3779b97f4a7c15 & MASK ^ generation * 0xc2b2ae3d27d4eb4f & MASK
                    want = [(base ^ i * 0x165667b19e3779f9 & MASK) * 0xd6e8feb86659fd93 & MASK for i in range(64)]
                    want[:2] = unit, generation
                    self.assertEqual(have, struct.pack("<64Q", *want), f"unit {unit} generation {generation}")
                    written += 1
        self.assertGreater(written, 10000)

    def mixed(self, **kwargs):
        disk = self.disk()
        n = self.passes(MIXED, disk, **kwargs)
        for what in ("reads", "writes", "flushes", "trims", "trimmed"):
            self.assertGreater(n[what], 0, what)
        self.assertEqual((n["resets"], n["errors"], n["failed"]), (0, 0, 0))
        self.assertGreater(n["single_pages"], 0)
        self.check_disk(disk)
        return n, disk

    def test_data_flush_and_trim(self):
        for seed in range(1, 6 if FULL else 2):
            with self.subTest(seed=seed):
                n, disk = self.mixed(seed=seed, rounds=400 if FULL else 60, pollers=(0, 0, 4, 63, 1, 0)[seed])
                self.assertEqual(n["msix"], 0)
                self.passes(AGAIN, disk)

    def test_only_the_named_drive_is_written_to(self):
        program = self.build("one_drive", ONE_DRIVE)
        _, disk = self.mixed(program=program, seed=6)
        self.passes(AGAIN, disk, program=program)
        for serial in ("tes", "test1", "other"):
            with self.subTest(serial=serial):
                disk = self.disk()
                done, _ = self.boot(MIXED, disk, program=program, seed=6, rounds=5, serial=serial)
                self.assertRegex(done.stdout, "Online!.* TRIM=0 ")
                self.assertIn("FAILED", done.stdout)  # the test's own writes were refused
                self.assertEqual(disk.stat().st_blocks, 0, "something was written")

    def test_interrupts(self):
        n, _ = self.mixed(irq=1, seed=11, rounds=400 if FULL else 60)
        self.assertEqual(n["msix"], 1)
        self.assertGreater(n["interrupts"], 100)
        self.assertGreater(n["sleeps"], 0)

    def test_4k_sectors(self):
        self.mixed(seed=21, nvme=",logical_block_size=4096,physical_block_size=4096")

    def test_drive_that_loses_commands(self):
        for irq in (0, 1) if FULL else (0,):
            with self.subTest(irq=irq):
                disk = self.disk()
                n = self.passes(HICCUP, disk, seed=31, irq=irq)
                self.assertEqual(n["resets"], 4)
                self.check_disk(disk)
                self.passes(AGAIN, disk)

    def test_drive_that_loses_the_reset_too(self):
        for irq in (0, 1) if FULL else (0,):
            with self.subTest(irq=irq):
                disk = self.disk()
                n = self.passes(LONGER, disk, seed=32, irq=irq)
                self.assertEqual(n["resets"], 2)
                self.check_disk(disk)
                self.passes(AGAIN, disk)

    def test_drive_that_resets_slowly(self):
        for irq in (0, 1) if FULL else (0,):
            with self.subTest(irq=irq):
                disk = self.disk()
                n = self.passes(SLOW, disk, seed=33, irq=irq)
                self.assertEqual(n["resets"], 2)
                self.check_disk(disk)
                self.passes(AGAIN, disk)

    def test_health_log_that_takes_long(self):
        disk = self.disk()
        n = self.passes(LATE, disk, seed=34)
        self.assertEqual((n["resets"], n["errors"], n["failed"]), (0, 0, 0))
        self.assertGreater(n["slowest_ms"], 2900)  # the others had to wait for it
        self.check_disk(disk)
        self.passes(AGAIN, disk)

    def test_drive_that_stops_answering(self):
        for scenario in (DEAD, GONE, SILENT, STUBBORN):
            for irq in (0, 1) if FULL else (0,):
                with self.subTest(scenario=scenario, irq=irq):
                    n = self.passes(scenario, self.disk(), seed=41, irq=irq)
                    self.assertEqual(n["resets"], 1)
                    self.assertGreater(n["failed"], 0)
                    self.assertLess(n["slowest_ms"], 30000)

    def test_panic_only_for_the_start_drive(self):
        for scenario, start, panics in ((GONE, START_DRIVE, 1), (SILENT, START_DRIVE, 1), (GONE, SECOND_DRIVE, 0),
                                        (GONE, GOING_DOWN, 0), (LONGER, START_DRIVE, 0), (MIXED, START_DRIVE, 0)):
            with self.subTest(scenario=scenario, start=start):
                n = self.passes(scenario, self.disk(), seed=42, start=start)
                self.assertEqual(n["panics"], panics)

    def test_unreadable_units(self):
        first = FIRST // UNIT
        rules = "".join(
            f",inject-error.{i}.event=none,inject-error.{i}.iotype=read,inject-error.{i}.errno=5,"
            f"inject-error.{i}.sector={first + unit},inject-error.{i}.once={once}"
            for i, (unit, once) in enumerate([(1000, "on"), (3000, "off")]))
        self.passes(BAD, None, blockdev=f"if=none,id=disk,driver=blkdebug,image.driver=raw,"
                                        f"image.file.driver=file,image.file.filename={self.disk()}{rules}")

    @unittest.skipUnless(FULL, "MALUM_NVME_QEMU=full")
    def test_slow_drive_is_not_a_dead_one(self):
        n, _ = self.mixed(seed=51, rounds=12, drive=",throttling.bps-total=2500000")
        self.assertGreater(n["slowest_ms"], 5000)  # longer than the time a silent drive gets

    @unittest.skipUnless(FULL, "MALUM_NVME_QEMU=full")
    def test_mistakes_are_found(self):
        # Each has to show as what it is: a run can fail for another reason, which would prove nothing.
        wrong_data, not_done = r"FAIL line \d+: holds\(", r"FAIL line \d+: failures_allowed"
        never_ended = "FAIL: a request never ended"
        mistakes = {
            "every command one block too far": (
                MIXED, wrong_data,
                [("    io.cdw10 = static_cast<uint32_t>(lba & 0xFFFFFFFFULL);\n",
                  "    io.cdw10 = static_cast<uint32_t>((lba + 1u) & 0xFFFFFFFFULL);\n")]),
            "a single page one block too far": (
                MIXED, wrong_data, [("prp1_dma, 0ULL, block, nblocks_minus_1,",
                                     "prp1_dma, 0ULL, block + 1u, nblocks_minus_1,")]),
            "one wrong page in a long list": (
                MIXED, wrong_data,
                [("prp_list[list_count++] = dma_addr;",
                  "prp_list[list_count] = dma_addr + (list_count == 20u ? 4096u : 0u), ++list_count;")]),
            "writes that a reset cut short not repeated": (
                HICCUP, not_done, [("(!is_write || aborted(d, win_slot[k]))", "!is_write")]),
            "offline after one reset that failed": (
                LONGER, "marking offline", [("kTries = 3u", "kTries = 1u")]),
            "a drive that's gone gets all of CAP.TO": (
                GONE, r"FAIL line \d+: gave_up_ms",
                [("        if (gone(csts, now_usec())) return true;\n", "(void)gone;")]),
            "offline at the first look that reads all ones": (
                SLOW, "slow reset: .* online=0", [("kNvmeGoneUs = 1000000u", "kNvmeGoneUs = 0u")]),
            "all ones counted across breaks": (
                SLOW, "slow reset: .* online=0", [("            counting = false;\n", "")]),
            "a second for the health log": (
                LATE, "executing reset recovery", [("kHealthTimeoutUs = 5000000ULL", "kHealthTimeoutUs = 1000000ULL")]),
            "a second for every reset": (
                SLOW, "slow reset: .* online=0",
                [("wait_us = static_cast<uint64_t>(d.timeout_ms) * 1000ULL", "wait_us = 1000000u + 0u * d.timeout_ms")]),
            # The next command in that slot gets the wrong data or the wrong answer, or the drive's answer fits none.
            "a slot given back before its command ended": (
                MIXED, f"{wrong_data}|{not_done}|executing reset recovery",
                [("        bool ok = await_io(d, win_slot[k], 5000000ULL, lowqd_read_bytes);\n",
                  "        bool ok = win_cnt[k] == 7u || await_io(d, win_slot[k], 5000000ULL, lowqd_read_bytes);\n")]),
            "a buffer of a type that has no addresses to ask for": (
                MIXED, r"FAIL line \d+: o->kind == Kind::General",
                [("d.vptr_cache.matches(vptr)) return true;", "d.vptr_cache.slot0 != 0u) return true;")]),
            "an offline drive that still has the bus": (
                SILENT, r"FAIL line \d+: \(reg\(kEcamDrive \+ 4u\) & 4u\) == 0u",
                [("    const bool stopped = static_cast<bool>(stop_controller_dma(d));\n",
                  "    const bool stopped = true;\n")]),
            "requests that end while the drive still has the bus": (
                STUBBORN, r"FAIL line \d+: still_waits",
                [("    if (!stopped) return false;\n", "")]),
            "requests of a dead drive that never end": (
                DEAD, never_ended, [("    d.io.fail_issued();\n    wake_done_locked(d);\n    return true;\n",
                                     "    return true;\n")]),
            "a drive that is stopped late, and nobody told": (
                STUBBORN, never_ended,
                [("if (!stop_dma_and_end_io_locked(d))\n", "if (!stop_controller_dma(d))\n")]),
            "a panic during a shutdown": (
                MIXED, r"FAIL line \d+: g_kernel.panics ==",
                [(" && kpi_get_system_inshutdown() == 0", "")], START_DRIVE),
            "a panic for a drive that macOS didn't start from": (
                GONE, r"FAIL line \d+: g_kernel.panics ==",
                [("    __atomic_store_n(&g_has_root, has_root, __ATOMIC_RELEASE);\n    if (!has_root || ",
                  "    __atomic_store_n(&g_has_root, true, __ATOMIC_RELEASE);\n    (void)has_root;\n    if (")], SECOND_DRIVE),
            "a panic with the driver's lock held": (
                GONE, r"FAIL line \d+: !l.held",
                [("        kpi_panic(", "        kpi_IOLockLock(g_nvme->lock), kpi_panic(")], START_DRIVE),
            "a panic where the drive is given up": (
                GONE, r"FAIL line \d+: cpu\(\) == kCpus - 1u",
                [("    wake_offline_waiters_locked(d);\n    return false;\n",
                  "    wake_offline_waiters_locked(d);\n    kpi_panic(\"too early\");\n    return false;\n")], START_DRIVE),
            "a thread each time root is looked for": (
                GONE, r"FAIL line \d+: g_kernel.started ==",
                [("!has_root || __atomic_exchange_n(&g_lost_thread_started, true, __ATOMIC_ACQ_REL)", "!has_root")],
                START_DRIVE),
        }
        for n, (name, (scenario, symptom, changes, *start)) in enumerate(mistakes.items()):
            with self.subTest(name):
                done, _ = self.boot(scenario, self.disk(), program=self.build(f"mistake{n}", *changes), seed=61,
                                    start=start[0] if start else 0)
                self.assertNotEqual(done.returncode, 0)
                self.assertRegex(done.stdout, symptom)


if __name__ == "__main__":
    unittest.main()
