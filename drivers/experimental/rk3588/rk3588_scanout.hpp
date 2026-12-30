// SPDX-License-Identifier: MIT
#pragma once
#include <stdint.h>

namespace malum::rk3588_hdmi {

// Under the display lock. A flip is pending until a frame start has picked it up.
struct Scanout {
    uint32_t front = 0;
    bool pending = false, stalled = false;

    void observe() noexcept {
        if (pending) front ^= 1u;
        pending = stalled = false;
    }

    bool wait_for_frame(uint64_t elapsed_us, unsigned sleeps) noexcept {
        if (!pending || stalled) return false;
        // Clearing FS after CFG_DONE can discard one edge. Allow two 60 Hz periods
        // plus scheduler jitter. Without FS, later callers only sample until recovery.
        if (elapsed_us < 40000 && sleeps < 40) return true;
        stalled = true;
        return false;
    }
};

// SwapBegin issues one ticket at a time per user client. Polling can ask about the
// preceding 16 tickets. A cancelled or failed submission never gets a receipt.
struct Receipts {
    uint32_t issued, accepted;
    uint16_t history;
    bool open;
    uint32_t begin() noexcept {
        if (open) return 0;
        if (!++issued) {
            issued = 1;
            accepted = history = 0;
        }
        history = static_cast<uint16_t>(history << 1);
        open = true;
        return issued;
    }
    bool claim(uint64_t id) noexcept {
        if (!open || id != issued) return false;
        open = false;
        return true;
    }
    void complete() noexcept {
        accepted = issued;
        history |= 1;
    }
    bool ready(uint64_t id, uint64_t flags) const noexcept {
        if (!id || id > issued || flags > UINT32_MAX) return false;
        if (!(flags & 0x80000000u)) return id == accepted;
        return issued - id < 16 && (history & (1u << (issued - id)));
    }
};
} // namespace malum::rk3588_hdmi
