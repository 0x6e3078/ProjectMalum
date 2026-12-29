// SPDX-License-Identifier: MIT
#include "g610_as.hpp"
#include "g610_bind.hpp"
#include <cstdio>
#include <cstdlib>

using namespace malum::g610;
#define CHECK(x)                                                                                             \
    do {                                                                                                     \
        if (!(x)) {                                                                                          \
            std::fprintf(stderr, "line %d: %s\n", __LINE__, #x);                                             \
            std::abort();                                                                                    \
        }                                                                                                    \
    } while (0)

alignas(4096) static uint64_t pool[8][512];
struct Mmu {
    uint32_t reg[0x2800 / 4]{};
    unsigned commands{};
    bool stuck{}, refault{};
    uint32_t rd32(unsigned off) { return reg[off / 4]; }
    void wr32(unsigned off, uint32_t v) {
        if (off == 0x2458) {
            constexpr uint32_t order[] = {2, 5, 1};
            CHECK(v == order[commands++ % 3]);
            if (stuck) reg[0x2468 / 4] = 1;
        }
        if (off == 0x2004 && !refault) reg[0x2000 / 4] &= ~v;
        reg[off / 4] = v;
    }
};

int main() {
    constexpr uint64_t pa = 0x100000000;
    Tables t(pool[0], pa, 8, 40);
    CHECK(t.root() == pa);
    MalumMaliVmBind slots[2]{};
    Bindings a(1, slots, 2);
    Buffer buffer{1, 42, 0x4000, true, false};
    buffer.references = 1;
    CHECK(!buffer.mapped(2));
    buffer.exported = true;
    CHECK(buffer.mapped(2) && !buffer.mapped(1));
    MalumMaliVmBind op{42, MALUM_MALI_BIND_NOEXEC, 4096, 0x1ff000, 0x3000};
    CHECK(!a.bind(op, nullptr));
    buffer.owner = 2;
    CHECK(!a.bind(op, &buffer));
    buffer.owner = 1;
    auto bad = op;
    bad.bo_offset = ~4095ULL;
    CHECK(!a.bind(bad, &buffer));
    bad = op;
    bad.gpu_va = 1ULL << 47;
    CHECK(!a.bind(bad, &buffer));
    bad = op;
    bad.flags = 0;
    CHECK(!a.bind(bad, &buffer));
    bad = op;
    bad.gpu_va += 1;
    CHECK(!a.bind(bad, &buffer));
    CHECK(a.bind(op, &buffer) && !a.bind(op, &buffer) && a.references(42));
    CHECK(!a.stream(~7ULL, 8) && a.stream(0x1ff000, 0x3000));
    uint32_t removed{};
    CHECK(a.bind({0, 0, 0, 0x200000, 4096}, nullptr, &removed));
    CHECK(removed == 42 && a.references(removed));
    CHECK(!a.stream(0x1ff000, 4096 + 8) && a.stream(0x201000, 4096));
    CHECK(t.map(0x1ff000, 0x201000, 4096, true, false, false) &&
          t.map(0x201000, 0x203000, 4096, true, false, false));
    CHECK(pool[0][0] == pa + 4099 && pool[1][0] == pa + 8195);
    CHECK(((pool[3][511] >> 8) & 3) == 3); // WB internal shareability
    CHECK(pool[3][511] == ((1ULL << 54) | 0x201743));
    CHECK(!pool[4][0] && pool[4][1] == ((1ULL << 54) | 0x203743));
    t.remove(0x201000, 4096);
    CHECK(!pool[4][1] && pool[3][511] && t.used_bytes() == 5 * 4096);
    t.flushed();
    CHECK(t.map(0x201000, 0x304000, 4096, false, false, true));
    CHECK(((pool[4][1] >> 8) & 3) == 0); // NC stays non-shareable
    CHECK(pool[4][1] == ((1ULL << 54) | 0x3044c7));
    // A failed map takes back its part and leaves the rest alone.
    CHECK(!t.map(0x200000, 0x300000, 8192, false, false, false) && t.root() == pa);
    CHECK(!pool[4][0] && pool[4][1] == ((1ULL << 54) | 0x3044c7));
    Tables small(pool[0], pa, 3, 40);
    CHECK(!small.map(0, 0, 4096, true, false, false) && small.root() == pa);
    // An emptied leaf table is used again, but only after the flush.
    Tables few(pool[0], pa, 4, 40);
    uint64_t bytes = 0;
    CHECK(few.map(0, 0x300000, 8192, true, false, false) && few.used_bytes() == 4 * 4096);
    CHECK(!few.take_dirty(bytes) && bytes == 4 * 4096 && !few.take_dirty(bytes) && !bytes);
    few.remove(0, 4096);
    CHECK(few.take_dirty(bytes) == 3 * 4096 && bytes == 8);
    few.remove(4096, 4096);
    CHECK(!pool[2][0] && !few.map(0x200000, 0x300000, 4096, true, false, false));
    few.flushed();
    CHECK(few.map(0x200000, 0x300000, 4096, true, false, false) && pool[2][1] == pa + 3 * 4096 + 3);
    CHECK(!few.map(0, 0x300000, 4096, true, false, false) && few.used_bytes() == 4 * 4096);
    Tables invalid(pool[0], pa, 8, 40);
    CHECK(!invalid.map(0, 1ULL << 40, 4096, false, false, false));
    Tables alias(pool[0], pa, 8, 40);
    CHECK(!alias.map(0, pa, 4096, false, false, false));
    Tables last(pool[0], pa, 8, 40);
    CHECK(last.map((1ULL << 48) - 4096, 0x300000, 4096, false, true, true));
    CHECK(pool[3][511] == 0x3004c7);

    Mmu regs;
    Features f{};
    f.mmu = 0x2830;
    f.spaces = 3;
    unsigned waited = 0;
    AddressSpaces spaces(regs, f, [&](unsigned us) { waited += us; });
    CHECK(!spaces.install(2, pa) && !spaces.install(1, pa + 4) && !regs.commands);
    regs.reg[0x2000 / 4] = 1u << 17;
    CHECK(spaces.install(1, pa) && regs.rd32(0x2444) == 1 && regs.rd32(0x2450) == 63);
    Fault fault{};
    CHECK(!spaces.fault(1, fault));
    regs.reg[0x2000 / 4] |= 2;
    regs.reg[0x245c / 4] = 0x3c2;
    regs.reg[0x2460 / 4] = 4096;
    regs.reg[0x2464 / 4] = 1;
    CHECK(spaces.fault(1, fault) && fault.va == pa + 4096 && fault.status == 0x3c2);
    CHECK(spaces.install(1, 0) && !spaces.fault(1, fault) && regs.rd32(0x2470) == 1);
    regs.refault = true;
    regs.reg[0x2000 / 4] |= 2;
    CHECK(spaces.install(1, 0) && spaces.fault(1, fault));
    CHECK(!spaces.install(1, pa));
    const auto before = regs.commands;
    regs.stuck = true;
    CHECK(!spaces.install(1, pa) && waited == 100000 && regs.commands == before + 1);
}
