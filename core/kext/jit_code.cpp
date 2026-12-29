// SPDX-License-Identifier: MIT
/* See jit_code.hpp. */

#include "jit_code.hpp"
#include "frint_site.h"
#include "trap_census.hpp"
#include "vma2_kpi.hpp"

namespace malum::jit_code {

#ifdef MALUM_HOST_TEST /* tests/jit_code_driver.cpp */
uint64_t translate(uint64_t va, bool write) noexcept;
void flush_code() noexcept;
#else
namespace {
/* PAR_EL1 for an access of the kernel's; bit 0 is set if there is no such page, or no right to write. */
uint64_t translate(uint64_t va, bool write) noexcept {
    uint64_t par = 1u;
    if (write)
        __asm__ volatile("at s1e1w, %1\nisb\nmrs %0, par_el1" : "=r"(par) : "r"(va) : "memory");
    else
        __asm__ volatile("at s1e1r, %1\nisb\nmrs %0, par_el1" : "=r"(par) : "r"(va) : "memory");
    return par;
}

/* Every core fetches its instructions anew. All of them: the program uses another address for the word than the kernel, and only
 * where the instruction cache is physically indexed would IC IVAU of the kernel's reach it (a Cortex-A76's is, an A55's not). */
void flush_code() noexcept {
    __asm__ volatile("dsb ish\nic ialluis\ndsb ish\nisb" ::: "memory");
}
} // namespace
#endif

namespace {

/* The last regions found: JavaScriptCore has one for each program, and asking looks at every page of it. */
struct Region {
    void *map;
    uint64_t low, high;
    int32_t pid;
};
constexpr uint32_t kRegions = 32u;
Region *g_regions; /* not in the kext's own data, which has no room */
uint32_t g_next;
uint64_t *g_kept;
IOLock *g_lock;

bool is_apples(int32_t pid) noexcept {
    void *const process = kpi_proc_find(pid);
    if (!process) return false;
    const bool yes = kpi_csproc_get_platform_binary(process) != 0;
    (void)kpi_proc_rele(process);
    return yes;
}

bool marked(void *map, uint64_t pc, uint64_t &low, uint64_t &high) noexcept {
    constexpr int kExtendedInfo = 13;         /* mach/vm_region.h */
    constexpr uint32_t kJavaScriptCode = 64u; /* mach/vm_statistics.h */
    struct {
        int protection;
        uint32_t user_tag, rest[7];
    } info{};
    uint64_t at = pc, size = 0u;
    uint32_t words = sizeof(info) / sizeof(uint32_t);
    void *object = nullptr;
    if (kpi_mach_vm_region(map, &at, &size, kExtendedInfo, &info, &words, &object) != 0 || at > pc ||
        info.user_tag != kJavaScriptCode)
        return false;
    low = at;
    high = at + size;
    return true;
}

bool generated_locked(uint64_t pc) noexcept {
    void *const map = kpi_get_task_map(kpi_current_task());
    const int32_t pid = kpi_proc_selfpid();
    for (uint32_t i = 0u; i < kRegions; ++i) {
        const Region &region = g_regions[i];
        if (map && region.map == map && region.pid == pid && pc >= region.low && pc < region.high)
            return true;
    }
    uint64_t low = 0u, high = 0u;
    if (!map || !is_apples(pid) || !marked(map, pc, low, high)) return false;
    g_regions[g_next++ % kRegions] = {map, low, high, pid};
    return true;
}

/* Is pc in generated code of one of Apple's programs? Can sleep. */
bool generated(uint64_t pc) noexcept {
    const bool interrupts = kpi_ml_set_interrupts_enabled(true);
    kpi_IOLockLock(g_lock);
    const bool yes = generated_locked(pc);
    kpi_IOLockUnlock(g_lock);
    (void)kpi_ml_set_interrupts_enabled(interrupts);
    return yes;
}

constexpr bool is_frint(uint32_t w) noexcept {
    return (w & 0xfffffc00u) == 0x1e684000u; /* FRINT32Z Dd, Dn */
}

/* What to put in the place of the FRINT32Z at kva, or 0. Its neighbours have to be on the same page of 4 KiB. */
uint32_t replacement(uint64_t kva) noexcept {
    const uint64_t at = (kva & 0xfffu) / 4u;
    if (at < 1u || at > 0x3fdu) return 0u;
    return frint_site(reinterpret_cast<const volatile uint32_t *>(kva));
}

} // namespace

bool replace_frint(uint64_t pc, uint64_t pa, uint64_t kva) noexcept {
    /* The shared cache has only libraries, and flagm_fast.S does not ask the table about them. */
    if (trap_census::in_shared_cache(pc)) return false;
    /* A site that is in the table already comes here again every 65,536th time (flagm_fast.S): the page can have other code since, of
     * this program or of the next one. */
    uint64_t *const slot = &g_kept[trap_census::kept_slot(pa)];
    auto *const word = reinterpret_cast<uint32_t *>(kva);
    uint32_t old = __atomic_load_n(word, __ATOMIC_RELAXED);
    const uint32_t instead = replacement(kva);
    if (instead != 0u && generated(pc) && (translate(kva, true) & 1u) == 0u) {
        /* generated() can have slept. If the page has moved or gone meanwhile, the program traps again. */
        const uint64_t par = translate(pc, false);
        if ((par & 1u) != 0u || (par & 0x0000fffffffff000u) != (pa & ~0xfffULL) ||
            replacement(kva) != instead)
            return false;
        /* Only if the word is still the one that trapped: another core can have been faster. */
        if (!__atomic_compare_exchange_n(word, &old, instead, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
            return false;
#ifndef MALUM_HOST_TEST
        __asm__ volatile("dc cvau, %0" ::"r"(kva) : "memory");
#endif
        flush_code();
        /* bits 63:48 are flagm_fast.S's count */
        if ((__atomic_load_n(slot, __ATOMIC_RELAXED) & 0x0000ffffffffffffu) == (pa | 1u))
            __atomic_store_n(slot, 0u, __ATOMIC_RELAXED);
        return true;
    }
    /* Not if another core has replaced it already: later code at this address can be replaced, too. */
    if (is_frint(__atomic_load_n(word, __ATOMIC_RELAXED))) __atomic_store_n(slot, pa | 1u, __ATOMIC_RELAXED);
    return false;
}

bool start(uint64_t *kept) noexcept {
    g_kept = kept;
    g_regions = static_cast<Region *>(kpi_IOMallocData(kRegions * sizeof(Region)));
    if (g_regions) kpi_bzero(g_regions, kRegions * sizeof(Region));
    g_lock = kpi_IOLockAlloc();
    return g_regions && g_lock;
}

} // namespace malum::jit_code
