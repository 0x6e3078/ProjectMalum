/* When did a swap reach the glass? WindowServer asks IOMobileFramebuffer to tell it (notification type 3,
 * "frame info") and sets the phase of its own display timer by the answer.
 *
 * The driver takes no vertical-blank interrupt. It has the HVS frame counter, which it can read whenever it
 * likes, and the refresh rate: every reading bounds the start of the current frame, and the bounds of many
 * readings together soon leave a few microseconds. No hardware access here (host test: frame_info_test.cpp).
 */
#pragma once
#include <stdint.h>

namespace malum::display::frameinfo {

/* The tags this driver can fill in, by bit number of the tag mask. The names are the interface: clients look
 * tags up by name (external method 74) and only then use the bit number. */
inline constexpr uint32_t kTags = 3u;
inline constexpr uint32_t kTagTime = 0u;      /* when the swap's frame started */
inline constexpr uint32_t kTagDelta = 1u;     /* since the last one this client was told about */
inline constexpr uint32_t kTagRequested = 2u; /* when the client wanted it */
inline constexpr char kTagNames[kTags][24] = {"Presentation_time", "Presentation_delta",
                                              "Requested_presentation"};
inline constexpr uint32_t kMaxArgs = 2u + kTags;

/* The notification's arguments: tag mask, swap ID, then one 64-bit value for each tag, lowest bit first. */
inline uint32_t message(uint64_t out[kMaxArgs], uint32_t mask, uint32_t swap, uint64_t time, uint64_t last,
                        uint64_t requested) noexcept {
    const uint64_t values[kTags] = {time, last && time > last ? time - last : 0ULL, requested};
    uint32_t n = 0u;
    out[n++] = mask & ((1u << kTags) - 1u);
    out[n++] = swap;
    for (uint32_t tag = 0u; tag < kTags; ++tag)
        if (mask & (1u << tag)) out[n++] = values[tag];
    return n;
}

struct FrameClock {
    static constexpr uint32_t kCounts = 64u; /* the HVS counts frames modulo this */

    uint64_t period; /* 0: no refresh rate known */
    uint64_t lo, hi; /* frame number `frame` started between these times */
    uint64_t frame;
    uint64_t seen; /* last reading (0: none yet) */
    uint32_t count;

    /* The next reading starts a new frame, whatever it reads: the old count says nothing about the new mode,
     * and frames that never were would put waiting swaps seconds into the past. */
    void restart(uint64_t new_period) noexcept {
        period = new_period;
        seen = 0ULL;
    }

    /* The counter read `now` at some time from `before` to `after`. */
    void sample(uint64_t before, uint64_t after, uint32_t now) noexcept {
        if (!period) return;
        const uint64_t earliest = before > period ? before - period : 0ULL;
        const uint64_t ahead = (now - count) & (kCounts - 1u);
        const uint64_t past = after - seen;
        if (!seen) {
            lo = earliest;
            hi = after;
            ++frame;
        } else {
            uint64_t frames = ahead;
            if (past > ahead * period)
                frames += (past - ahead * period + period * kCounts / 2u) / (period * kCounts) * kCounts;
            /* 122 ppm for a refresh rate that is not known exactly */
            const uint64_t drift = past >> 13;
            lo += frames * period - drift;
            hi += frames * period + drift;
            frame += frames;
            if (hi > after) hi = after;
            if (lo < earliest) lo = earliest;
            if (lo > hi) { /* the output was restarted */
                lo = earliest;
                hi = after;
            }
        }
        count = now;
        seen = after;
    }

    /* Start of frame `f`, at or before the current one. */
    uint64_t start(uint64_t f) const noexcept { return lo + (hi - lo) / 2u - (frame - f) * period; }

