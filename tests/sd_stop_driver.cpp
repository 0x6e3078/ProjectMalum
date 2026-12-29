// SPDX-License-Identifier: MIT
/* Host test: a failed SD request must not hand its pages back while the controller can still write into them.
 * It compiles the driver's transfer() and stop_card() (cut out of sdhci_bcm2712.cpp by test_sd_stop.py). */

#include <cstdint>
#include <cstdio>

#include "sd_card_status.hpp"
#include "sd_retune.hpp"

using namespace malum::sdhci;

namespace {

int g_failures = 0;
const char *g_case = "";

#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s [%s]\n", __FILE__, __LINE__, #cond, g_case);                \
            ++g_failures;                                                                                    \
        }                                                                                                    \
    } while (0)

struct PhysSeg {
    uint64_t phys;
    uint32_t len;
};
struct {
    uint8_t *bounce;
    PhysSeg dma_segs[1];
    uint32_t dma_seg_count, last_err;
    bool use_adma2, retune_enabled, online, has_cmd23;
    uint64_t block_count;
    struct {
        uint32_t rd32(uint32_t) const { return 0u; }
    } mmio;
    const char *mode_name;
    struct {
        void on_success() {}
    } retune;
} g_ctl;

/* The controller: the DMA engine runs from the first ADMA2 attempt until a reset or the power stops it. */
bool g_dma, g_data_resets, g_all_resets, g_powered, g_works;
constexpr uint32_t kResp48Busy = 0u, kRegResp0 = 0x10u;

bool transfer_adma2_once(uint64_t, uint32_t, bool, uint8_t *, const PhysSeg *, uint32_t) {
    g_dma = !g_works;
    return g_works;
}
bool transfer_pio_once(uint64_t, uint32_t, bool, uint8_t *) {
    return false;
}
bool reset_lines(uint32_t mask) {
    const bool ok = mask == 0x01u ? g_all_resets : g_data_resets;
    if (ok) g_dma = false;
    return ok;
}
void gio_set_sd_rails(bool power, bool) {
    g_powered = power;
    if (!power) g_dma = false;
}
bool send_cmd(uint32_t, uint32_t, uint32_t, uint32_t *) {
    return false;
}
/* The card has no complaints here; sd_card_errors_driver.cpp has one that does. */
enum class CardState : uint8_t { Ready, Busy, Lost };
CardState wait_card(uint32_t &) {
    return CardState::Ready;
}
bool card_confirms(bool, bool, uint32_t, uint32_t &) {
    return true;
}
bool recover_bus(uint32_t) {
    return false;
}
void udelay(uint32_t) {}
template <typename... A> void klog(const char *, A...) {}

#include "sd_stop.inc"

} // namespace

int main() {
    static uint8_t bounce[512], page[512];
    const PhysSeg segs[1] = {{0x40000000u, 512u}};
    const struct {
        const char *name;
        bool works, data_resets, all_resets, direct;
        bool online, powered;
    } cases[] = {
        {"good transfer", true, true, true, true, true, true},
        {"media error, line resets", false, true, true, true, true, true},
        {"line stuck, controller resets", false, false, true, true, false, true},
        {"controller stuck", false, false, false, true, false, false},
        {"line stuck, bounce buffer", false, false, true, false, true, true},
    };
    for (const auto &c : cases) {
        g_case = c.name;
        g_ctl = {bounce, {{0x50000000u, 512u}}, 1u, 0u, true, false, true, true, 64u, {}, "test", {}};
        g_dma = false;
        g_powered = true;
        g_works = c.works;
        g_data_resets = c.data_resets;
        g_all_resets = c.all_resets;
        CHECK(transfer(8u, 1u, true, c.direct ? page : bounce, c.direct ? segs : nullptr, c.direct) == c.works);
        if (c.direct) CHECK(!g_dma);
        CHECK(g_ctl.online == c.online && g_powered == c.powered);
    }
    if (g_failures) return 1;
    std::puts("sd stop: OK");
    return 0;
}
