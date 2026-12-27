// SPDX-License-Identifier: MIT
// Adapted from Project Malum (MordorMinion, i2c_rk3588.hpp) for RK3588 I2C controllers.
#pragma once
#include <stdint.h>

/* Polling master for RK3588 I2C controllers (registers and sequence per Linux v6.18 i2c-rk3x.c).
 * Caller configures clocks, pinctrl, and maps the 4 KiB controller MMIO window. */
namespace malum::rk3588_i2c {

template <typename Regs, void (*DelayUs)(uint32_t)> class Master {
  public:
    Regs regs;

    /* Controllers start at 200 MHz input clock. */
    void set_speed(uint32_t khz) noexcept {
        if (khz == 0u) return;
        const uint32_t each = 200000u / 16u / khz - 1u;
        regs.wr32(kClkdiv, (each << 16) | each);
    }

    bool write(uint8_t device, uint8_t reg, uint8_t value) noexcept {
        return transfer(0u, kSent, [&]() noexcept {
            regs.wr32(kSendData, (static_cast<uint32_t>(device) << 1) | (static_cast<uint32_t>(reg) << 8) |
                                     (static_cast<uint32_t>(value) << 16));
            regs.wr32(kSendCount, 3u);
        });
    }

    bool read(uint8_t device, uint8_t reg, uint8_t &value) noexcept {
        regs.wr32(kReadDevice, (1u << 24) | (static_cast<uint32_t>(device) << 1) | 1u);
        regs.wr32(kReadRegister, (1u << 24) | reg);
        const bool ok = transfer(kConSendRead | kConLastByte, kReceived,
                                 [&]() noexcept { regs.wr32(kReceiveCount, 1u); });
        value = static_cast<uint8_t>(regs.rd32(kReceiveData));
        return ok;
    }

  private:
    static constexpr uint32_t kCon = 0x00u, kClkdiv = 0x04u, kReadDevice = 0x08u, kReadRegister = 0x0cu;
    static constexpr uint32_t kSendCount = 0x10u, kReceiveCount = 0x14u, kIntEnable = 0x18u, kPending = 0x1cu;
    static constexpr uint32_t kSendData = 0x100u, kReceiveData = 0x200u;
    static constexpr uint32_t kConEnable = 1u, kConSendRead = 1u << 1, kConStart = 1u << 3, kConStop = 1u << 4;
    static constexpr uint32_t kConLastByte = 1u << 5, kConNakStops = 1u << 6;
    static constexpr uint32_t kSent = 1u << 2, kReceived = 1u << 3, kStarted = 1u << 4, kStopped = 1u << 5;
    static constexpr uint32_t kNak = 1u << 6;

    bool wait(uint32_t what) noexcept {
        for (uint32_t i = 0u; i < 400u; ++i) {
            const uint32_t pending = regs.rd32(kPending);
            if ((pending & kNak) != 0u) break;
            if ((pending & what) != 0u) {
                regs.wr32(kPending, what);
                return true;
            }
            DelayUs(5u);
        }
        return false;
    }

    template <typename Begin> bool transfer(uint32_t mode, uint32_t done, Begin begin) noexcept {
        const uint32_t con = kConEnable | mode | kConNakStops;
        regs.wr32(kIntEnable, 0u);
        regs.wr32(kPending, 0x7fu);
        regs.wr32(kCon, con | kConStart);
        bool ok = wait(kStarted);
        if (ok) {
            regs.wr32(kCon, con);
            begin();
            ok = wait(done);
        }
        regs.wr32(kCon, con | kConStop);
        regs.wr32(kPending, kNak);
        ok = wait(kStopped) && ok;
        regs.wr32(kCon, 0u);
        return ok;
    }
};

} // namespace malum::rk3588_i2c
