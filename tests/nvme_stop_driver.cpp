// SPDX-License-Identifier: MIT
/* Host test: the NVMe driver frees memory only when the controller can no longer write to it. It compiles the
 * driver's own start, cleanup and recovery functions (cut out of the .cpp file by test_nvme_stop.py) against a
 * model controller that keeps working on an unanswered command until it is reset or loses Bus Master. */

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <initializer_list>

#include "device_memory.hpp"
#include "nvme_frontier_opt.hpp"
#include "nvme_host_memory.hpp"

using malum::DeviceDone;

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

/* The controller. pending: it has a command that it has not answered, and may write to host memory. */
struct Model {
    bool link = true, bus_master = true, hung = false, pending = false;
    bool keeps_bus_master = false; /* ignores the write that takes it away */
    bool cfg_all_ones = false;     /* config reads return 0xFFFFFFFFu while link still reports up */
    int cfg_writes = 0;
    bool identify_ok = true, hmb_times_out = false, hmb_rejected = false;
    bool expose_before_enable_fail = false;
    int enables_ok = 100; /* how many times enabling works */
    int enables_fail = 0; /* how many times it fails before that */
    int freed = 0, failed_io = 0, woken = 0;
    uint64_t last_writes_us = 0; /* how long what it wrote before it was stopped still takes to memory */
    bool can_write() const { return pending && ((link && bus_master) || last_writes_us != 0u); }
} g_hw;

constexpr uint32_t kRegCc = 0x14u, kStatus = 0x4068u, kUp = 0x30u;
constexpr uint32_t kAqa = 0x24u, kAqaKept = 31u | 31u << 16; /* it hasn't restarted: a reset is tried again */

struct MmioRegion {
    uint32_t rd32(uint32_t off) const {
        if (off == kAqa) return kAqaKept;
        return off == kStatus && g_hw.link ? kUp : 0u;
    }
    void wr32(uint32_t off, uint32_t v) const {
        CHECK(g_hw.link);
        if (off == kRegCc && v == 0u && !g_hw.hung) g_hw.pending = false;
    }
};

void free_memory(bool &allocated) {
    if (!allocated) return;
    allocated = false;
    ++g_hw.freed;
    CHECK(!g_hw.can_write());
}

namespace platform {
constexpr uint32_t kPcieMiscPcieStatus = kStatus;
struct Region {
    bool allocated;
    uint64_t phys;
    alignas(16) uint8_t bytes[4096];
    bool alloc_combined(size_t, size_t) { return allocated = true; }
    void release() { free_memory(allocated); }
    template <typename T> T *as() { return reinterpret_cast<T *>(bytes); }
};
using UncachedDmaRegion = Region;
struct DeviceDmaRegion {
    bool allocated;
    uint64_t phys;
    bool alloc(size_t, size_t) { return allocated = true; }
    void release() { free_memory(allocated); }
};
uint64_t phys_to_bcm2712_dma(uint64_t pa) {
    return pa;
}
void dsb_st() {}
template <typename Pred> bool wait_us_until(uint64_t timeout_us, uint32_t, Pred &&pred) {
    if (pred()) return true;
    g_hw.last_writes_us -= timeout_us < g_hw.last_writes_us ? timeout_us : g_hw.last_writes_us;
    return pred();
}
} // namespace platform

namespace pcie {
uint32_t ep_rd32(MmioRegion &, uint16_t) {
    CHECK(g_hw.link);
    if (g_hw.cfg_all_ones) return 0xFFFFFFFFu;
    return g_hw.bus_master ? 6u : 2u;
}
void ep_wr32(MmioRegion &, uint16_t off, uint32_t v) {
    CHECK(g_hw.link && off == 4u && (v & 2u));
    ++g_hw.cfg_writes;
    g_hw.bus_master = (v & 4u) != 0u || g_hw.keeps_bus_master;
}
} // namespace pcie

uint64_t now_usec() {
    return 0u;
}

