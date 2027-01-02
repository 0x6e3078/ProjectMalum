// SPDX-License-Identifier: MIT
#include "i2c_rk3588.hpp"
#include "rtc_boot.hpp"
#include "rtc_hym8563.hpp"
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <initializer_list>

#define CHECK(x)                                                                                             \
    if (!(x)) return printf("line %d: %s\n", __LINE__, #x), 1

// RK3588 TRM pp.1492-99. Only the two PCF8563 transactions are legal here.
struct Controller {
    uint8_t chip[16] = {0, 0, 0x80};
    uint32_t reg[0x22c / 4]{};
    enum Fault { None, NoStart, NoData, NoStop, Nak, LateNak, Partial } fault = None;

    uint32_t rd32(uint32_t off) const noexcept { return reg[off / 4]; }
    void wr32(uint32_t off, uint32_t v) noexcept {
        auto &pending = reg[0x1c / 4];
        if (off == 0x1c) {
            pending &= ~v;
            return;
        }
        reg[off / 4] = v;
        if (off == 0 && (v & 8) && fault != NoStart) pending |= 16;
        if (off == 0 && (v & 16) && fault != NoStop) pending |= fault == LateNak ? 96 : 32;
        if (off != 0x10 && off != 0x14) return;
        if (fault == NoData) return;
        if (fault == Nak) {
            pending |= 64;
            return;
        }
        if (off == 0x10) {
            const auto byte = [this](unsigned i) {
                return static_cast<uint8_t>(reg[0x100 / 4 + i / 4] >> (8 * (i % 4)));
            };
            if (reg[0] != 0x41 || byte(0) != 0xa2 || !((byte(1) == 0 && v == 3) || (byte(1) == 2 && v == 9)))
                std::abort();
            for (unsigned i = 2; i < v; ++i) {
                if (fault == Partial && i == 4) {
                    pending |= 64;
                    return;
                }
                chip[byte(1) + i - 2] = byte(i);
            }
            pending |= 4;
        } else {
            // The controller picks the read/write bit itself in this mode, p.1493.
            const unsigned r = reg[3] & 0xff;
            if (reg[0] != 0x63 || (reg[2] & ~1u) != 0x10000a2 || reg[3] != (0x1000000 | r) ||
                !((r == 0 && v == 1) || (r == 2 && (v == 1 || v == 7))))
                std::abort();
            reg[0x200 / 4] = reg[0x204 / 4] = 0;
            for (unsigned i = 0; i < v; ++i)
                reg[0x200 / 4 + i / 4] |= uint32_t{chip[r + i]} << (8 * (i % 4));
            pending |= 8;
        }
    }
};

static uint32_t delay_us;
static void delay(uint32_t us) {
    delay_us += us;
}
using Master = malum::i2c::Master<Controller, delay>;
using Chip = malum::rtc::Hym8563<Master>;

int main() {
    Master bus{};
    bus.init();
    auto &c = bus.regs;
    CHECK(c.reg[1] == (124u << 16 | 124u));
    Chip chip{bus};
    uint32_t t = 0;
    CHECK(chip.read(t) == Chip::Is::Stopped);
    for (uint32_t day = 10957; day <= 47481; day++) {
        const uint32_t epoch = day * 86400u + day * 7919u % 86400u;
        const time_t as = epoch;
        struct tm tm;
        gmtime_r(&as, &tm);
        CHECK(chip.write(epoch) && c.chip[0] == 0);
        CHECK(chip.read(t) == Chip::Is::Right && t == epoch);
        CHECK(c.chip[8] == (tm.tm_year - 100) / 10 * 16 + tm.tm_year % 10 && c.chip[6] == tm.tm_wday);
        CHECK(c.chip[7] == (tm.tm_mon + 1) / 10 * 16 + (tm.tm_mon + 1) % 10);
    }
    CHECK(!chip.write(946684799u) && !chip.write(4102444800u));
    c.chip[7] = 2;
    CHECK(chip.read(t) == Chip::Is::Invalid); // February 31
    c.chip[7] = 0x13;
    CHECK(chip.read(t) == Chip::Is::Invalid);
    c.chip[7] = 0x0b;
    CHECK(chip.read(t) == Chip::Is::Invalid);

    constexpr uint32_t good = 1798300860u;
    c.fault = Controller::Partial;
    CHECK(!chip.write(good) && chip.read(t) == Chip::Is::Stopped);
    c.fault = Controller::None;
    CHECK(chip.write(good));
    for (auto f : {Controller::NoStart, Controller::NoData, Controller::NoStop, Controller::Nak,
                   Controller::LateNak}) {
        c.fault = f;
        delay_us = 0;
        c.reg[7] = 0xff; // stale completion and NAK
        uint8_t value[] = {99};
        CHECK(!bus.read(2, value) && value[0] == 99 && c.reg[0] == 0 && delay_us <= 40000);
        CHECK(!chip.write(good));
    }
    c.fault = Controller::None;
    CHECK(chip.read(t) == Chip::Is::Stopped); // STOP reached the chip before the late NAK
    CHECK(chip.write(good));
    CHECK(chip.read(t) == Chip::Is::Right && t == good);
    static uint64_t clock_us;
    static auto *running = &c;
    const auto now = [] { return clock_us; };
    const auto stand = [](unsigned ms) { clock_us += ms * 1000; };
    const auto tick = [](unsigned ms) {
        clock_us += ms * 1000;
        if (clock_us == 1000000) running->chip[2]++;
    };
    CHECK(chip.wait_second(now, tick) == Chip::Is::Right && clock_us == 1000000);
    CHECK(chip.wait_second(now, stand) == Chip::Is::Stopped && clock_us == 2200000);
    c.chip[2] |= 0x80;
    CHECK(chip.wait_second(now, stand) == Chip::Is::Stopped);
    c.fault = Controller::Nak;
    CHECK(chip.wait_second(now, stand) == Chip::Is::Silent);
    using malum::rtc::choose_start;
    using From = malum::rtc::StartTime::From;
    CHECK(choose_start(good).from == From::Chip && choose_start(good).epoch == good);
    CHECK(choose_start(0u).from == From::None);
    CHECK(choose_start(946684800u).epoch == 0 && choose_start(4102444799u).epoch == 0);

    // Verify I2C6_M0 routing (Radxa ROCK 5B: PMU2_IOC -> BUS_IOC -> I2C6_M0) leaves GPIO4_B0 untouched.
    struct MaskedRegs {
        uint32_t reg[0x1000 / 4]{};
        uint32_t rd32(uint32_t off) const noexcept { return reg[off / 4]; }
        void wr32(uint32_t off, uint32_t v) noexcept {
            const uint32_t mask = (v >> 16) & 0xFFFFu;
            reg[off / 4] = (reg[off / 4] & ~mask) | (v & mask);
        }
    };
    MaskedRegs pmu2_ioc{}, bus_ioc{}, cru{};
    bus_ioc.reg[malum::i2c::kBusIocGpio4BL / 4] = 0x1234u;
    CHECK(malum::i2c::connect_i2c6_m0(pmu2_ioc, bus_ioc, cru));
    CHECK((pmu2_ioc.rd32(malum::i2c::kPmu2IocGpio0CH) & malum::i2c::kGpio0C7Mask) ==
          malum::i2c::kPmu2ToBusC7);
    CHECK((pmu2_ioc.rd32(malum::i2c::kPmu2IocGpio0DL) & malum::i2c::kGpio0D0Mask) ==
          malum::i2c::kPmu2ToBusD0);
    CHECK((bus_ioc.rd32(malum::i2c::kBusIocGpio0CH) & malum::i2c::kGpio0C7Mask) == malum::i2c::kI2c6M0SdaVal);
    CHECK((bus_ioc.rd32(malum::i2c::kBusIocGpio0DL) & malum::i2c::kGpio0D0Mask) == malum::i2c::kI2c6M0SclVal);
    CHECK(bus_ioc.rd32(malum::i2c::kBusIocGpio4BL) == 0x1234u);
    return 0;
}
