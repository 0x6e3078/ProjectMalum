// SPDX-License-Identifier: MIT
/* jit_code.cpp against a small model of the kernel. */
#include "jit_code.hpp"
#include "trap_census.hpp"
#include "vma2_kpi.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>

using namespace malum::jit_code;

namespace {
int g_failed;
#define CHECK(x)                                                                                             \
    do {                                                                                                     \
        if (!(x)) std::printf("FAIL %d: %s\n", __LINE__, #x), g_failed = 1;                                  \
    } while (0)

constexpr uint64_t kCode = 0x119c08000u, kSize = 512u << 20;
bool g_apples = true, g_interrupts;
uint32_t g_tag = 64u;
int g_process, g_asked, g_references, g_locked, g_flushed;
bool g_writable = true, g_moved, g_gone;
uint64_t g_kept[malum::trap_census::kFlagmKeptSlots];
/* fcvtzs w5, d2; frint32z d3, d2; fcmp d2, d3; b.ne */
constexpr uint32_t kSite[4] = {0x1e780045u, 0x1e684043u, 0x1e632040u, 0x54000081u}, kScvtf = 0x1e6200a3u;
alignas(4096) uint32_t g_page[2048]; /* and the kernel's next one, which is another page of the program's */
void (*g_while_asleep)();
} // namespace

extern "C" {
bool kpi_ml_set_interrupts_enabled(bool on) {
    const bool before = g_interrupts;
    g_interrupts = on;
    return before;
}
malum::IOLock *kpi_IOLockAlloc(void) {
    return reinterpret_cast<malum::IOLock *>(&g_locked);
}
void *kpi_IOMallocData(size_t n) {
    return std::malloc(n);
}
void kpi_bzero(void *at, size_t n) {
    std::memset(at, 0, n);
}
void kpi_IOLockLock(malum::IOLock *) {
    CHECK(g_interrupts && g_locked++ == 0); /* it can sleep */
}
void kpi_IOLockUnlock(malum::IOLock *) {
    --g_locked;
    if (g_while_asleep) g_while_asleep();
}
malum::task_t kpi_current_task(void) {
    return reinterpret_cast<malum::task_t>(&g_process);
}
void *kpi_get_task_map(malum::task_t task) {
    return reinterpret_cast<void *>(task);
}
int32_t kpi_proc_selfpid(void) {
    return 100 + g_process;
}
void *kpi_proc_find(int32_t) {
    ++g_references;
    return &g_process;
}
int32_t kpi_proc_rele(void *) {
    return --g_references;
}
int kpi_csproc_get_platform_binary(void *) {
    return g_apples;
}
int kpi_mach_vm_region(void *, uint64_t *at, uint64_t *size, int flavor, void *info, uint32_t *count,
                       void **) {
    CHECK(flavor == 13 && *count == 9u);
    ++g_asked;
    if (*at >= kCode + kSize) return 1;
    *at = kCode; /* the region at or after the address */
    *size = kSize;
    static_cast<uint32_t *>(info)[1] = g_tag;
    return 0;
}
}

namespace malum::jit_code {
uint64_t translate(uint64_t va, bool write) noexcept {
    CHECK(!g_interrupts); /* nothing may change between this and the exchange */
    if (write) return g_writable ? 0u : 1u;
    if (g_gone) return 1u;
    return ((va - kCode + 0x7000000u) & ~0xfffULL) + (g_moved ? 0x4000u : 0u) + 0x800u; /* with attributes */
}
void flush_code() noexcept {
    ++g_flushed;
}
} // namespace malum::jit_code

namespace {
/* A trap at word `at` of the page that the program has at kCode + where. */
bool trap(uint64_t where, uint32_t at = 1u) {
    return replace_frint(kCode + where + at * 4u, 0x7000000u + where + at * 4u,
                         reinterpret_cast<uint64_t>(&g_page[at]));
}
bool kept(uint64_t where, uint32_t at = 1u) {
    const uint64_t pa = 0x7000000u + where + at * 4u;
    return g_kept[malum::trap_census::kept_slot(pa)] == (pa | 1u);
}
void put(uint32_t at = 0u) {
    std::memset(g_page, 0, sizeof(g_page));
    for (uint32_t i = 0; i < 4u; ++i)
        g_page[at + i] = kSite[i];
}
} // namespace

int main() {
    CHECK(start(g_kept));
    /* not one of Apple's programs; not marked as JavaScript; before and after the region: emulated from now on */
    put();
    g_apples = false;
    CHECK(!trap(0u) && kept(0u) && g_asked == 0 && g_page[1] == kSite[1]);
    g_apples = true;
    g_tag = 0u;
    CHECK(!trap(0x1000u) && kept(0x1000u) && g_asked == 1);
    g_tag = 64u;
    CHECK(!trap(kSize) && kept(kSize) && g_page[1] == kSite[1] && g_flushed == 0);
    /* replaced, for every core, and not remembered as kept */
    CHECK(trap(0x2000u) && g_page[1] == kScvtf && !kept(0x2000u) && g_flushed == 1);
    CHECK(g_page[0] == kSite[0] && g_page[2] == kSite[2] && g_page[3] == kSite[3]);
    /* the region is known now, but not for another program with the same map */
    const int asked = g_asked;
    put();
    CHECK(trap(0x3000u) && trap(0x3000u) == false && g_asked == asked);
    g_apples = false;
    g_process = 1;
    put();
    CHECK(!trap(0x4000u) && kept(0x4000u) && g_page[1] == kSite[1]);
    g_apples = true;
    /* another use of the instruction, and one whose neighbours are on another page */
    g_page[3] = 0xd503201fu;
    CHECK(!trap(0x5000u) && kept(0x5000u) && g_page[1] == kSite[1]);
    put(1021u);
    CHECK(!trap(0x6000u, 1022u) && kept(0x6000u, 1022u) && g_page[1022] == kSite[1]);
    put(1023u);
    CHECK(!trap(0x6000u, 1024u) && kept(0x6000u, 1024u) && g_page[1024] == kSite[1]);
    put(1020u);
    CHECK(trap(0x6000u, 1021u) && g_page[1021] == kScvtf);
    /* the kernel cannot write there */
    put();
    g_writable = false;
    CHECK(!trap(0x7000u) && kept(0x7000u) && g_page[1] == kSite[1]);
    g_writable = true;
    /* the page has moved or gone, or the program has written other code, while this slept: untouched, and it may trap again */
    g_moved = true;
    CHECK(!trap(0x8000u) && !kept(0x8000u) && g_page[1] == kSite[1]);
    g_moved = false;
    g_gone = true;
    CHECK(!trap(0x8000u) && !kept(0x8000u) && g_page[1] == kSite[1]);
    g_gone = false;
    g_while_asleep = [] { g_page[0] = 0xd503201fu; };
    CHECK(!trap(0x8000u) && !kept(0x8000u) && g_page[1] == kSite[1]);
    g_while_asleep = [] { g_page[1] = kScvtf; }; /* another core was faster */
    put();
    CHECK(!trap(0x8000u) && !kept(0x8000u) && g_page[1] == kScvtf);
    g_while_asleep = nullptr;
    /* or it was faster before this had begun; later code there can be replaced */
    CHECK(!trap(0x8000u) && !kept(0x8000u) && g_page[1] == kScvtf);
    put();
    CHECK(trap(0x8000u) && g_page[1] == kScvtf);
    /* or while this found that the place is not to be replaced */
    put();
    g_apples = false;
    g_process = 2;
    g_while_asleep = [] { g_page[1] = kScvtf; };
    CHECK(!trap(0x8000u) && !kept(0x8000u) && g_page[1] == kScvtf);
    g_while_asleep = nullptr;
    /* A mark stays as long as nothing has changed. But the page can go to another program, or get other code: the next look
     * replaces what is there now, and the mark is gone. */
    put();
    CHECK(!trap(0x9000u) && kept(0x9000u) && !trap(0x9000u) && kept(0x9000u) && g_page[1] == kSite[1]);
    /* flagm_fast.S counts in bits 63:48; the look at it starts that anew */
    auto &entry = g_kept[malum::trap_census::kept_slot(0x7009004u)];
    entry |= 0xffffull << 48;
    CHECK(!trap(0x9000u) && kept(0x9000u));
    entry |= 0xffffull << 48;
    g_apples = true;
    g_process = 3;
    CHECK(trap(0x9000u) && entry == 0u && g_page[1] == kScvtf);
    g_process = 0;
    /* a library in the shared cache is left alone, without a place in the table */
    put();
    CHECK(!replace_frint(0x180001004u, 0x9001004u, reinterpret_cast<uint64_t>(&g_page[1])));
    CHECK(g_page[1] == kSite[1] && g_kept[malum::trap_census::kept_slot(0x9001004u)] == 0u);
    /* more programs than entries */
    for (g_process = 2; g_process < 80; ++g_process) {
        put();
        CHECK(trap(0xa000u));
    }
    CHECK(g_references == 0 && g_locked == 0 && !g_interrupts);
    if (!g_failed) std::puts("ok");
    return g_failed;
}
