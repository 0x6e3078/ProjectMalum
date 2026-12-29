// SPDX-License-Identifier: MIT
/* Trap census (malum_trapstat=1): kernel side. See trap_census.hpp for what is counted.
 *
 * Off by default. When off, nothing is allocated, no thread exists, and the only cost is the shim comparing
 * two words per undefined-instruction trap. When on, the shim calls malum_trap_census_record() in the
 * trapping thread, and one thread wakes every N seconds to print "[malum:trap]" lines for the interval and
 * to refresh the cumulative "TrapCensus" property on MalumPi5Status (ioreg -rn MalumPi5Status -w0).
 */

#include "trap_census.hpp"
#include "jit_code.hpp"
#include "status_bcm2712.hpp"
#include "vma2_kpi.hpp"

/* Must be the first thing in the RW region: build_malum_kext.py places this section there and checks it. */
#ifndef __APPLE__ /* the test on a Mac: Mach-O names sections differently */
__attribute__((used, section(".data.malum_trap_abi")))
#endif
malum::trap_census::Abi malum_trap_census_abi = {
    malum::trap_census::kAbiMagic, nullptr, 0u, nullptr, 0u, nullptr, {}, 0u, {}, {}};

namespace malum::trap_census {

namespace {

State *g_state = nullptr;
Prev *g_prev = nullptr;
uint32_t g_period_s = 0u;
uint64_t g_shim_flags = 0u;     /* what configure_shim() published */
bool g_frint = false;           /* it published jit_code::replace_frint */
uint32_t g_flagm_patch = 0u;    /* malum_flagm_patch as applied (the default when absent) */
bool g_flagm_default = false;   /* malum_flagm_patch was absent */
bool g_shim_configured = false; /* configure_shim() has run */
bool g_rosetta_default = true;  /* no malum_rosetta_cpu */

constexpr uint32_t kRegistryProcs = 32u;
constexpr uint32_t kRegistrySites = 16u;

void put(OSObject *dict, const char *key, uint64_t value) noexcept {
    if (auto *num = kpi_OSNumber_withNumber(value, 64u)) {
        kpi_OSDictionary_setObject(dict, key, num);
        kpi_OSObject_release(num);
    }
}

void put(OSObject *dict, const char *key, const char *value) noexcept {
    if (auto *str = kpi_OSString_withCString(value)) {
        kpi_OSDictionary_setObject(dict, key, str);
        kpi_OSObject_release(str);
    }
}

/* Give `child` to `dict` under `key`. */
void adopt(OSObject *dict, const char *key, OSObject *child) noexcept {
    if (!child) return;
    kpi_OSDictionary_setObject(dict, key, child);
    kpi_OSObject_release(child);
}

/* Cumulative counters since boot, as one dictionary. */
void publish_registry(const State &st) noexcept {
    auto *root = kpi_OSDictionary_withCapacity(8u);
    if (!root) return;
    put(root, "Total", peek(st.total));
    put(root, "RewrittenWords", peek(st.rewritten_words));
    put(root, "ProcessTableOverflow", peek(st.proc_overflow));
    put(root, "SiteTableOverflow", peek(st.site_overflow));

    auto *classes = kpi_OSDictionary_withCapacity(kInsnCount);
    for (uint32_t i = 0; classes && i < kInsnCount; ++i)
        if (peek(st.by_insn[i]) != 0u) put(classes, kInsnNames[i], peek(st.by_insn[i]));
    adopt(root, "Classes", classes);

    auto *outcomes = kpi_OSDictionary_withCapacity(kDispCount);
    for (uint32_t i = 0; outcomes && i < kDispCount; ++i)
        if (peek(st.by_disp[i]) != 0u) put(outcomes, kDispNames[i], peek(st.by_disp[i]));
    adopt(root, "Outcomes", outcomes);

    auto *procs = kpi_OSDictionary_withCapacity(kRegistryProcs);
    uint64_t last_v = ~0ULL;
    uint32_t last_i = kProcSlots;
    for (uint32_t k = 0; procs && k < kRegistryProcs; ++k) {
        if (!next_top(
                kProcSlots, [&](uint32_t i) -> uint64_t { return peek(st.procs[i].total); }, last_v, last_i))
            break;
        const ProcSlot &slot = st.procs[last_i];
        auto *one = kpi_OSDictionary_withCapacity(4u);
        if (!one) break;
        put(one, "Total", last_v);
        for (uint32_t i = 0; i < kInsnCount; ++i)
            if (peek(slot.by_insn[i]) != 0u) put(one, kInsnNames[i], peek(slot.by_insn[i]));
        adopt(procs, slot.name[0] != '\0' ? slot.name : "?", one);
    }
    adopt(root, "Processes", procs);

    auto *sites = kpi_OSDictionary_withCapacity(kRegistrySites);
    last_v = ~0ULL;
    last_i = kSiteSlots;
    for (uint32_t k = 0; sites && k < kRegistrySites; ++k) {
        if (!next_top(
                kSiteSlots, [&](uint32_t i) -> uint64_t { return peek(st.sites[i].count); }, last_v, last_i))
            break;
        const SiteSlot &slot = st.sites[last_i];
        auto *one = kpi_OSDictionary_withCapacity(5u);
        if (!one) break;
        put(one, "Count", last_v);
        put(one, "Insn", static_cast<uint64_t>(slot.insn));
        put(one, "Class", kInsnNames[slot.cls < kInsnCount ? slot.cls : static_cast<uint32_t>(Insn::kOther)]);
        put(one, "Outcome",
            kDispNames[slot.disp < kDispCount ? slot.disp : static_cast<uint32_t>(Disp::kUnhandled)]);
        put(one, "Process", slot.name[0] != '\0' ? slot.name : "?");
        Line key;
        key.hex(peek(slot.pc));
        adopt(sites, key.buf, one);
    }
    adopt(root, "Sites", sites);

    (void)status::set_object("TrapCensus", root);
    kpi_OSObject_release(root);
}

void census_thread(void *) {
    uint64_t last = now_usec();
    for (;;) {
        kpi_IOSleep(g_period_s * 1000u);
        const uint64_t now = now_usec();
        tick(static_cast<uint32_t>(now / 1000000ULL),
             static_cast<uint32_t>((now - last + 500000ULL) / 1000000ULL));
        last = now;
    }
}

} // namespace

void tick(uint32_t up_s, uint32_t dt_s) noexcept {
    State *st = __atomic_load_n(&g_state, __ATOMIC_ACQUIRE);
    if (!st || !g_prev) return;
    if (report(*st, *g_prev, up_s, dt_s, [](const char *line) { klog("%s\n", line); })) publish_registry(*st);
}

bool start() noexcept {
    uint32_t arg = 0u;
    if (!kpi_PE_parse_boot_argn("malum_trapstat", &arg, sizeof(arg))) return false;
    const uint32_t period = period_seconds(arg);
    if (period == 0u) return false;

    auto *st = static_cast<State *>(kpi_IOMallocData(sizeof(State)));
    auto *prev = static_cast<Prev *>(kpi_IOMallocData(sizeof(Prev)));
    if (!st || !prev) {
        if (st) kpi_IOFreeData(st, sizeof(State));
        if (prev) kpi_IOFreeData(prev, sizeof(Prev));
        klog("[malum:trap] no memory for the census tables -> off\n");
        return false;
    }
    mem_zero(st, sizeof(State));
    mem_zero(prev, sizeof(Prev));
    g_prev = prev;
    g_period_s = period;
    __atomic_store_n(&g_state, st, __ATOMIC_RELEASE);
    if (!kpi_IOCreateThread(census_thread, nullptr)) {
        __atomic_store_n(&g_state, static_cast<State *>(nullptr), __ATOMIC_RELEASE);
        g_prev = nullptr;
        kpi_IOFreeData(st, sizeof(State));
        kpi_IOFreeData(prev, sizeof(Prev));
        klog("[malum:trap] thread create failed -> off\n");
        return false;
    }
    /* Last: from here on the shim calls malum_trap_census_record(). */
    __atomic_store_n(&malum_trap_census_abi.record, &malum_trap_census_record, __ATOMIC_RELEASE);
    klog("[malum:trap] census on: report every %us, tables %u B\n", period,
         static_cast<uint32_t>(sizeof(State)));
    return true;
}

uint64_t configure_shim() noexcept {
    uint32_t pacrw = 1u, fips_mode = 0u;
    const bool has_pacrw = kpi_PE_parse_boot_argn("malum_pacrw", &pacrw, sizeof(pacrw)) != 0;
    const bool has_fips = kpi_PE_parse_boot_argn("fips_mode", &fips_mode, sizeof(fips_mode)) != 0;
    const bool corecrypto = pac_rewrite_policy(has_pacrw, pacrw, has_fips, fips_mode);
    uint32_t flagm_arg = 0u;
    const bool has_flagm = kpi_PE_parse_boot_argn("malum_flagm_patch", &flagm_arg, sizeof(flagm_arg)) != 0;
    uint64_t flagm = flagm_policy(has_flagm, flagm_arg);
    bool frint = (flagm_patch_arg(has_flagm, flagm_arg) & kFlagmPatchFrint) != 0u;
    if ((flagm & kFlagFlagmNop) != 0u || frint) {
        /* The shim remembers the sites it has looked at and kept, so it analyses each one only once. */
        constexpr size_t kKeptBytes = kFlagmKeptSlots * sizeof(uint64_t);
        auto *kept = static_cast<uint64_t *>(kpi_IOMallocData(kKeptBytes));
        if (kept) {
            mem_zero(kept, kKeptBytes);
            __atomic_store_n(&malum_trap_census_abi.flagm_kept, kept, __ATOMIC_RELEASE);
        } else {
            flagm &= ~kFlagFlagmNop;
            frint = false;
        }
    }
    /* Without it a FRINT32Z in generated JavaScript is emulated every time (frint_site.h). */
    frint = frint && jit_code::start(malum_trap_census_abi.flagm_kept);
    __atomic_store_n(&malum_trap_census_abi.frint, frint ? &jit_code::replace_frint : nullptr,
                     __ATOMIC_RELEASE);
    uint32_t rosetta_arg = 0u;
    const bool has_rosetta =
        kpi_PE_parse_boot_argn("malum_rosetta_cpu", &rosetta_arg, sizeof(rosetta_arg)) != 0;
    const uint64_t flags = (corecrypto ? kFlagCorecryptoRw : 0u) | flagm |
                           rosetta_cpu_flags(has_rosetta, rosetta_arg, kpi_ml_get_cpu_count());
    __atomic_store_n(&malum_trap_census_abi.flags, flags, __ATOMIC_RELEASE);
    g_shim_flags = flags;
    g_frint = frint;
    g_flagm_patch = flagm_patch_arg(has_flagm, flagm_arg);
    g_flagm_default = !has_flagm;
    g_rosetta_default = !has_rosetta;
    g_shim_configured = true;
    klog("[malum:trap] flagm: fast=%u nop=%u frint=%u (malum_flagm_patch=%u%s)\n",
         (flags & kFlagFlagmFast) ? 1u : 0u, (flags & kFlagFlagmNop) ? 1u : 0u, frint ? 1u : 0u,
         g_flagm_patch, has_flagm ? "" : ", default");
    if (has_rosetta)
        klog("[malum:trap] x86_64 threads run on CPU %u, or the highest present below it "
             "(malum_rosetta_cpu)\n",
             rosetta_cpu(flags));
    const char *mode = corecrypto ? "rewrite" : "emulate";
    if (has_fips)
        klog("[malum:trap] corecrypto pages: %s (malum_pacrw=%u fips_mode=0x%x)\n", mode,
             has_pacrw ? pacrw : 1u, fips_mode);
    else
        klog("[malum:trap] corecrypto pages: %s (malum_pacrw=%u, no fips_mode)\n", mode,
             has_pacrw ? pacrw : 1u);
    return flags;
}

bool publish_policy() noexcept {
    if (!g_shim_configured) return false;
    auto *dict = kpi_OSDictionary_withCapacity(8u);
    if (!dict) return false;
    put(dict, "Flags", g_shim_flags);
    put(dict, "MalumFlagmPatch", static_cast<uint64_t>(g_flagm_patch));
    put(dict, "MalumFlagmPatchSource", g_flagm_default ? "default" : "boot-arg");
    put(dict, "VectorFastPath", (g_shim_flags & kFlagFlagmFast) != 0u ? 1ULL : 0ULL);
    put(dict, "FlagmNops", (g_shim_flags & kFlagFlagmNop) != 0u ? 1ULL : 0ULL);
    put(dict, "FrintScvtf", g_frint ? 1ULL : 0ULL);
    put(dict, "CorecryptoRewrite", (g_shim_flags & kFlagCorecryptoRw) != 0u ? 1ULL : 0ULL);
    put(dict, "RosettaCPU", static_cast<uint64_t>(rosetta_cpu(g_shim_flags)));
    put(dict, "RosettaCPUSource", g_rosetta_default ? "default" : "boot-arg");
    const bool ok = status::set_object("TrapShim", dict);
    kpi_OSObject_release(dict);
    return ok;
}

} // namespace malum::trap_census

/* Called by the EL1 shim for every EL0 undefined-instruction trap, in the trapping thread, possibly with
 * interrupts masked. Lock-free and allocation-free; proc_selfname() only copies the name out of the proc. */
extern "C" void malum_trap_census_record(uint64_t pc, uint32_t insn, uint32_t disp, uint32_t detail) {
    using namespace malum::trap_census;
    State *st = __atomic_load_n(&g_state, __ATOMIC_ACQUIRE);
    if (!st) return;
    char name[kNameLen];
    name[0] = '\0';
    kpi_proc_selfname(name, static_cast<int>(sizeof(name)));
    name[kNameLen - 1u] = '\0';
    st->record(pc, insn, disp, detail, name);
}