    /* When to read the counter again for the start of frame `f`, still to come: in the middle of the time it
     * can start in, which halves that, or just after it once that is short. At first and after a pause that time
     * is long, and half of it would be the error in what the client is told: then step through it. Seldom if the
     * frame is overdue: then the output is probably off. */
    uint64_t look(uint64_t f, uint64_t now) const noexcept {
        const uint64_t step = period / 256u;
        const uint64_t ahead = (f - frame) * period;
        if (hi - lo > period / 16u && now < hi + ahead)
            return (lo + ahead > now ? lo + ahead : now) + period / 32u;
        const uint64_t at = (hi - lo > step ? lo + (hi - lo) / 2u : hi + step / 2u) + ahead;
        if (at <= now) return now + period / 16u;
        return at > now + step ? at : now + step;
    }
};

struct Swap {
    uint64_t requested;
    uint64_t noted; /* when the driver heard of it */
    uint64_t frame; /* shown from this frame on (0: not flipped to yet) */
    uint32_t id;
    uint32_t surface; /* the desktop picture it shows (0: it only moves the pointer) */
    /* who swapped; only compared, it may be gone */
    const void *client = nullptr;
};

/* Accepted swaps the client has not been told about yet, oldest first. A swap is flipped to at once, or (direct
 * path) when its GPU job is done: at most kWaiting are left waiting. A flip that a newer one replaced before
 * its frame started is reported with the newer one: its client may hold resources until it hears of it.
 * Every pointer move is a swap too: a 1000 Hz mouse sends 42 in a frame of 24 Hz. If there are ever more
 * than fit, pointer moves are forgotten before a desktop picture is. */
struct SwapQueue {
    static constexpr uint32_t kSize = 48u, kWaiting = 2u;
    static constexpr uint32_t kPatience = 16u; /* frames: the output is off, or the GPU job failed */

    Swap swaps[kSize];
    uint32_t used;
    uint32_t forgotten; /* swaps that found no room */

    void flipped(uint64_t next) noexcept {
        for (uint32_t i = 0u; i < used; ++i) {
            if (swaps[i].frame) continue;
            swaps[i].frame = next;
            return;
        }
    }

    /* Flipped to the picture on `surface`: its newest waiting swap is done, and so is every older one. Those
     * were left out for this picture, showed the same one, or their GPU job failed: no flip of their own
     * will come. */
    void flipped_to(uint32_t surface, uint64_t next) noexcept {
        uint32_t n = used;
        while (n && (swaps[n - 1u].frame || swaps[n - 1u].surface != surface))
            --n;
        for (uint32_t i = 0u; i < n; ++i)
            if (!swaps[i].frame) swaps[i].frame = next;
    }

    void all_flipped(uint64_t next) noexcept {
        for (uint32_t i = 0u; i < used; ++i)
            if (!swaps[i].frame) swaps[i].frame = next;
    }

    void add(const Swap &swap, uint64_t next) noexcept {
        uint32_t waiting = 0u;
        for (uint32_t i = 0u; i < used; ++i)
            waiting += swaps[i].frame == 0u;
        if (swap.surface && waiting >= kWaiting) flipped(next);
        if (used == kSize) {
            uint32_t drop = 0u;
            while (drop < used && swaps[drop].surface)
                ++drop;
            remove(drop < used ? drop : 0u);
            ++forgotten;
        }
        swaps[used] = swap;
        /* A pointer move is in the armed list already. A picture that waits for the GPU is not. */
        if (!swap.surface) swaps[used].frame = next;
        ++used;
    }

    void remove(uint32_t at) noexcept {
        --used;
        for (uint32_t i = at; i < used; ++i)
            swaps[i] = swaps[i + 1u];
    }

    void cancel(uint32_t id) noexcept {
        for (uint32_t i = used; i-- > 0u;)
            if (swaps[i].id == id && !swaps[i].frame) remove(i);
    }

    /* The oldest swap that is on the glass, or that has waited too long; `time` is when it got there. The client
     * sets its timer by that, so a swap that waited in vain gets the start of the current frame, if there is one. */
    bool take(const FrameClock &clock, uint64_t now, Swap &out, uint64_t &time) noexcept {
        for (uint32_t i = 0u; i < used; ++i) {
            const Swap &s = swaps[i];
            const bool shown = s.frame && s.frame <= clock.frame;
            if (!shown && now - s.noted < kPatience * clock.period) continue;
            out = s;
            time = clock.start(shown ? s.frame : clock.frame);
            if (!shown && (!clock.seen || now - time > clock.period)) time = now;
            remove(i);
            return true;
        }
        return false;
    }

    /* When to look again (0: nothing to wait for). */
    uint64_t next_look(const FrameClock &clock, uint64_t now) const noexcept {
        uint64_t at = 0ULL;
        for (uint32_t i = 0u; i < used; ++i) {
            const Swap &s = swaps[i];
            const uint64_t t =
                s.frame > clock.frame ? clock.look(s.frame, now) : s.noted + kPatience * clock.period;
            if (!at || t < at) at = t;
        }
        return at;
    }
};

struct Display {
    FrameClock clock;
    SwapQueue queue;
    uint32_t refresh_mhz; /* what clock.period stands for */
};

} // namespace malum::display::frameinfo
