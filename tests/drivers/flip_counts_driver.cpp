// What the flip counters say, and which buffers are handed out, while a frame may start between any two register
// reads. test_flip_counts.py takes the functions of display_bcm2712.cpp as they are (flip_counts.inc); the HVS
// with its lists, its frame counter and the pointer's plane is a model.
#include "display_scanout_ring.hpp"
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>

#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                             \
            std::exit(1);                                                                                    \
        }                                                                                                    \
    } while (0)

namespace ring = malum::display::ring;
struct DirectStats {};
struct PresentationStats {};
#include "flip_counts_stats.inc"

namespace {

uint32_t g_seed = 1;
unsigned rnd(unsigned n) noexcept {
    g_seed = g_seed * 1103515245u + 12345u;
    return (g_seed >> 16) % n;
}

constexpr uint32_t kList = 0x100u, kListWords = 0x20u, kHvs6DlistOff = 0x4000u;
constexpr uint32_t kStatus = 0x44u, kLptrs = 0x3cu, kDl = 0x48u;
constexpr uint64_t buffer_address(unsigned b) noexcept {
    return 0x1040000000ull + b * 0x1000000ull;
}

struct Hvs {
    uint32_t ram[1024]{};
    uint32_t active = kList, head = kList, frames = 0;
    bool half = false, counter_first = false, race = false;
    unsigned lent = ring::kNone;                          // the buffer being drawn into
    uint64_t flips = 0, on_screen = 0, list_flip[3] = {}; // numbers of flips: made, shown, and in each list

    unsigned reading() const noexcept {
        const uint64_t at = (uint64_t{ram[active + 1u] & 0xffu} << 32) | ram[active + 2u];
        for (unsigned b = 0; b < 4u; ++b)
            if (at == buffer_address(b)) return b;
        return ring::kNone;
    }
    void half_frame() noexcept { // the counter and the list may change one after the other, in either order
        if (half == counter_first) {
            active = head;
            const uint64_t flip = list_flip[(active - kList) / kListWords];
            if (flip > on_screen) on_screen = flip;
            CHECK(lent == ring::kNone || reading() != lent);
        } else {
            frames = (frames + 1u) & 0x3fu;
        }
        half = !half;
    }
    void frame() noexcept {
        half_frame();
        half_frame();
    }
    uint32_t rd32(uint32_t reg) noexcept {
        if (race && rnd(6) == 0u) half_frame();
        if (reg == kStatus) return (1u << 13) | (frames << 16);
        if (reg == kLptrs) return head;
        if (reg == kDl) return active;
        return ram[(reg - kHvs6DlistOff) / 4u];
    }
    void wr32(uint32_t reg, uint32_t value) noexcept {
        if (race && rnd(6) == 0u) half_frame();
        if (reg == kLptrs) {
            head = value;
            return;
        }
        const uint32_t word = (reg - kHvs6DlistOff) / 4u;
        CHECK(word - active >= kListWords); // the list on the screen is never written
        ram[word] = value;
    }
} g_hvs;

namespace hvs {
uint32_t pointer_word(uint32_t) noexcept {
    return 1u;
}
} // namespace hvs

struct Raster {
    uint32_t width = 0, height = 0, pitch = 0;
};
struct DisplayState {
    bool offscreen = false, secondary = false, scan_pending = false;
    uint32_t hvs_ch = 0, list_frcnt = 0, scan_arm_frcnt = 0, hvs_primary[8] = {};
    uint64_t scan_address = 0;
    Raster scan_layout{};
    ring::Ring flips{};
    ScanoutStats scan_stats{};
    struct {
        struct {
            uint64_t frame = 0;
        } clock;
        struct {
            void flipped_to(uint32_t, uint64_t) noexcept {}
        } queue;
    } info;
};
uint32_t hvs_status_reg(uint32_t) noexcept {
    return kStatus;
}
uint32_t hvs_dl_reg(uint32_t) noexcept {
    return kDl;
}
uint32_t hvs_lptrs_reg(uint32_t) noexcept {
    return kLptrs;
}
[[maybe_unused]] uint32_t hvs_frame_count(DisplayState &) noexcept {
    return (g_hvs.rd32(kStatus) >> 16) & 0x3fu;
}
[[maybe_unused]] bool frame_info_sample_locked(DisplayState &) noexcept {
    return false;
}
[[maybe_unused]] void frame_info_wake() noexcept {}
uint64_t scan_phys(DisplayState &, uint32_t b) noexcept {
    return buffer_address(b);
}
int list_number(bool, uint32_t at) noexcept {
    const uint32_t off = at - kList;
    return off < 3u * kListWords && off % kListWords == 0u ? static_cast<int>(off / kListWords) : -1;
}
void commit_planes_locked(DisplayState &d) noexcept { // a moved pointer comes here too, without a flip
    const uint32_t active = g_hvs.rd32(kDl), head = g_hvs.rd32(kLptrs);
    const unsigned list = ring::pick_list(list_number(false, active), list_number(false, head));
    const uint32_t base = kHvs6DlistOff + (kList + list * kListWords) * 4u;
    g_hvs.wr32(base + 4u, d.hvs_primary[5]);
    g_hvs.wr32(base + 8u, d.hvs_primary[6]);
    g_hvs.list_flip[list] = g_hvs.flips;
    g_hvs.wr32(kLptrs, kList + list * kListWords);
    d.flips.wrote(list, d.flips.armed);
    d.list_frcnt = (g_hvs.rd32(kStatus) >> 16) & 0x3fu;
}

#include "flip_counts.inc"

struct Client {
    DisplayState d{};

