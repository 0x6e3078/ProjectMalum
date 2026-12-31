"""elflink.py gives the same bytes as ld.lld for the same objects and script, and refuses what it can't link."""

import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(Path(__file__).resolve().parent))
import source_tree  # noqa: E402,F401
import build_malum_kext as kext  # noqa: E402
import clang_tools  # noqa: E402
import elflink  # noqa: E402

TOOLS = ("clang", "ld.lld", "llvm-objcopy", "llvm-nm")
# lld's own optimisations are off: it would merge equal strings and shorten ADRP+ADD pairs.
LLD = ("ld.lld", "-O0", "--icf=none", "--no-relax", "-z", "max-page-size=16384")
FLAGS = ["-ffreestanding", "-O2", "-ffunction-sections", "-fdata-sections", "-fno-pic", "-mgeneral-regs-only"]
A_CPP = """
extern "C" { long table[4] = {1, 2, 3, 4}; extern int shared; extern long far_away; long far_call(long); }
template <typename T> __attribute__((noinline)) T twice(T v) { return v * 2 + shared; }
static const char *const names[] = {"first", "second"};
__attribute__((section(".text.entry"))) extern "C" long _start(long i) {
    shared = 7;
    far_away += i;
    return far_call(twice<long>(i)) + table[i & 3] + names[i & 1][0];
}
extern "C" int unused_function(void) { return 99; }
extern "C" int kept_function(void) { return 5; }
"""
B_CPP = """
extern "C" { int shared; long far_away = 3; short halves[3] = {1, 2, 3}; unsigned char bytes[5];
long external(long); }
template <typename T> __attribute__((noinline)) T twice(T v) { return v * 2 + shared; }
extern "C" long far_call(long v) { bytes[1] = 1; return twice<long>(v) + halves[v & 1] + bytes[2] + external(v); }
"""
SCRIPT = """
ENTRY(_start)
external = 0xfffffe0008123450;
SECTIONS {
  . = 0xfffffe0008000000;
  .rodata : ALIGN(16) { *(.rodata*) }
  _ro_end = .;
  . = 0xfffffe0008040000;
  .text_far : ALIGN(16) { */b.o(.text*) }
  . = ALIGN(64);
  .text : { *(.text.entry) *(EXCLUDE_FILE(*/b.o) .text*) }
  ASSERT(SIZEOF(.text) < 0x1000, "too big")
  . = 0xfffffe000a000000;
  .data : ALIGN(16) { KEEP(*(.data.table)) *(.data*) }
  .bss (NOLOAD) : ALIGN(16) { __bss_start = .; *(.bss*) *(COMMON) . = ALIGN(16); __bss_end = .; }
  /DISCARD/ : { *(.comment) *(.note*) *(.eh_frame*) }
}
"""