struct IOLock {};
IOLock g_lock;
int g_driver_frees;
void kpi_IOLockFree(IOLock *) {
    CHECK(g_driver_frees == 0);
}
void kpi_IOFreeData(void *, size_t) {
    ++g_driver_frees;
}
template <typename... A> void klog(const char *, A...) {}
bool kpi_PE_parse_boot_argn(const char *, void *, int) {
    return false;
}

namespace hmb = malum::nvme::hmb;

struct QueuePair {
    platform::UncachedDmaRegion sq_dma, cq_dma;
    uint32_t depth;
};

#include "nvme_stop_types.inc"

struct NvmeDriver {
    bool online, needs_reset, dma_exposed, dma_quarantined, dma_stop_pending;
    IOLock *lock;
    MmioRegion rc, bar0;
    QueuePair admin_q, io_q;
    platform::UncachedDmaRegion scratch_dma, slot_pages;
    struct {
        uint32_t in_flight() const { return g_hw.pending ? 1u : 0u; }
        void fail_issued() {
            ++g_hw.failed_io;
            CHECK(!g_hw.can_write()); /* the owners free their buffers now */
        }
    } io;
    HostMemory hmb;
    struct {
        bool online;
        uint32_t hmpre_pages, hmmin_pages, hmminds_pages;
        uint16_t hmmaxd;
        uint64_t hmb_bytes;
    } info;
    uint32_t resets;
};

NvmeDriver *g_nvme = nullptr;

bool enable_controller_and_create_ioq(NvmeDriver &d) {
    if (g_hw.enables_fail-- > 0 || g_hw.enables_ok-- <= 0) {
        if (g_hw.expose_before_enable_fail) d.dma_exposed = true;
        g_hw.pending = true;
        return false;
    }
    d.dma_exposed = true;
    g_hw.pending = false;
    d.needs_reset = false;
    return true;
}
bool nvme_identify_and_smart(NvmeDriver &d) {
    if (g_hw.identify_ok) return true;
    g_hw.pending = true;
    d.needs_reset = true;
    return false;
}
bool enable_host_memory(NvmeDriver &d, bool) {
    if (g_hw.hmb_times_out) g_hw.pending = d.needs_reset = true;
    d.hmb.enabled = !g_hw.hmb_times_out && !g_hw.hmb_rejected;
    return d.hmb.enabled;
}
bool configure_power_management(NvmeDriver &) noexcept {
    return true;
}
void wake_done_locked(NvmeDriver &d) {
    ++g_hw.woken;
    CHECK(g_hw.failed_io == g_hw.woken); /* they look again only when they are woken */
    CHECK(!g_hw.pending || !d.online);   /* or they would try again with a dead drive */
}
void reset_tail_pace_locked(NvmeDriver &) {}
void wake_offline_waiters_locked(NvmeDriver &) {}

#include "nvme_stop.inc"

NvmeDriver g_drv;

NvmeDriver *fresh(const char *name, Model hw) {
    g_case = name;
    g_hw = hw;
    g_driver_frees = 0;
    g_nvme = nullptr;
    g_drv = {};
    g_drv.lock = &g_lock;
    g_drv.info.hmpre_pages = 4096u;
    for (auto *r : {&g_drv.admin_q.sq_dma, &g_drv.admin_q.cq_dma, &g_drv.io_q.sq_dma, &g_drv.io_q.cq_dma,
                    &g_drv.scratch_dma, &g_drv.slot_pages})
        r->allocated = true;
    return &g_drv;
}

void start(const char *name, Model hw, bool works, bool buffer, bool expect_retained = false) {
    NvmeDriver *d = fresh(name, hw);
    CHECK(start_controller(d) == works);
    CHECK(d->hmb.enabled == buffer);
    if (works) {
        CHECK(g_driver_frees == 0 && g_nvme == nullptr);
        CHECK(!d->needs_reset && g_hw.bus_master && (d->hmb.count != 0u) == buffer);
    } else if (expect_retained) {
        CHECK(g_driver_frees == 0 && g_hw.freed == 0);
        CHECK(!d->online && d->dma_quarantined && g_nvme == d);
        if (hw.hmb_times_out) CHECK(d->hmb.list.allocated && d->hmb.chunks[0].allocated);
    } else {
        CHECK(g_driver_frees == 1 && g_nvme == nullptr);
        CHECK(g_hw.freed >= 6 && !d->hmb.list.allocated && !d->hmb.chunks[0].allocated);
    }
}

