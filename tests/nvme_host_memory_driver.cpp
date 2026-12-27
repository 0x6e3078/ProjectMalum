/* Ported from Pectin (github.com/Cosmo/pectin, PR #9 by Jeff Geerling) by Cosmo; used with permission.
 * Host test for NVMe Host Memory Buffer sizing (malum-kext/nvme_host_memory.hpp).
 */

#include <cstdint>
#include <cstdio>

#include "nvme_host_memory.hpp"

namespace {

int g_failures = 0;

#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                             \
            ++g_failures;                                                                                    \
        }                                                                                                    \
    } while (0)

using namespace malum::nvme::hmb;

void sizing() {
    constexpr uint64_t mib = uint64_t{1} << 20;
    // Phison E13 (DRAM-less): HMPRE 69836 pages, capped at 64 MiB default (FACT-01).
    auto p = plan(69836, 0, 0, 0, kDefaultCapBytes);
    CHECK(p.target == 64 * mib && p.minimum == 0 && p.entries == 256);
    CHECK(p.largest == 4 * mib && p.smallest == 8192);
    CHECK(usable(4096, p) && !usable(0, p));
    // Below the cap the preferred size wins, and chunks shrink to fit it.
    p = plan(512, 256, 0, 0, kDefaultCapBytes);
    CHECK(p.target == 2 * mib && p.minimum == mib && p.largest == 2 * mib);
    CHECK(!usable(mib - 4096, p) && usable(mib, p));
    // HMMINDS raises the smallest chunk and HMMAXD limits the descriptors.
    p = plan(16384, 0, 512, 8, kDefaultCapBytes);
    CHECK(p.smallest == 2 * mib && p.largest == 4 * mib && p.entries == 8);
    p = plan(16384, 0, 2048, 0, kDefaultCapBytes);
    CHECK(p.smallest == 8 * mib && p.largest == 8 * mib);
    // Nothing to offer: no request, disabled by the cap, or HMMIN above the cap.
    CHECK(!plan(0, 0, 0, 0, kDefaultCapBytes).target);
    CHECK(!plan(69836, 0, 0, 0, 0).target);
    CHECK(!plan(69836, 65536, 0, 0, kDefaultCapBytes).target);
    CHECK(!plan(4, 0, 8, 0, kDefaultCapBytes).target);
    CHECK(plan(69836, 0, 0, 0, 64 * mib + 100).target == 64 * mib);
    CHECK(kMaxEntries == 256 && sizeof(Entry) == 16);
}

} // namespace

int main() {
    sizing();
    if (g_failures) return 1;
    std::puts("nvme_host_memory: ok");
    return 0;
}
