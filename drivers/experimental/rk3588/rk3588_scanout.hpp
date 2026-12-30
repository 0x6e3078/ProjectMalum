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

// When a flip loaded `now` shows, from the last frame start.
constexpr uint64_t next_frame(uint64_t start, uint64_t period, uint64_t now) noexcept {
    return start && start <= now ? start + ((now - start) / period + 1) * period : now;
}

// A frame that the GPU may draw before the CPU has to copy it. Lives on the stack of the one who waits for the answer.
struct Offer {
    enum class State : uint8_t { open, shown, declined, gone } state{};
    uint64_t ticks{}; // when it shows
};

// Display lock. A mode or power transition invalidates a ticket but must
// leave the bank reserved until the GPU has lost access to it.
struct Desktop {
    uint64_t serial{}, held{}, epoch{}, acquired{}, swap{}, taken{};
    uint32_t surface{};
    bool loading{};
    Offer *asked{}; // about `swap`

    void invalidate() noexcept {
        ++epoch;
        end_swap(begin_swap(), 0); // retire a declined offer still preparing its CPU copy
    }
    uint64_t begin_swap() noexcept {
        surface = 0;
        loading = true;
        if (!++swap) ++swap;
        return swap;
    }
    void end_swap(uint64_t sequence, uint32_t id) noexcept {
        if (!loading || sequence != swap) return;
        loading = false;
        surface = id;
    }
    bool newer(uint64_t previous) const noexcept { return surface && previous != swap; }
    bool matches(uint64_t expected) const noexcept { return !expected || (surface && expected == swap); }
    bool busy(uint64_t expected) const noexcept { return loading || held || (!expected && asked); }
    uint64_t reserve(uint64_t expected) noexcept {
        if (busy(expected) || !matches(expected) || serial == UINT64_MAX) return 0;
        if (!expected) end_swap(begin_swap(), 0); // a direct presenter takes the next turn
        acquired = epoch;
        taken = expected;
        return held = ++serial;
    }
    uint64_t begin_offer(uint32_t id, Offer &offer) noexcept {
        end_swap(begin_swap(), id);
        asked = &offer;
        return swap;
    }
    // True if somebody waited for it.
    bool reply(Offer::State state, uint64_t ticks = 0) noexcept {
        if (!asked) return false;
        *asked = {state, ticks};
        asked = nullptr;
        surface = 0;
        return true;
    }
    bool unclaimed(uint64_t sequence) const noexcept { return asked && sequence == swap && !held; }
    bool answers(uint64_t ticket) const noexcept { return asked && ticket == held && taken == swap; }
    // The bank stays reserved until its owner returns it, but can't be shown any more.
    void abandon() noexcept { taken = acquired = UINT64_MAX; }
    bool current(uint64_t ticket) const noexcept { return ticket && ticket == held && acquired == epoch; }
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