void start_unstoppable() {
    NvmeDriver *d =
        fresh("cannot be stopped", {.hung = true, .keeps_bus_master = true, .identify_ok = false});
    CHECK(!start_controller(d));
    CHECK(g_hw.freed == 0 && g_driver_frees == 0 && d->dma_quarantined && d->dma_stop_pending && g_nvme == d);
}

void recover(const char *name, Model hw, bool works) {
    NvmeDriver *d = fresh(name, hw);
    d->online = true;
    CHECK(nvme_recover_controller_locked(*d) == works);
    CHECK(d->online == works && g_hw.freed == 0);
    CHECK(g_hw.bus_master == (works || !hw.link));
    if (works) {
        CHECK(g_hw.failed_io == 1 && !d->dma_quarantined);
    } else {
        /* It is stopped, so its requests end. fail_issued() checks that nothing is still on its way to memory. */
        CHECK(g_hw.failed_io == 1 && g_hw.woken == 1 && d->dma_quarantined && !d->dma_stop_pending);
    }
}

/* As long as the drive can't be stopped it may write to the buffers, so no request ends. Then it can. */
void recover_unstoppable(const char *name, Model hw) {
    NvmeDriver *d = fresh(name, hw);
    d->online = true;
    CHECK(!nvme_recover_controller_locked(*d));
    for (int again = 0; again < 3; ++again) {
        CHECK(!d->online && d->dma_quarantined && d->dma_stop_pending);
        CHECK(g_hw.failed_io == 0 && g_hw.woken == 0 && g_hw.bus_master);
        CHECK(!hw.cfg_all_ones || g_hw.cfg_writes == 0);
        CHECK(!stop_dma_and_end_io_locked(*d));
    }
    g_hw.keeps_bus_master = g_hw.cfg_all_ones = false;
    CHECK(stop_dma_and_end_io_locked(*d));
    CHECK(!d->online && d->dma_quarantined && !d->dma_stop_pending && !g_hw.bus_master);
    CHECK(g_hw.failed_io == 1 && g_hw.woken == 1 && g_hw.freed == 0);
}

} // namespace

int main() {
    start("healthy", {}, true, true);
    start("enable fails before exposure", {.enables_ok = 0}, false, false, false);
    start("enable fails after exposure", {.expose_before_enable_fail = true, .enables_ok = 0}, false, false,
          true);
    start("identify times out", {.identify_ok = false}, false, false, true);
    start("identify times out, hung", {.hung = true, .identify_ok = false}, false, false, true);
    start("identify fails, link lost", {.link = false, .identify_ok = false}, false, false, true);
    start("host memory refused", {.hmb_rejected = true}, true, false);
    start("host memory times out", {.hmb_times_out = true}, false, false, true);
    start("host memory times out, hung", {.hung = true, .hmb_times_out = true, .enables_ok = 1}, false, false,
          true);
    start_unstoppable();
    recover("recovery works", {.pending = true}, true);
    recover("the third reset works", {.pending = true, .enables_fail = 2}, true);
    recover("recovery fails", {.hung = true, .pending = true, .enables_ok = 0, .last_writes_us = 9000u},
            false);
    recover("recovery fails, link lost",
            {.link = false, .pending = true, .enables_ok = 0, .last_writes_us = 9000u}, false);
    recover_unstoppable("recovery fails, unkillable",
                        {.hung = true, .pending = true, .keeps_bus_master = true, .enables_ok = 0});
    recover_unstoppable("recovery fails, config all-ones",
                        {.hung = true, .pending = true, .cfg_all_ones = true, .enables_ok = 0});
    if (g_failures) return 1;
    std::puts("nvme stop before free: OK");
    return 0;
}