@unittest.skipUnless(all(map(shutil.which, TOOLS)), "needs clang and lld")
class AgainstLld(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.dir = Path(tmp.name)

    def compile(self, name, text, *flags):
        src = self.dir / name
        src.write_text(text)
        obj = src.with_suffix(".o")
        subprocess.run(["clang", clang_tools.TARGET, *(flags or FLAGS), "-c", src, "-o", obj], check=True)
        return obj

    def compare(self, objects, script, keep=()):
        ld, elf, raw = self.dir / "t.ld", self.dir / "t.elf", self.dir / "t.bin"
        ld.write_text(script)
        subprocess.run([*LLD, "-T", ld, "--gc-sections", *(x for k in keep for x in ("-u", k)), *objects, "-o", elf],
                       check=True)
        ours = elflink.link([(str(o), o.read_bytes()) for o in objects], script, keep=keep, gc=True)
        for name, (_, data, _, nobits) in ours.sections.items():
            if not nobits:
                subprocess.run(["llvm-objcopy", "-O", "binary", "-j", name, elf, raw], check=True)
                self.assertEqual(data, raw.read_bytes(), name)
        subprocess.run(["llvm-objcopy", "-O", "binary", "-j", ".text", "-j", ".rodata", elf, raw], check=True)
        lines = [line.split() for line in subprocess.check_output(["llvm-nm", elf], text=True).splitlines()]
        theirs = {p[2]: int(p[0], 16) for p in lines if len(p) == 3 and p[1].isupper()}
        self.assertEqual(theirs, {n: ours.symbols.get(n) for n in theirs})
        return ours

    def test_small_program(self):
        objects = [self.compile("a.cpp", A_CPP), self.compile("b.cpp", B_CPP)]
        linked = self.compare(objects, SCRIPT, keep=("kept_function",))
        self.assertEqual(linked.entry, "_start")
        self.assertIn("kept_function", linked.symbols)
        self.assertNotIn("unused_function", linked.symbols)
        self.assertEqual(linked.sections[".bss"][2] % 16, 0)

    def test_driver_suite(self):
        build = self.dir / "kext"
        subprocess.run([sys.executable, ROOT / "core/kext/build_malum_kext.py", "--compile-only", "--synthetic-kpi",
                        "--build-dir", build], check=True, stdout=subprocess.DEVNULL)
        objects = [build / (Path(s).stem + ".o") for s in kext.SOURCES]
        script = kext.generate_linker_script(build / "vma2_kpi_addrs.ld")
        linked = self.compare(objects, script, keep=kext.LINK_ROOTS)
        self.assertGreater(len(linked.data(".text")), 200_000)

    def test_flat_image(self):
        obj = self.compile("a.S", ".text\n.globl _start\n_start: ret\n.data\n.quad _start\n", "-c")
        script = "SECTIONS { . = 0x1000; .text : { *(.text) } . = ALIGN(64); .data : { *(.data) } }"
        linked = elflink.link([(str(obj), obj.read_bytes())], script)
        self.assertEqual(linked.binary(), bytes.fromhex("c0035fd6") + bytes(60) + (0x1000).to_bytes(8, "little"))
        self.assertEqual(linked.binary(".text"), bytes.fromhex("c0035fd6"))

    def refuse(self, text, why, script="SECTIONS { . = 0x1000; .text : { *(.text*) } }", **options):
        obj = self.compile("bad.S", text, "-c")
        with self.assertRaisesRegex(elflink.LinkError, why):
            elflink.link([(str(obj), obj.read_bytes())], script, **options)

    def test_refusals(self):
        self.refuse(".text\nbl nowhere\n", "undefined: nowhere")
        self.refuse(".text\nbl target\n", "out of reach", defsyms={"target": 0x20000000})
        self.refuse(".text\nldr x0, [x1, #:lo12:target]\n", "not aligned", defsyms={"target": 0x1004})
        self.refuse(".text\nadrp x0, :got:target\n", "unknown relocation", defsyms={"target": 0x1000})
        # A constructor nobody would run, or data in a part that must be pure code
        self.refuse('.text\nret\n.section .init_array,"aw",%init_array\n.quad 0\n', r"no place for .*init_array")
        self.refuse(".text\nret\n.data\n.quad 1\n", r"no place for .*\.data")
        two = "SECTIONS { . = 0x1000; .text : { *(.text*) } . = 0x100; .data : { *(.data*) } }"
        self.refuse(".text\nret\n", "goes back", two)
        self.refuse(".text\nret\n", "just no", "SECTIONS { .text : { *(.text*) } } ASSERT(SIZEOF(.text) == 0, \"just no\")")
        small = "MEMORY { slot (rx) : ORIGIN = 0x1000, LENGTH = 0x4 } SECTIONS { .text : { *(.text*) } > slot }"
        self.refuse(".text\nret\nret\n", "4 bytes behind the region", small)

    def test_twice_defined(self):
        a = self.compile("a.S", ".globl f\nf: ret\n", "-c")
        b = self.compile("b.S", ".globl f\nf: ret\n", "-c")
        with self.assertRaisesRegex(elflink.LinkError, "f is defined twice"):
            elflink.link([(str(o), o.read_bytes()) for o in (a, b)], "SECTIONS { .text : { *(.text*) } }")


class OldClang(unittest.TestCase):
    """Clang 14 is what Debian 12 has, and the newest from Apple for macOS 12. Newer ones take both of these."""

    def test_assembly_may_use_vectors(self):
        commands = []
        with tempfile.TemporaryDirectory() as tmp, mock.patch.object(clang_tools.subprocess, "run") as run:
            run.side_effect = lambda command, **_: (commands.append(command), Path(command[-1]).write_bytes(b""))
            clang_tools.compile_objects(Path(tmp), [Path("a.c"), Path("b.S")], ["-O2", "-mgeneral-regs-only"])
        self.assertIn("-mgeneral-regs-only", commands[0])
        self.assertNotIn("-mgeneral-regs-only", commands[1])
        self.assertIn("-O2", commands[1])

    def test_no_type_builtins_it_lacks(self):
        for folder in ("core", "drivers", "boards"):
            for path in (ROOT / folder).rglob("*.[ch]pp"):
                self.assertNotRegex(path.read_text(encoding="utf-8"), r"\b__(remove_\w+|decay|add_\w+)(_t)?\(", path)


if __name__ == "__main__":
    unittest.main()
