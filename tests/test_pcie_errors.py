"""pcie_errors.hpp: finds the error bits in a configuration space, clears only what it has read, and isn't fooled by a device
that doesn't answer."""

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

import source_tree

DRIVER = r"""
#include "pcie_errors.hpp"
#include <cassert>
#include <map>
using namespace malum::pcie;

struct Config {
    std::map<uint32_t, uint32_t> regs;
    bool gone = false;
    int writes = 0;
    uint32_t read(uint32_t off) {
        assert(off % 4 == 0 && off < 0x1000);
        return gone ? 0xffffffffu : regs[off];
    }
    void write(uint32_t off, uint32_t v) { /* the status bits are cleared by writing 1 */
        ++writes;
        if (off == 0x78) regs[off] = (v & 0xffffu) | (regs[off] & ~v & 0xffff0000u);
        else regs[off] &= ~v;
    }
};

int main() {
    Config c;
    c.regs = {{0x00, 0xa809144d}, {0x04, 0x00100006}, {0x34, 0x40}, {0x40, 0x00037001}, {0x70, 0x00020010},
              {0x78, 0x00012830}, {0x80, 0x10130000}, {0x100, 0x14820003}, {0x148, 0x00020001},
              {0x14c, 1u << 14}, {0x158, (1u << 12) | (1u << 6)}};
    LinkErrors e = link_errors(c, false);
    assert(e.answered && e.link == 0x1013 && e.device == 1 && e.any() && e.signal() && c.writes == 0);
    assert(e.uncorrectable == LinkErrors::kCompletionTimeout);
    assert(e.correctable == (LinkErrors::kReplayTimeout | LinkErrors::kBadTlp));
    e = link_errors(c, true); /* still tells what it clears */
    assert(e.any() && (c.regs[0x78] & 0xffffu) == 0x2830); /* Device Control as before */
    e = link_errors(c, false);
    assert(e.answered && !e.any() && !e.signal());
    c.regs[0x14c] = LinkErrors::kCompletionTimeout; /* a drive that hangs, on a link that is fine */
    e = link_errors(c, false);
    assert(e.any() && !e.signal());
    c.regs[0x100] = 0; /* no AER */
    e = link_errors(c, false);
    assert(e.answered && e.link == 0x1013 && !e.uncorrectable && !e.correctable);
    c.regs[0x100] = 0x10020003; /* a list that goes round in circles ends */
    c.regs[0x40] = 0x00034001;
    e = link_errors(c, true);
    assert(e.answered && !e.link && !e.any());
    c.gone = true;
    c.writes = 0;
    e = link_errors(c, true);
    assert(!e.answered && !e.any() && !e.signal() && c.writes == 0);
}
"""


class TestPcieErrors(unittest.TestCase):
    def test_bits(self):
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            self.skipTest("no host C++ compiler")
        with tempfile.TemporaryDirectory() as tmp:
            source, exe = Path(tmp) / "driver.cpp", Path(tmp) / "driver"
            source.write_text(DRIVER)
            subprocess.run([cxx, "-std=c++20", "-Wall", "-Wextra", "-Werror", *source_tree.KEXT.includes, source, "-o", exe], check=True)
            subprocess.run([exe], check=True, timeout=30)


if __name__ == "__main__":
    unittest.main()
