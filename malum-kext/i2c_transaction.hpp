#pragma once
/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission. */
#include "i2c_designware.hpp"

namespace ravyn::i2c {
// One transaction under the bus lock. Keep at most one read outstanding,
// independent of the synthesized RX FIFO depth. STOP belongs on the last
// command, including a write-only transaction.
enum class Result { success, noDevice, failed };
template <class IO, class Time>
Result transfer(IO &io, Time now, uint32_t clock, uint32_t rate, uint32_t address, const uint8_t *tx,
                unsigned writes, uint8_t *rx, unsigned reads) {
    if (!clock || (rate != 100000 && rate != 400000) || address < 8 || address > 0x77 ||
        (!writes && !reads) || (writes && !tx) || (reads && !rx))
        return Result::failed;
    auto enable = [&](unsigned value) {
        io.wr32(kDwIcEnable, value);
        auto end = now() + 2000;
        do {
            if ((io.rd32(kDwIcEnableStatus) & 1) == value) return true;
        } while (now() < end);
        return false;
    };
    if ((io.rd32(kDwIcStatus) & kDwStatusActivity) || !enable(0)) return Result::failed;
    const bool fast = rate == 400000;
    const auto t = compute_dw_i2c_timing(clock, fast);
    io.wr32(kDwIcIntrMask, 0);
    io.wr32(kDwIcCon,
            kDwConMaster | kDwConSlaveDisable | kDwConRestartEn | (fast ? kDwConSpeedFast : kDwConSpeedStd));
    io.wr32(fast ? kDwIcFsSclHcnt : kDwIcSsSclHcnt, t.hcnt);
    io.wr32(fast ? kDwIcFsSclLcnt : kDwIcSsSclLcnt, t.lcnt);
    io.wr32(kDwIcFsSpklen, t.spklen);
    io.wr32(kDwIcSdaHold, t.sda_hold);
    io.wr32(kDwIcTar, address);
    (void)io.rd32(kDwIcClrIntr);
    Result result = Result::failed;
    if (enable(1)) {
        const auto end = now() + 25000 + (writes + reads) * 100;
        unsigned sent = 0, got = 0;
        do {
            const auto flags = io.rd32(kDwIcRawIntrStat);
            if (flags & kDwIntrTxAbrt) {
                // Capture 7-bit address NACK before clearing the interrupt.
                if (io.rd32(kDwIcTxAbrtSource) & 1) result = Result::noDevice;
                break;
            }
            if (flags & 0x0bu) break; // FIFO errors
            const auto status = io.rd32(kDwIcStatus);
            if ((status & kDwStatusRfne) && got < reads)
                rx[got++] = static_cast<uint8_t>(io.rd32(kDwIcDataCmd));
            if (flags & kDwIntrStopDet) {
                if (sent == writes + reads && got == reads) result = Result::success;
                break;
            }
            if (!(status & kDwStatusTfnf) || sent == writes + reads || sent > writes + got) continue;
            uint32_t command = sent < writes ? tx[sent] : kDwCmdRead;
            if (writes && sent == writes) command |= kDwCmdRestart;
            if (++sent == writes + reads) command |= kDwCmdStop;
            io.wr32(kDwIcDataCmd, command);
        } while (now() < end);
    }
    if (result == Result::failed && (io.rd32(kDwIcEnableStatus) & 1)) {
        io.wr32(kDwIcEnable, 3); // abort a stalled master before disabling
        const auto end = now() + 2000;
        while ((io.rd32(kDwIcEnable) & 2) && now() < end) {
        }
    }
    const bool disabled = enable(0);
    (void)io.rd32(kDwIcClrIntr);
    return disabled ? result : Result::failed;
}
} // namespace ravyn::i2c
