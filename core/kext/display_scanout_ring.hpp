#pragma once
/* N-buffer scanout bookkeeping for one HVS6 output (2, 3 or 4 buffers), kept free of hardware access so
 * tests/drivers/scanout_ring_test.cpp can drive it against a model of the display lists.
 *
 * Buffer 0 is the output's framebuffer, buffers 1..3 are driver allocations of the same size. Each
 * output owns three display lists. A flip writes a list that is neither executing nor armed and arms
 * it in DISPX_LPTRS; the HVS takes the armed list at the next frame start, which DISPX_DL.LACT then
 * shows. Every list records the buffer its desktop plane scans, so the two list registers say
 * which buffers the HVS reads now (LACT) and from the next frame start on (LPTRS). Any other buffer
 * can be drawn into.
 *
 * Mailbox order: a flip while an earlier one is still armed replaces it in LPTRS. If the HVS took the
 * earlier list between the register read and the write, that list is now executing and the registers
 * say so on the next look; nothing here needs the two to be atomic. With two buffers there is never a
 * buffer free while a flip is armed, so the client waits for the frame start as before. */

#include <stdint.h>

namespace malum::display::ring {

inline constexpr unsigned kMaxBuffers = 4;
inline constexpr unsigned kLists = 3;
inline constexpr uint8_t kNone = 0xffu;

constexpr uint32_t bit(unsigned buffer) noexcept {
    return buffer < kMaxBuffers ? 1u << buffer : 0u;
}

// The first list that the HVS neither executes nor has armed. -1 for a list that is not one of ours.
constexpr unsigned pick_list(int active, int head) noexcept {
    for (unsigned list = 0; list + 1 < kLists; ++list)
        if (static_cast<int>(list) != active && static_cast<int>(list) != head) return list;
    return kLists - 1;
}

// `name`N (`name` ends in '=') in a boot-args or cmdline.txt string, N one digit from `low` to `high`.
// 0 when absent or anything else; the last occurrence wins.
constexpr unsigned digit_arg(const char *args, const char *name, char low, char high) noexcept {
    unsigned found = 0;
    const char *p = args;
    while (p && *p) {
        while (*p == ' ' || *p == '\t' || *p == '\n')
            ++p;
        unsigned i = 0;
        while (name[i] && p[i] == name[i])
            ++i;
        const char *word = p;
        while (*p && *p != ' ' && *p != '\t' && *p != '\n')
            ++p;
        if (name[i]) continue;
        const char *value = word + i;
        found =
            (p - value == 1 && *value >= low && *value <= high) ? static_cast<unsigned>(*value - '0') : 0u;
    }
    return found;
}

// `malum_scanout_buffers=N`: 2, 3 or 4.
constexpr unsigned buffers_arg(const char *args) noexcept {
    return digit_arg(args, "malum_scanout_buffers=", '2', '4');
}

// The list registers, translated to list numbers (-1: not one of ours).
struct Registers {
    int active;   // DISPX_DL.LACT: being executed
    int head;     // DISPX_LPTRS: taken at the next frame start
    bool stopped; // channel disabled: it reads nothing until it starts again, with the head
    bool aged;    // at least two frame starts since the last flip, so the head was taken over
};

struct Ring {
    uint8_t count = 2;    // buffers 0..count-1 can be handed out
    uint8_t armed = 0;    // buffer of the newest armed list
    uint8_t lent = kNone; // handed out for drawing and not flipped yet
    uint8_t maybe = 1;    // bit mask: buffers the HVS may read when the registers cannot tell
    uint8_t list_buffer[kLists] = {kNone, kNone, kNone};
    uint32_t sequence = 0;
    uint32_t order[kMaxBuffers] = {};   // sequence of each buffer's last flip: the oldest is reused first
    uint32_t surface[kMaxBuffers] = {}; // surface whose picture the buffer holds (0: unknown)

    // New buffers, a new mode or a new channel: buffer 0 is on screen and no list of ours is known.
    void reset(unsigned buffers) noexcept {
        *this = Ring{};
        count = static_cast<uint8_t>(buffers < 2u ? 2u : buffers > kMaxBuffers ? kMaxBuffers : buffers);
    }

    // A new framebuffer or mode: the driver puts buffer 0 back on the plane, and the extra buffers are
    // counted again. What the lists scanned stays known: until a frame start replaces it, the list the HVS
    // executes still reads its old buffer.
    void restart() noexcept {
        count = 2;
        armed = 0;
        lent = kNone;
        maybe |= 1u;
        for (auto &s : surface)
            s = 0u;
    }

    // `list` now scans `buffer` (a flip, or a cursor-only list that keeps the newest desktop).
    void wrote(unsigned list, unsigned buffer) noexcept {
        if (list < kLists) list_buffer[list] = buffer < kMaxBuffers ? static_cast<uint8_t>(buffer) : kNone;
        maybe |= static_cast<uint8_t>(bit(buffer));
    }

    // The buffers the HVS may read now or from the next frame start on.
    uint32_t busy(Registers r) noexcept {
        const unsigned head = r.head >= 0 && r.head < static_cast<int>(kLists) ? list_buffer[r.head] : kNone;
        const unsigned active =
            r.active >= 0 && r.active < static_cast<int>(kLists) ? list_buffer[r.active] : kNone;
        uint32_t mask;
        if (head == kNone)
            mask = maybe | bit(armed); // none of our lists is armed yet
        else if (r.stopped)
            mask = bit(head);
        else if (active != kNone)
            mask = bit(active) | bit(head);
        else if (r.aged)
            mask = bit(head);
        else
            mask = maybe | bit(head); // still on a list that is not ours (the firmware's)
        maybe = static_cast<uint8_t>(mask);
        return mask;
    }

    // A buffer to draw the next frame into, or kNone. `limit` is the number of buffers the client can map.
    // A buffer lent before and still not read by the HVS is handed out again; then the buffer that last
    // held `want` (that surface's previous picture, so a client can convert only what changed); then the
    // one flipped longest ago.
    unsigned acquire(uint32_t busy_mask, unsigned limit, uint32_t want = 0u) noexcept {
        const unsigned n = limit < count ? limit : count;
        if (lent < n && !(busy_mask & bit(lent))) return lent;
        unsigned pick = kNone;
        for (unsigned b = 0; b < n; ++b) {
            if (busy_mask & bit(b)) continue;
            if (want && surface[b] == want) {
                pick = b;
                break;
            }
            if (pick == kNone || order[b] < order[pick]) pick = b;
        }
        if (pick != kNone) lent = static_cast<uint8_t>(pick);
        return pick;
    }

    bool flippable(unsigned buffer, uint32_t busy_mask) const noexcept {
        return buffer < count && !(busy_mask & bit(buffer));
    }

    // `buffer` is armed (wrote() has recorded its list).
    void flipped(unsigned buffer) noexcept {
        if (buffer >= kMaxBuffers) return;
        armed = static_cast<uint8_t>(buffer);
        if (lent == buffer) lent = kNone;
        order[buffer] = ++sequence;
    }
};

} // namespace malum::display::ring
