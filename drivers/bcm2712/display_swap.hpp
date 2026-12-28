#pragma once
#include <stdint.h>
#include "display_bcm2712.hpp"

namespace malum::display {

// Only the display's presentation lock may update this history. A rejected
// transfer never got as far as the GPU. It cannot change either buffer or
// repair an earlier loss. Once submitted, even a failed copy can leave pixels.
struct ConversionHistory {
    PresentationStats stats{};
    bool invalid = true;
    bool early_swap = false;

    // The periodic stats reader runs on the sensor thread. It must not
    // wait on a transfer holding present_lock. Each total stands alone.
    PresentationStats snapshot() const noexcept {
        return {__atomic_load_n(&stats.rejected, __ATOMIC_RELAXED),
                __atomic_load_n(&stats.copies, __ATOMIC_RELAXED),
                __atomic_load_n(&stats.failures, __ATOMIC_RELAXED),
                __atomic_load_n(&stats.expired, __ATOMIC_RELAXED),
                __atomic_load_n(&stats.superseded, __ATOMIC_RELAXED),
                __atomic_load_n(&stats.early, __ATOMIC_RELAXED),
                __atomic_load_n(&stats.early_superseded, __ATOMIC_RELAXED),
                __atomic_load_n(&stats.other_held, __ATOMIC_RELAXED),
                stats.rejection.snapshot()};
    }

    void reject_before_acquire(uint64_t present, CopyTiming waits, uint64_t elapsed) noexcept {
        __atomic_fetch_add(&stats.rejection.before_acquire, 1ULL, __ATOMIC_RELAXED);
        stats.rejection.record(CopyResult::NoConversion, present, 0, waits, elapsed);
        copy_attempt(true);
    }

    void held_swap(bool drawing_same_surface) noexcept {
        if (drawing_same_surface) {
            early_swap = true;
            __atomic_fetch_add(&stats.early, 1ULL, __ATOMIC_RELAXED);
        } else {
            __atomic_fetch_add(&stats.other_held, 1ULL, __ATOMIC_RELAXED);
        }
    }

    void supersede() noexcept {
        if (early_swap) __atomic_fetch_add(&stats.early_superseded, 1ULL, __ATOMIC_RELAXED);
        __atomic_fetch_add(&stats.superseded, 1ULL, __ATOMIC_RELAXED);
    }

    void copy_attempt(bool rejected) noexcept {
        if (rejected)
            __atomic_fetch_add(&stats.rejected, 1ULL, __ATOMIC_RELAXED);
        else {
            __atomic_fetch_add(&stats.copies, 1ULL, __ATOMIC_RELAXED);
            invalid = true;
        }
    }

    void failed() noexcept {
        __atomic_fetch_add(&stats.failures, 1ULL, __ATOMIC_RELAXED);
        invalid = true;
    }

    void expire() noexcept {
        __atomic_fetch_add(&stats.expired, 1ULL, __ATOMIC_RELAXED);
        invalid = true;
    }

    bool acquire() noexcept {
        early_swap = false;
        const bool redraw = invalid;
        invalid = false;
        return redraw;
    }
};

// The framebuffer client serializes begin, submit, poll and cancellation, but not the
// presentation of a desktop frame: later tickets can complete while an earlier one waits.
// These are submission receipts. Hardware scanout has a separate lifetime.
// Each new request ages the history, including requests later cancelled.
struct SwapReceipts {
    uint32_t issued, accepted;
    uint16_t history;
    bool open;

    uint32_t begin() noexcept {
        if (open) return 0;
        if (++issued == 0) {
            issued = 1;
            accepted = history = 0;
        } else {
            history = static_cast<uint16_t>(history << 1);
        }
        open = true;
        return issued;
    }

    bool claim(uint64_t ticket) noexcept {
        if (!open || ticket != issued) return false;
        open = false;
        return true;
    }

    void cancel_all() noexcept { open = false; }

    // `accepted` is the newest completed ticket, whatever order they complete in. A ticket
    // from before the counter wrapped, or older than the history, leaves no receipt.
    void complete(uint32_t ticket) noexcept {
        if (!ticket || ticket > issued) return;
        if (ticket > accepted) accepted = ticket;
        const uint32_t age = issued - ticket;
        if (age < 16) history = static_cast<uint16_t>(history | (1u << age));
    }

    bool ready(uint64_t ticket, uint64_t mode) const noexcept {
        if (!ticket || ticket > issued || mode > UINT32_MAX) return false;
        if (mode != 0x80000000ULL && mode != 0x80000001ULL) return ticket == accepted;
        const uint32_t age = issued - static_cast<uint32_t>(ticket);
        return age < 16 && (history & (1u << age));
    }
};

// WindowServer gives each display its own surfaces and uses them again. The
// last swaps of a surface therefore tell where its next picture goes, before
// the swap has come. A mirrored surface alternates and stays unknown.
struct SurfaceDisplays {
    static constexpr uint32_t limit = 16, certain = 3, unknown = ~0u;
    struct {
        uint32_t surface, display, swaps, use;
    } surfaces[limit];
    uint32_t clock;

    void swapped(uint32_t surface, uint32_t display) noexcept {
        if (!surface) return;
        auto *slot = &surfaces[0];
        for (auto &s : surfaces) {
            if (s.surface == surface) {
                slot = &s;
                break;
            }
            if (clock - s.use > clock - slot->use) slot = &s;
        }
        if (slot->surface != surface || slot->display != display) *slot = {surface, display, 0, 0};
        if (slot->swaps < certain) ++slot->swaps;
        slot->use = ++clock;
    }

    uint32_t find(uint32_t surface) const noexcept {
        for (const auto &s : surfaces)
            if (surface && s.surface == surface) return s.swaps == certain ? s.display : unknown;
        return unknown;
    }
};

} // namespace malum::display
