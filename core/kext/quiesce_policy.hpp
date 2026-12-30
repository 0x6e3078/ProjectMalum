#pragma once
/* Pure decisions for the halt/restart quiesce in shutdown_pi5.cpp, kept free of KPI calls so
 * tests/quiesce_policy_driver.cpp can check them on the host.
 *
 * Facts used (NVMe Base 1.4 register map; xHCI 1.2):
 *   NVMe CC.SHN is bits 15:14 (01b = normal shutdown notification).
 *   NVMe CSTS.SHST is bits 3:2 (00b running, 01b shutdown in progress, 10b shutdown complete).
 *   Identify Controller bytes 91:88 hold RTD3E, the worst-case entry latency in microseconds,
 *   which the controller reports for exactly this kind of power-off (0 = not reported).
 *   xHCI USBCMD.RS is bit 0, USBCMD.INTE bit 2, USBSTS.HCH bit 0; a controller must report
 *   HCH within 16 ms of RS being cleared.
 */

#include <stdint.h>

namespace malum::quiesce {

/* Halt and restart codes XNU passes to halt/restart platform actions (IOKit kPEHaltCPU,
 * kPERestartCPU, kPEUPSDelayHaltCPU). Anything else (paging off, panic) is ignored. */
inline constexpr uint32_t kPeHaltCpu = 0u;
inline constexpr uint32_t kPeRestartCpu = 1u;
inline constexpr uint32_t kPeUpsDelayHaltCpu = 3u;

/* Priority the service publishes under IOPlatformHaltRestartAction. It is not a valid halt or
 * restart code, so decode_halt_action() can tell which parameter carries the code whether XNU
 * passes the priority first or not. */
inline constexpr uint32_t kActionPriority = 1000u;

inline constexpr bool is_halt_or_restart(uint64_t code) noexcept {
    return code == kPeHaltCpu || code == kPeRestartCpu || code == kPeUpsDelayHaltCpu;
}

/* p1/p2 are the first two opaque parameters of the action call. If p1 is our priority the code
 * is in p2, otherwise it is in p1. Returns false for anything that is not a halt or restart. */
inline constexpr bool decode_halt_action(uint64_t p1, uint64_t p2, uint32_t *type_out) noexcept {
    const uint64_t code = (p1 == kActionPriority) ? p2 : p1;
    if (!is_halt_or_restart(code)) return false;
    if (type_out) *type_out = static_cast<uint32_t>(code);
    return true;
}

inline constexpr uint32_t kNvmeCcShnMask = 3u << 14;
inline constexpr uint32_t kNvmeCcShnNormal = 1u << 14;
inline constexpr uint32_t kNvmeCstsShstMask = 3u << 2;
inline constexpr uint32_t kNvmeCstsShstComplete = 2u << 2;
inline constexpr uint32_t kNvmeIdRtd3eOffset = 88u;

/* Without an RTD3E hint wait 5 s. A reported RTD3E is honoured between 1 s and 10 s, which keeps
 * the whole quiesce well inside XNU's halt/restart watchdog. */
inline constexpr uint32_t kNvmeShutdownDefaultMs = 5000u;
inline constexpr uint32_t kNvmeShutdownMinMs = 1000u;
inline constexpr uint32_t kNvmeShutdownMaxMs = 10000u;

inline constexpr uint32_t nvme_cc_with_shutdown(uint32_t cc) noexcept {
    return (cc & ~kNvmeCcShnMask) | kNvmeCcShnNormal;
}

/* An all-ones read means the device dropped off the link; never treat that as complete. */
inline constexpr bool nvme_shutdown_complete(uint32_t csts) noexcept {
    return csts != 0xFFFFFFFFu && (csts & kNvmeCstsShstMask) == kNvmeCstsShstComplete;
}

/* A drive that is gone reads all ones, which looks like RDY and CFS at once, so nothing that a wait for CSTS
 * looks for ever comes. A link that recovers can read like that for a moment too. Only all ones for this long,
 * without anything else in between, ends the wait early. */
inline constexpr uint64_t kNvmeGoneUs = 1000000u;

struct NvmeGone {
    bool counting = false;
    uint64_t since_us = 0u;

    /* For every look at CSTS during one wait. */
    constexpr bool operator()(uint32_t csts, uint64_t now_us) noexcept {
        if (csts != 0xFFFFFFFFu) {
            counting = false;
            return false;
        }
        if (!counting) since_us = now_us;
        counting = true;
        return now_us - since_us >= kNvmeGoneUs;
    }
};

inline constexpr uint32_t nvme_shutdown_timeout_ms(uint32_t rtd3e_us) noexcept {
    if (rtd3e_us == 0u) return kNvmeShutdownDefaultMs;
    const uint32_t ms = rtd3e_us / 1000u + ((rtd3e_us % 1000u) ? 1u : 0u);
    if (ms < kNvmeShutdownMinMs) return kNvmeShutdownMinMs;
    if (ms > kNvmeShutdownMaxMs) return kNvmeShutdownMaxMs;
    return ms;
}

inline constexpr uint32_t kXhciCmdRs = 1u << 0;
inline constexpr uint32_t kXhciCmdInte = 1u << 2;
inline constexpr uint32_t kXhciStsHch = 1u << 0;
inline constexpr uint32_t kXhciHaltTimeoutUs = 20000u; /* spec limit 16 ms, plus margin */

inline constexpr uint32_t xhci_cmd_stopped(uint32_t usbcmd) noexcept {
    return usbcmd & ~(kXhciCmdRs | kXhciCmdInte);
}

} // namespace malum::quiesce
