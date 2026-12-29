// SPDX-License-Identifier: MIT
#include "g610_mcu.hpp"
#include <cstdio>
#include <cstdlib>
#include <initializer_list>

using namespace malum::g610;
#define CHECK(x)                                                                                             \
    do {                                                                                                     \
        if (!(x)) {                                                                                          \
            std::fprintf(stderr, "line %d: %s\n", __LINE__, #x);                                             \
            std::abort();                                                                                    \
        }                                                                                                    \
    } while (0)

alignas(16384) static uint32_t storage[region_bytes / 4];

struct Model {
    uint32_t state{}, job_status{}, fault{};
    unsigned starts{}, doorbells{};
    bool ready{}, fatal{}, reply_ping{};
    volatile uint32_t *global{}, *reply{};
    uint32_t rd32(unsigned off) const {
        if (off == 0x704) return state;
        if (off == 0x1000) return job_status;
        if (off == 0x2000) return fault;
        CHECK(off == 0x20);
        return 0;
    }
    void wr32(unsigned off, unsigned value) {
        if (off == 0x1004)
            job_status &= ~value;
        else if (off == 0x700) {
            CHECK(value == 2);
            ++starts;
            state = fatal ? 3 : 1;
            if (ready) job_status |= global_irq;
        } else if (off == 0x80000) {
            CHECK(value == 1);
            ++doorbells;
            if (reply_ping && global && reply) reply[0] = (reply[0] & ~(1u << 8)) | (global[0] & (1u << 8));
        } else
            CHECK(off == 0x1008 && value == 0);
    }
};

int main(int argc, char **argv) {
    Image image{};
    CHECK(!parse(nullptr, 0, image));
    auto *bytes = reinterpret_cast<uint8_t *>(storage);
    if (argc == 2) {
        auto *file = std::fopen(argv[1], "rb");
        CHECK(file && std::fread(bytes, 1, blob_bytes, file) == blob_bytes && std::fgetc(file) == EOF);
        std::fclose(file);
    } else {
        const uint32_t fixture[] = {
            0xc3f13a6e, 3,    0x01050000, 0,      92,         0x1800,    9,
            0,          4096, 100,        108,    0x1800,     13,        4096,
            8192,       108,  112,        0x1800, 0xc000001b, shared_va, shared_va + shared_bytes,
            112,        144};
        for (unsigned i = 0; i < sizeof(fixture) / 4; i++)
            storage[i] = fixture[i];
    }
    CHECK(parse(storage, blob_bytes, image));
    CHECK(!parse(storage, blob_bytes - 1, image));
    for (auto index : {0, 1, 2, 4, 5, 6, 8, 9, 10}) {
        auto save = storage[index];
        storage[index] = 0xffffffff;
        CHECK(!parse(storage, blob_bytes, image) && !image.count);
        storage[index] = save;
    }
    auto invalid = storage[5];
    storage[5] = 0;
    CHECK(!parse(storage, blob_bytes, image));
    storage[5] = invalid;
    CHECK(!load_sections(bytes, 0x100000000, [](Section, uint64_t) { return false; }));
    auto *p = load_sections(bytes, 0x100000000, [](Section s, uint64_t pa) {
        return !(s.flags & Section::protected_bit) && pa >= 0x100050000 && pa < 0x1001c0000;
    });
    CHECK(p && p[8192] == 0);
    if (argc == 1) {
        p[2] = shared_va + 0x2000;
        p[3] = shared_va + 0x6000;
        p[4] = 3;
        p[5] = 160;
        for (unsigned i = 0; i < 3; i++) {
            auto *g = p + 1024 + i * 40;
            g[1] = shared_va + 0x3000 + i * 128;
            g[2] = shared_va + 0x7000 + i * 64;
            g[5] = 8;
            g[6] = 12;
            for (unsigned j = 0; j < 8; j++) {
                g[17 + j * 3] = shared_va + 0x3400 + i * 1024 + j * 128;
                g[18 + j * 3] = shared_va + 0x7200 + i * 2048 + j * 256;
            }
        }
    }
    Model r;
    unsigned elapsed = 0;
    auto delay = [&](unsigned us) { elapsed += us; };
    CHECK(boot_mcu(r, nullptr, delay) == Boot::Missing && !r.starts);
    r.job_status = global_irq;
    CHECK(boot_mcu(r, p, delay) == Boot::Timeout && elapsed == 1000000);
    r = {};
    r.fatal = true;
    CHECK(boot_mcu(r, p, delay) == Boot::Fatal);
    r = {};
    r.fault = 1;
    CHECK(boot_mcu(r, p, delay) == Boot::Fault);
    r = {};
    r.ready = true;
    CHECK(boot_mcu(r, p, delay) == Boot::Interface);
    p[0] = 0x01050000;
    r = {};
    r.ready = true;
    CHECK(boot_mcu(r, p, delay) == Boot::Ready && r.job_status == 0);
    if (argc == 1) {
        r.global = p + (p[2] - shared_va) / 4;
        r.reply = p + (p[3] - shared_va) / 4;
        elapsed = 0;
        CHECK(!ping_mcu(r, p, delay) && elapsed == 100000 && r.doorbells == 1);
        r.reply_ping = true;
        CHECK(ping_mcu(r, p, delay) && r.doorbells == 2 && r.global[1] == (1u << 8));
    }
    p[1024 + 17] = shared_va + shared_bytes - 4;
    CHECK(!valid_control(p));
    p[5] = 0xfffffffc;
    CHECK(!valid_control(p));
}
