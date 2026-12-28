/* Host unit-test driver for drivers/bcm2712/pcie2_diag.hpp (read-only PCIe2 root-complex snapshot,
 * capability-list walks and the summary checks). */

#include "pcie2_diag.hpp"

#include <cstdio>
#include <cstring>

namespace {

using namespace malum::pcie2diag;

bool expect(bool cond, const char *msg) {
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", msg);
        return false;
    }
    return true;
}

/* A 64 KiB register file. It has no write method, so the code under test cannot write through it;
 * it also records every read so the tests can check alignment, range and how many reads a walk took. */
struct FakeRegs {
    static constexpr uint32_t kSize = 0x10000u;
    uint32_t mem[kSize / 4u]{};
    mutable uint32_t reads = 0u;
    mutable bool bad_access = false;

    uint32_t rd32(uint32_t off) const {
        ++reads;
        if ((off & 3u) != 0u || off >= kSize) {
            bad_access = true;
            return 0xffffffffu;
        }
        return mem[off / 4u];
    }
    void set(uint32_t off, uint32_t v) { mem[off / 4u] = v; }
};

/* Root port with PM (0x48) -> MSI (0x50) -> PCIe (0xac), and AER behind a vendor ext cap. */
void build_port(FakeRegs &r) {
    r.set(kCfgCmdStatus, kStatusCapList | 0x0006u);
    r.set(kCfgCapPtr, 0x48u);
    r.set(0x48u, (0x50u << 8) | 0x01u);
    r.set(0x50u, (0xacu << 8) | 0x05u);
    r.set(0xacu, (0x00u << 8) | kCapIdPcie);
    r.set(0x100u, (0x180u << 20) | (1u << 16) | 0x000bu);
    r.set(0x180u, (0x000u << 20) | (2u << 16) | kExtCapIdAer);
    r.set(kPcieStatus, kStatusPhyLinkUp | kStatusDlActive | (1u << 7));
    r.set(kUbusCtrl, kUbusReplyErrDis | kUbusReplyDecErrDis);
    r.set(kAxiReadErrorData, 0xffffffffu);
}

bool case_cap_walk() {
    static FakeRegs r;
    build_port(r);
    if (!expect(find_cap(r, kCapIdPcie) == 0xacu, "PCIe cap found at 0xac")) return false;
    if (!expect(find_cap(r, 0x05u) == 0x50u, "MSI cap found at 0x50")) return false;
    if (!expect(find_cap(r, 0x11u) == 0u, "absent cap -> 0")) return false;
    r.set(kCfgCmdStatus, 0x0006u);
    if (!expect(find_cap(r, kCapIdPcie) == 0u, "no capability list bit -> 0")) return false;
    r.set(kCfgCmdStatus, 0xffffffffu);
    if (!expect(find_cap(r, kCapIdPcie) == 0u, "all-ones header -> 0")) return false;
    return expect(!r.bad_access, "all reads aligned and in range");
}

bool case_cap_walk_bounded() {
    static FakeRegs r;
    r.set(kCfgCmdStatus, kStatusCapList);
    r.set(kCfgCapPtr, 0x48u);
    r.set(0x48u, (0x48u << 8) | 0x01u); /* points at itself */
    r.reads = 0u;
    if (!expect(find_cap(r, kCapIdPcie) == 0u, "self-loop -> 0")) return false;
    if (!expect(r.reads <= kMaxCaps + 2u, "self-loop walk is bounded")) return false;
    r.set(0x48u, (0x20u << 8) | 0x01u); /* next pointer into the header -> stop */
    if (!expect(find_cap(r, kCapIdPcie) == 0u, "pointer below 0x40 ends the walk")) return false;
    return expect(!r.bad_access, "all reads aligned and in range");
}