    Client(unsigned buffers, bool counter_first) noexcept {
        g_hvs = Hvs{};
        g_hvs.counter_first = counter_first;
        d.flips.reset(buffers);
        g_hvs.ram[kList + 1u] = d.hvs_primary[5] = static_cast<uint32_t>(buffer_address(0) >> 32);
        g_hvs.ram[kList + 2u] = d.hvs_primary[6] = static_cast<uint32_t>(buffer_address(0));
        commit_planes_locked(d);
        g_hvs.frame();
        g_hvs.frame();
        (void)look();
    }
    uint32_t look() noexcept {
        const auto before = d.scan_stats;
        const uint32_t busy = scanout_busy_locked(d);
        CHECK(busy & ring::bit(g_hvs.reading()));
        CHECK(busy & ring::bit(d.flips.armed));
        if (d.scan_stats.confirmed != before.confirmed) CHECK(g_hvs.on_screen == g_hvs.flips);
        return busy;
    }
    bool take() noexcept {
        const unsigned b = d.flips.acquire(look(), 4u, rnd(4));
        if (b == ring::kNone) return false;
        CHECK(g_hvs.reading() != b);
        g_hvs.lent = b;
        return true;
    }
    bool flip() noexcept {
        if (!d.flips.flippable(g_hvs.lent, look())) return false;
        if (d.scan_pending) d.scan_stats.replace();
        const unsigned b = g_hvs.lent;
        g_hvs.lent = ring::kNone;
        ++g_hvs.flips;
        scanout_arm_locked(d, b);
        d.flips.surface[b] = 1u + rnd(3);
        d.scan_stats.arm();
        return true;
    }
};

/* A window drag: a flip every `gap` frames, the next buffer taken `take_at` frames after it. Every one of these
 * flips reaches the screen, so each has to count as confirmed, also when the pointer has armed a newer list. */
void drag(unsigned gap, unsigned take_at, bool pointer) noexcept {
    Client c(3u, false);
    CHECK(c.take() && c.flip());
    g_hvs.frame();
    g_hvs.frame();
    (void)c.look();
    const auto before = c.d.scan_stats;
    constexpr unsigned kFlips = 100;
    for (unsigned i = 0; i < kFlips; ++i)
        for (unsigned f = 0; f < gap; ++f) {
            if (f == take_at) CHECK(c.take());
            g_hvs.frame();
            if (f + 1u < gap) continue;
            if (pointer) commit_planes_locked(c.d);
            CHECK(c.flip());
        }
    const auto &s = c.d.scan_stats;
    const auto confirmed = static_cast<unsigned>(s.confirmed - before.confirmed);
    const auto uncertain = static_cast<unsigned>(s.uncertain - before.uncertain);
    const auto replaced = static_cast<unsigned>(s.replaced - before.replaced);
    std::printf(
        "flip every %u frames, buffer taken after %u, pointer %s: confirmed %u, uncertain %u, replaced %u\n",
        gap, take_at, pointer ? "moves" : "still", confirmed, uncertain, replaced);
    CHECK(confirmed == kFlips - 1u && uncertain == 0u && replaced == 0u); // the last one is still pending
}

/* Everything in any order: the checks in Hvs and Client hold, and nothing counts as confirmed too early. */
void any_order(unsigned buffers, bool pointer, bool counter_first) noexcept {
    Client c(buffers, counter_first);
    g_hvs.race = true;
    for (unsigned i = 0; i < 200000u; ++i)
        switch (rnd(6)) {
        case 0:
        case 1:
            g_hvs.half_frame();
            break;
        case 2:
            if (g_hvs.lent == ring::kNone) (void)c.take();
            break;
        case 3:
            if (g_hvs.lent != ring::kNone) (void)c.flip();
            break;
        case 4:
            if (pointer) commit_planes_locked(c.d);
            break;
        default:
            (void)c.look();
            break;
        }
    CHECK(c.d.scan_stats.confirmed > 1000u);
}

} // namespace

int main() {
    for (const bool counter_first : {false, true})
        for (unsigned buffers = 2; buffers <= 4u; ++buffers)
            for (const bool pointer : {false, true})
                any_order(buffers, pointer, counter_first);
    for (const bool pointer : {false, true}) {
        drag(1, 0, pointer);
        for (unsigned gap = 2; gap <= 3u; ++gap)
            for (unsigned take_at = 0; take_at < gap; ++take_at)
                drag(gap, take_at, pointer);
    }
    std::puts("flip counts: ok");
}
