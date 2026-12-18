/* Host test for malum-kext/quiesce_policy.hpp (halt/restart quiesce decisions). */

#include <cstdint>
#include <cstdio>

#include "quiesce_policy.hpp"

namespace {

int g_failures = 0;

#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                             \
            ++g_failures;                                                                                    \
        }                                                                                                    \
    } while (0)

using namespace ravyn::quiesce;

void halt_action_decode() {
    uint32_t t = 99u;
    // Priority first, then the type.
    CHECK(decode_halt_action(kActionPriority, kPeRestartCpu, &t) && t == kPeRestartCpu);
    CHECK(decode_halt_action(kActionPriority, kPeHaltCpu, &t) && t == kPeHaltCpu);
    CHECK(decode_halt_action(kActionPriority, kPeUpsDelayHaltCpu, &t) && t == kPeUpsDelayHaltCpu);
    // Type first.
    CHECK(decode_halt_action(kPeHaltCpu, 0u, &t) && t == kPeHaltCpu);
    CHECK(decode_halt_action(kPeRestartCpu, 0xdeadu, &t) && t == kPeRestartCpu);
    // Paging off (6), panic restart (4), hang (2) and junk are not ours to act on.
    t = 99u;
    CHECK(!decode_halt_action(kActionPriority, 6u, &t) && t == 99u);
    CHECK(!decode_halt_action(6u, 0u, &t));
    CHECK(!decode_halt_action(4u, kPeRestartCpu, &t));
    CHECK(!decode_halt_action(2u, 0u, &t));
    CHECK(!decode_halt_action(kActionPriority, kActionPriority, &t));
    CHECK(!is_halt_or_restart(kActionPriority));
    CHECK(decode_halt_action(kPeHaltCpu, 0u, nullptr));
}

void nvme_shutdown() {
    // SHN replaces only bits 15:14 and keeps EN, IOSQES/IOCQES and the rest.
    const uint32_t cc = 1u | (6u << 16) | (4u << 20);
    CHECK(nvme_cc_with_shutdown(cc) == (cc | (1u << 14)));
    CHECK(nvme_cc_with_shutdown(cc | (3u << 14)) == (cc | (1u << 14)));
    // SHST: 10b complete; 01b in progress; all-ones is a dead link.
    CHECK(nvme_shutdown_complete(0x9u)); // RDY + SHST=10b
    CHECK(nvme_shutdown_complete(0x8u));
    CHECK(!nvme_shutdown_complete(0x5u)); // in progress
    CHECK(!nvme_shutdown_complete(0x1u));
    CHECK(!nvme_shutdown_complete(0xFFFFFFFFu));
    // Timeout from RTD3E (microseconds).
    CHECK(nvme_shutdown_timeout_ms(0u) == kNvmeShutdownDefaultMs);
    CHECK(nvme_shutdown_timeout_ms(1u) == kNvmeShutdownMinMs);
    CHECK(nvme_shutdown_timeout_ms(2500000u) == 2500u);
    CHECK(nvme_shutdown_timeout_ms(2500001u) == 2501u);
    CHECK(nvme_shutdown_timeout_ms(60000000u) == kNvmeShutdownMaxMs);
    CHECK(nvme_shutdown_timeout_ms(0xFFFFFFFFu) == kNvmeShutdownMaxMs);
}

void xhci_halt() {
    CHECK(xhci_cmd_stopped(0x5u) == 0u);
    CHECK(xhci_cmd_stopped(0x1u | (1u << 3) | (1u << 2)) == (1u << 3)); // HSEE survives
    CHECK(kXhciHaltTimeoutUs >= 16000u);
}

} // namespace

int main() {
    halt_action_decode();
    nvme_shutdown();
    xhci_halt();
    if (g_failures) {
        std::fprintf(stderr, "%d failure(s)\n", g_failures);
        return 1;
    }
    std::puts("quiesce_policy: all checks passed");
    return 0;
}