bool case_ext_cap_walk() {
    static FakeRegs r;
    build_port(r);
    if (!expect(find_ext_cap(r, kExtCapIdAer) == 0x180u, "AER found at 0x180 after a vendor cap"))
        return false;
    if (!expect(find_ext_cap(r, 0x0019u) == 0u, "absent ext cap -> 0")) return false;
    r.set(0x100u, (0x100u << 20) | 0x000bu); /* self-loop */
    r.reads = 0u;
    if (!expect(find_ext_cap(r, kExtCapIdAer) == 0u, "ext self-loop -> 0")) return false;
    if (!expect(r.reads <= 2u, "ext self-loop stops at once")) return false;
    r.set(0x100u, (0x040u << 20) | 0x000bu); /* next below 0x100 */
    if (!expect(find_ext_cap(r, kExtCapIdAer) == 0u, "ext next below 0x100 -> 0")) return false;
    r.set(0x100u, 0u);
    if (!expect(find_ext_cap(r, kExtCapIdAer) == 0u, "empty ext list -> 0")) return false;
    r.set(0x100u, 0xffffffffu);
    if (!expect(find_ext_cap(r, kExtCapIdAer) == 0u, "all-ones ext header -> 0")) return false;
    /* A long chain that never reaches AER still terminates. */
    for (uint32_t off = 0x100u; off < 0xffcu; off += 4u)
        r.set(off, ((off + 4u) << 20) | 0x000bu);
    r.set(0xffcu, 0x000bu);
    r.reads = 0u;
    if (!expect(find_ext_cap(r, kExtCapIdAer) == 0u, "long chain without AER -> 0")) return false;
    if (!expect(r.reads <= kMaxExtCaps, "long chain walk is bounded")) return false;
    return expect(!r.bad_access, "all reads aligned and in range");
}

bool case_snapshot_fields() {
    static FakeRegs r;
    build_port(r);
    r.set(0xacu + kPcieLnkCtlSta, 0x10120040u);
    r.set(0x180u + kAerUncorMask, 0x00400000u);
    r.set(0x180u + kAerSourceId, 0x01000100u);
    r.set(kUbusTimeout, 0x0b2d0000u);
    r.reads = 0u;
    const Snapshot s = take(r);
    if (!expect(s.pcie_cap == 0xacu && s.aer_cap == 0x180u, "cap offsets recorded")) return false;
    if (!expect(s.lnk_ctl_sta == 0x10120040u, "LNKCTL/LNKSTA read from the PCIe cap")) return false;
    if (!expect(s.uncor_mask == 0x00400000u && s.err_source_id == 0x01000100u, "AER fields read"))
        return false;
    if (!expect(s.ubus_timeout == 0x0b2d0000u, "UBUS timeout read")) return false;
    if (!expect(s.axi_read_error_data == 0xffffffffu, "AXI read error data read")) return false;
    if (!expect(r.reads < 64u, "snapshot is a short fixed set of reads")) return false;
    return expect(!r.bad_access, "all reads aligned and in range");
}

bool case_summary_checks() {
    static FakeRegs r;
    build_port(r);
    Snapshot s = take(r);
    if (!expect(link_up(s), "link up with PHY up + DL active")) return false;
    if (!expect(error_replies_suppressed(s), "both reply-disable bits -> suppressed")) return false;
    if (!expect(!errors_latched(s), "clean port -> nothing latched")) return false;

    s.status = kStatusPhyLinkUp;
    if (!expect(!link_up(s), "DL inactive -> link down")) return false;
    s.ubus_ctrl = kUbusReplyErrDis;
    if (!expect(!error_replies_suppressed(s), "only one bit -> not suppressed")) return false;

    Snapshot e = take(r);
    e.cor_status = 1u;
    if (!expect(errors_latched(e), "AER correctable status -> latched")) return false;
    e = take(r);
    e.io_sec_status = 1u << (16 + 13);
    if (!expect(errors_latched(e), "secondary received master abort -> latched")) return false;
    e = take(r);
    e.dev_ctl_sta = 1u << 16;
    if (!expect(errors_latched(e), "device status correctable -> latched")) return false;
    e = take(r);
    e.io_sec_status = 0x00ffu << 16; /* bits 16..23: not error bits */
    if (!expect(!errors_latched(e), "non-error secondary status bits ignored")) return false;
    e = take(r);
    e.aer_cap = 0u;
    e.uncor_status = 0xffffffffu;
    return expect(!errors_latched(e), "AER fields ignored when there is no AER cap");
}

struct CaseEntry {
    const char *name;
    bool (*fn)();
};

constexpr CaseEntry kCases[] = {
    {"cap_walk", case_cap_walk},
    {"cap_walk_bounded", case_cap_walk_bounded},
    {"ext_cap_walk", case_ext_cap_walk},
    {"snapshot_fields", case_snapshot_fields},
    {"summary_checks", case_summary_checks},
};

} // namespace

int main(int argc, char **argv) {
    if (argc < 2) {
        for (const auto &c : kCases)
            std::printf("%s\n", c.name);
        return 0;
    }
    for (const auto &c : kCases) {
        if (std::strcmp(argv[1], c.name) == 0) {
            return c.fn() ? 0 : 1;
        }
    }
    std::fprintf(stderr, "unknown case: %s\n", argv[1]);
    return 2;
}
