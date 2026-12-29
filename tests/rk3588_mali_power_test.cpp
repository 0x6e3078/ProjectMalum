// SPDX-License-Identifier: MIT
#include "g610_gpu.hpp"
#include "rk3588_gpu_power.hpp"
#include <cstdio>
#include <cstdlib>

using namespace malum;
#define CHECK(x)                                                                                             \
    do {                                                                                                     \
        if (!(x)) {                                                                                          \
            std::fprintf(stderr, "line %d: %s\n", __LINE__, #x);                                             \
            std::abort();                                                                                    \
        }                                                                                                    \
    } while (0)

struct Bank {
    uint32_t words[0x9000 / 4]{};
    uint32_t stuck = ~0u;
    unsigned writes{};
    uint32_t &operator[](unsigned off) { return words[off / 4]; }
    uint32_t rd32(unsigned off) { return (*this)[off]; }
    void wr32(unsigned off, uint32_t val) {
        ++writes;
        if (off == 0x814c) CHECK((*this)[0x8204] & 2);
        if (off != stuck) {
            auto &word = (*this)[off];
            word = (word & ~(val >> 16)) | (val & (val >> 16));
        }
    }
};

static void power() {
    using namespace rk3588_power;
    Bank cru, pmu;
    uint32_t elapsed = 0;
    auto start = [&] { return start_gpu(cru, pmu, [&](unsigned us) { elapsed += us; }); };
    pmu[0x8158] = 1;
    CHECK(start() == GpuPower::Voltage);
    pmu[0x8158] = 0;
    CHECK(start() == GpuPower::Pll && !cru.writes && !pmu.writes);
    cru[0x280] = 4;
    cru[0x1d8] = 0x8000;
    cru[0x578] = cru[0x908] = cru[0xb08] = 0xffff;
    cru.stuck = 0x578;
    CHECK(start() == GpuPower::Clock && !pmu.writes);
    cru.stuck = 0x908;
    CHECK(start() == GpuPower::Gate && !pmu.writes);
    cru.stuck = 0;
    pmu[0x814c] = pmu[0x810c] = 0xffff;
    pmu.stuck = 0x8204;
    CHECK(start() == GpuPower::Repair && pmu[0x814c] == 0xffff && !elapsed);
    pmu.stuck = 0;
    pmu[0x8180] = 1;
    CHECK(start() == GpuPower::Domain && elapsed == 100000);
    pmu[0x8180] = 0;
    CHECK(start() == GpuPower::Repair && elapsed == 200000 && cru[0xb08] == 0xffff);
    pmu[0x8290] = 2;
    cru.stuck = 0xb08;
    CHECK(start() == GpuPower::Reset && pmu[0x810c] == 0xffff);
    cru.stuck = 0;
    pmu[0x8118] = 1;
    CHECK(start() == GpuPower::Bus);
    pmu[0x8118] = 0;
    pmu[0x8120] = 1;
    CHECK(start() == GpuPower::Bus);
    pmu[0x8120] = 0;
    CHECK(start() == GpuPower::Ready);
    CHECK(cru[0x578] == 0xbf0b && cru[0x908] == 0x8025 && cru[0xb08] == 0xa0cf);
    CHECK(pmu[0x814c] == 0xfffe && pmu[0x810c] == 0xfffe);
}

struct Gpu : Bank {
    uint32_t completion{};
    bool cache{};
    uint32_t rd32(unsigned off) {
        for (auto base : g610::irq_base)
            if (off == base + 12) return (*this)[base] & (*this)[base + 8];
        return (*this)[off];
    }
    void wr32(unsigned off, uint32_t val) {
        ++writes;
        for (auto base : g610::irq_base) {
            if (off == base + 4) {
                (*this)[base] &= ~val;
                return;
            }
        }
        if (off == 0x30) {
            CHECK(val == 0x101 && !(*this)[0x28] && !(*this)[0x1008] && !(*this)[0x2008]);
            (*this)[0x20] |= completion;
        }
        if (off == 0x1a0) {
            CHECK((*this)[0x304] == 31 && val == 1 && !(*this)[0x220]);
            if (cache) (*this)[0x160] = 1;
        }
        (*this)[off] = val;
    }
};

int main() {
    using namespace g610;
    power();
    Gpu r;
    Features f{};
    unsigned elapsed = 0;
    auto boot = [&] { return start(r, f, [&](unsigned us) { elapsed += us; }); };
    r[0] = 0xa8670005 ^ (1u << 24);
    CHECK(boot() == Start::Identity && !r.writes);
    r[0] = 0xa8670005;
    CHECK(boot() == Start::Topology && !r.writes);
    r[0x120] = 1;
    r[0x100] = 15;
    r[0x18] = 0xff;
    r[0x20] = reset_done;
    CHECK(boot() == Start::Reset && elapsed == 100000);
    r[0x20] = faults;
    CHECK(reset(r, [&](unsigned) {
        CHECK(!r[0x20]);
        r[0x20] = reset_done;
    }) == Start::Ready);
    r.completion = 1;
    unsigned polls = 0;
    CHECK(reset(r, [&](unsigned) {
        if (++polls == 2) r[0x20] = reset_done;
    }) == Start::Ready && polls == 2);
    elapsed = 0;
    CHECK(boot() == Start::Fault && elapsed == 100000);
    r[0x20] = 0;
    r.completion = reset_done;
    r[0x220] = 1;
    CHECK(boot() == Start::Transition && !r[0x1a0]);
    r[0x220] = 0;
    CHECK(boot() == Start::Cache && !f.id);
    r.cache = true;
    CHECK(boot() == Start::Ready && f.id == r[0] && f.shaders == 15);
    CHECK(!interrupt(r, 3));
    for (unsigned i = 0; i < 3; ++i) {
        const auto base = irq_base[i];
        acknowledge(r, i, 0, 3);
        CHECK(!interrupt(r, i));
        r[base] = 1;
        CHECK(interrupt(r, i) && !interrupt(r, i));
        r[base] |= 2;
        acknowledge(r, i, 1, 3);
        CHECK(interrupt(r, i) && r[base] == 2);
    }
}
