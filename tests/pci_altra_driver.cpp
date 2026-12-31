// SPDX-License-Identifier: MIT
/* pci_altra.hpp with made-up configuration spaces. Prints "ok". */
#include "pci_altra.hpp"
#include <stdio.h>

using namespace malum::pci_altra;

namespace {

struct Space {
    uint32_t word[64] = {0x12345678u, 1u << 20, 0u, 0u};
    constexpr uint32_t operator()(uint32_t at) const { return word[at / 4u]; }
};

constexpr Space with(uint32_t first, uint32_t second) {
    Space s{};
    s.word[0x34 / 4] = 0x40u;
    s.word[0x40 / 4] = first;
    s.word[0x70 / 4] = second;
    return s;
}

static_assert(express_capability(with(0x7001u, 0x10u)) == 0x70u);
static_assert(express_capability(with(0x10u, 0u)) == 0x40u);
static_assert(express_capability(with(0x7001u, 0x0005u)) == 0u); /* the list ends without one */
static_assert(express_capability(with(0x4001u, 0u)) == 0u);      /* a list that goes round */
static_assert(express_capability([](uint32_t) { return 0xFFFFFFFFu; }) == 0u);
static_assert(express_capability([](uint32_t at) { return at == 0u ? 1u : 0u; }) == 0u); /* no list */

static_assert(command_value(0xFFFF0400u, true) == 0x0406u);
static_assert(command_value(0xFFFF0406u, false) == 0x0402u);
static_assert(without_no_snoop(0x000F2810u) == 0x2010u);

static_assert(smmu_passes(0u, 0u) && smmu_passes(0u, 0x1000u));
static_assert(!smmu_passes(1u, 0u) && !smmu_passes(0u, 1u << 20) && !smmu_passes(0xFFFFFFFFu, 0xFFFFFFFFu));

constexpr char kNamed[kSerialBytes] = "AB12", kNone[kSerialBytes] = "",
               kLongest[kSerialBytes] = "ABCDEFGHIJKLMNOPQRST";
static_assert(same_serial(kNamed, "AB12") && same_serial(kLongest, "ABCDEFGHIJKLMNOPQRST"));
static_assert(!same_serial(kNamed, "AB1") && !same_serial(kNamed, "AB123") && !same_serial(kNamed, "ab12"));
static_assert(!same_serial(kNamed, "") && !same_serial(kNone, "") && !same_serial(kNone, "AB12"));

} // namespace

int main() {
    puts("ok");
}
