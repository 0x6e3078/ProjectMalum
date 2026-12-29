/* SPDX-License-Identifier: MIT */
/* core/kernel/lse2_emulate.h and lse2_ops.S on qemu-system-aarch64 -M virt -cpu cortex-a76, which raises the same
 * alignment faults as the real one. Programs run at EL0 behind page tables, and this file stands in for the parts of
 * XNU that the code meets: exception entry, vm_fault, copyin and the table of code that may fault.
 * tests/test_lse2.py builds and runs it. */
#include "el0_translate.h"

int fake_copyin(uint64_t user, void *kernel, uint64_t bytes);
void fake_user_abort(arm_saved_state64_t *ss, uint64_t esr, uint64_t far, uint32_t code, uint32_t type);
int fake_align_fault(arm_saved_state64_t *ss, int *kr);
uint64_t fake_phystokv(uint64_t pa);
void before_store(uint64_t va);
extern uint64_t fake_abi[];
#define TRAP_ABI_VA (&fake_abi[0])
/* What stands in for the kext is in a section of its own, so that the shim can tell a pointer to it from others. */
extern const uint8_t __start_fake_kext[], __stop_fake_kext[];
#define TRAP_KEXT_RX_VA ((uint64_t)__start_fake_kext)
#define TRAP_KEXT_RX_MAX ((uint64_t)(__stop_fake_kext - __start_fake_kext))
#define VMA2_PHYSTOKV_VA ((uint64_t) & fake_phystokv)
extern const uint64_t fake_phys_base, fake_phys_size;
#define VMA2_GPHYS_BASE_VA (&fake_phys_base)
#define VMA2_REAL_PHYS_SIZE_VA (&fake_phys_size)
#define VMA2_COPYIN_VA ((uint64_t) & fake_copyin)
#define VMA2_USER_ABORT_VA ((uint64_t) & fake_user_abort)
#define VMA2_ALIGN_FAULT_VA ((uint64_t) & fake_align_fault)
#define LSE2_BEFORE_STORE(va) before_store(va)
#include "malum_el1_shim.c"

#define PAGE 4096ull
#define USER 0x10000000ull     /* page n of user memory is at USER + n * PAGE */
#define LIBRARY 0x180000000ull /* what is at 0 is here too: LIBRARY + USER is in the shared cache's range */
#define CODE 0u
#define DATA 1u  /* and 2 */
#define DATA2 3u /* the memory of DATA again, under other rights */
#define PAGES 8u
#define CPUS 4u

enum { NONE, RW, RO, UNCACHED };                   /* rights of a page now */
enum { SEGV, LAZY, COPY };                         /* what vm_fault does about a fault on it */
enum { DONE, SIG_SEGV, SIG_BUS, SIG_ILL, BROKEN }; /* how a run at EL0 ended */

struct thread { /* TPIDR_EL1 */
    uint64_t resume_sp, how, far, passed, spin;
    uint64_t pad[31];
    uint64_t translated; /* 0x120 */
    uint64_t pad2[41];
    uint64_t bound; /* 0x270: not to be bound to a CPU */
    uint64_t pad3[8];
};
_Static_assert(__builtin_offsetof(struct thread, translated) == VMA2_THREAD_TRANSLATED_OFF,
               "thread->translated");
_Static_assert(__builtin_offsetof(struct thread, bound) == 0x270u, "thread->bound_processor");

uint64_t fake_abi[32];
static struct thread threads[CPUS];
static uint8_t phys[PAGES][PAGE] __attribute__((aligned(16384))); /* the shim looks at 16 KiB of code */
static uint8_t copy_page[PAGE] __attribute__((aligned(4096)));
static uint64_t l0[512] __attribute__((aligned(4096))), l1[512] __attribute__((aligned(4096)));
static uint64_t l2[512] __attribute__((aligned(4096))), l3[512] __attribute__((aligned(4096)));
static uint32_t on_fault[PAGES];
static unsigned bad, lost_race;

void *memset(void *d, int c, unsigned long n) {
    for (unsigned long i = 0; i < n; ++i)
        ((volatile uint8_t *)d)[i] = (uint8_t)c;
    return d;
}
void *memcpy(void *d, const void *s, unsigned long n) {
    for (unsigned long i = 0; i < n; ++i)
        ((volatile uint8_t *)d)[i] = ((const uint8_t *)s)[i];
    return d;
}
static void print(const char *s) {
    for (; *s; ++s)
        *(volatile uint32_t *)0x09000000UL = (uint32_t)*s;
}
static void print_hex(uint64_t v) {
    print(" 0x");
    for (int i = 60; i >= 0; i -= 4)
        if (v >> i || i == 0)
            *(volatile uint32_t *)0x09000000UL = (uint32_t) "0123456789abcdef"[v >> i & 15u];
}
static void check(int ok, const char *name) {
    if (ok) return;
    if (++bad < 20u) {
        print("FAIL ");
        print(name);
        print("\n");
    }
}
static struct thread *self(void) {
    struct thread *t;
    __asm__("mrs %0, tpidr_el1" : "=r"(t));
    return t;
}

/* Page tables: 4 KiB pages, devices and this program for EL1 only, and user pages at USER. */
static void map(uint32_t page, const void *mem, uint32_t rights) {
    uint64_t e = (uint64_t)mem | 0x743ull; /* AF, inner shareable, EL0, page */
    if (rights == NONE) e = 0;
    if (rights == RO) e |= 0x80;
    if (rights == UNCACHED) e |= 2u << 2;
    *(volatile uint64_t *)&l3[page] = 0;
    __asm__ volatile(
        "dsb ishst\ntlbi vaae1is, %0\ntlbi vaae1is, %1\ndsb ish\nisb" ::"r"((USER + page * PAGE) >> 12),
        "r"((LIBRARY + USER + page * PAGE) >> 12)
        : "memory");
    *(volatile uint64_t *)&l3[page] = e;
    __asm__ volatile("dsb ishst\nisb" ::: "memory");
}
void mmu_on(void) {
    __asm__ volatile(
        "msr mair_el1, %0\nmsr tcr_el1, %1\nmsr ttbr0_el1, %2\nisb\ntlbi vmalle1\ndsb nsh\nisb\n"
        "mrs x9, sctlr_el1\norr x9, x9, %3\nbic x9, x9, #0x800000\nmsr sctlr_el1, x9\nisb\nmsr pan, #1" ::"r"(
            0x4400ffull),                                      /* write-back, device, uncached */
        "r"(5ull << 32 | 1ull << 37 | 1ull << 23 | 0x3510ull), /* 48 bits, TBI0, TTBR0 only */
        "r"(l0), "r"(0x1005ull)
        : "x9", "memory");
}
static void tables(void) {
    l0[0] = (uint64_t)l1 | 3u;
    l1[0] = (uint64_t)l2 | 3u;
    l1[1] = 0x40000000ull | 0x701ull | 1ull << 54;                /* this program: EL1 only */
    l2[0x09000000 >> 21] = 0x09000000ull | 0x405ull | 3ull << 53; /* the UART */
    l2[USER >> 21] = (uint64_t)l3 | 3u;
    l1[LIBRARY >> 30] = (uint64_t)l2 | 3u;
}

/* XNU's part. */
#define RAM 0x40000000ull
#define FLASH 0x04000000ull /* the machine's second flash bank: memory for a program, but not RAM */
const uint64_t fake_phys_base = RAM, fake_phys_size = 256ull << 20;
static uint64_t illegal; /* phystokv panics */
static uint8_t decoy[PAGE] __attribute__((aligned(4096)));
static int use_decoy; /* the kernel's alias of DATA is elsewhere: who goes through it is found out */
uint64_t fake_phystokv(uint64_t pa) {
    if (pa - fake_phys_base >= fake_phys_size) illegal = pa;
    if (use_decoy && (pa & ~(PAGE - 1u)) == (uint64_t)phys[DATA]) return (uint64_t)decoy | (pa & (PAGE - 1u));
    return pa;
}
int fake_copyin(uint64_t user, void *kernel, uint64_t bytes) {
    const uint64_t par = at_el0(user, 0);
    if (par & 1u) return 14;
    memcpy(kernel, (const void *)((par & 0xfffffffff000ull) | (user & 0xfffu)), bytes);
    return 0;
}
__attribute__((noreturn)) void leave_el0(uint64_t sp);
__attribute__((noreturn)) static void end_run(uint64_t how, uint64_t far) {
    self()->how = how;
    self()->far = far;
    leave_el0(self()->resume_sp);
}
/* 1: the access can be repeated. */
static int vm_fault(uint64_t far, int write) {
    const uint64_t page = (far - USER) / PAGE;
    if (far < USER || page >= PAGES) return 0;
    if (self()->spin) { /* the page comes back when flipper() wants it to */
        while (at_el0(far, write) & 1u)
            __asm__("yield");
        return 1;
    }
    if (on_fault[page] == LAZY) {
        map((uint32_t)page, phys[page], RW);
    } else if (on_fault[page] == COPY && write) {
        memcpy(copy_page, phys[page], PAGE);
        map((uint32_t)page, copy_page, RW);
    } else {
        return on_fault[page] == COPY && !write && !(at_el0(far, 0) & 1u);
    }
    on_fault[page] = SEGV;
    return 1;
}
void fake_user_abort(arm_saved_state64_t *ss, uint64_t esr, uint64_t far, uint32_t code, uint32_t type) {
    (void)ss;
    if (esr >> 26 != 0x24u || (esr & 0x3fu) != code || type != ((esr >> 6 & 1u) ? 3u : 1u))
        end_run(BROKEN, 1);
    /* As XNU: it looks the page up without the tag, and reports the address with it. */
    if (!vm_fault(far & ~(0xffull << 56), type == 3u)) end_run(SIG_SEGV, far);
}
int fake_align_fault(arm_saved_state64_t *ss, int *kr) {
    (void)ss;
    (void)kr;
    self()->passed++;
    return -1;
}

void el0_sync(arm_saved_state64_t *ss) {
    uint64_t esr, far, pan;
    __asm__("mrs %0, esr_el1\nmrs %1, far_el1" : "=r"(esr), "=r"(far));
    if (esr >> 26 == 0x15u) end_run(DONE, 0); /* svc */
    if (esr >> 26 == 0u) {
        const int rc = malum_arm64e_el1_shim(ss, (uint32_t)esr);
        if (rc == SHIM_HANDLED) return;
        if (rc != SHIM_DATA_ABORT) end_run(SIG_ILL, ss->pc);
        esr = ss->esr;
        far = ss->far;
    }
    if (esr >> 26 != 0x24u) end_run(BROKEN, 2);
    if ((esr & 0x3fu) != 0x21u) {
        fake_user_abort(ss, esr, far, esr & 0x3fu, (esr >> 6 & 1u) ? 3u : 1u);
        return;
    }
    int kr = 0;
    const int rc = malum_lse2_align_fault(ss, &kr);
    __asm__("mrs %0, pan" : "=r"(pan));
    if (pan == 0u) end_run(BROKEN, 3);
    if (rc != 0) end_run(SIG_BUS, far);
}

/* A fault at EL1: as handle_kernel_abort does it, vm_fault first, then the table. */
extern const uint8_t malum_lse2_start[], malum_lse2_end[], recovery[];
struct frame {
    uint64_t x[31], elr;
};
void el1_sync(struct frame *f) {
    uint64_t esr, far;
    __asm__("mrs %0, esr_el1\nmrs %1, far_el1" : "=r"(esr), "=r"(far));
    const uint32_t code = esr & 0x3fu;
    if (esr >> 26 != 0x25u || f->elr < (uint64_t)malum_lse2_start || f->elr >= (uint64_t)malum_lse2_end) {
        print("EL1 fault, esr, far, elr:");
        print_hex(esr);
        print_hex(far);
        print_hex(f->elr);
        print("\nlse2: FAIL\n");
        register uint64_t x0 __asm__("x0") = 0x84000008;
        __asm__ volatile("hvc #0" : "+r"(x0));
    }
    __atomic_fetch_add(&lost_race, 1u, __ATOMIC_RELAXED);
    if (code >= 4u && code < 16u && vm_fault(far, esr >> 6 & 1u)) return;
    f->x[0] = 14;
    f->elr = (uint64_t)recovery;
}

void run_el0(arm_saved_state64_t *ss);
static uint64_t run(arm_saved_state64_t *ss) {
    run_el0(ss);
    return self()->how;
}
static void set_code(const uint32_t *w, uint32_t n) {
    memcpy(phys[CODE], w, n * 4u);
    __asm__ volatile("dsb ish\nic ialluis\ndsb ish\nisb" ::: "memory");
}

static uint64_t seed = 88172645463325252ull;
static uint64_t rnd(void) {
    seed ^= seed << 13;
    seed ^= seed >> 7;
    seed ^= seed << 17;
    return seed;
}

/* before_store() acts once. */
static uint32_t race_page, race_rights, race_fault, race_armed;
void before_store(uint64_t va) {
    (void)va;
    if (!race_armed) return;
    race_armed = 0;
    on_fault[race_page] = race_fault;
    map(race_page, phys[race_page], race_rights);
}

static void fresh(uint32_t rights, uint32_t fault) {
    for (uint32_t p = DATA; p < PAGES; ++p) {
        on_fault[p] = p == DATA ? fault : SEGV;
        map(p, phys[p], p == DATA ? rights : RW);
    }
    map(DATA2, phys[DATA], RO);
}

/* All forms */
#define RN 5u
#define RS 6u
#define RT 7u
struct form {
    uint32_t insn, native, bytes, stores, reads; /* native: what does the same on aligned memory */
};
static uint32_t form_count;
static struct form forms[256];
static void add_form(uint32_t insn, uint32_t native, uint32_t stores) {
    for (uint32_t size = 1; size < 4u; ++size) {
        const struct form f = {insn | size << 30 | RN << 5 | RT, native | size << 30 | RN << 5 | RT,
                               1u << size, stores, 1};
        const uint32_t sign = insn >> 23 & 1u;
        if ((insn & 0x3f000000u) == 0x19000000u && sign && size + (insn >> 22 & 3u) >= 5u) continue;
        forms[form_count++] = f;
    }
}
static void list_forms(void) {
    for (uint32_t order = 0; order < 4u; ++order) {
        for (uint32_t op = 0; op < 9u; ++op) { /* LDADD to LDUMIN, SWP */
            const uint32_t w = 0x38200000u | order << 22 | RS << 16 | op << 12;
            add_form(w, w, 1);
        }
        const uint32_t cas = 0x08a07c00u | (order & 1u) << 22 | (order >> 1) << 15 | RS << 16;
        add_form(cas, cas, 1);
    }
    add_form(0x089ffc00u, 0x089ffc00u, 1);  /* STLR */
    add_form(0x08dffc00u, 0x08dffc00u, 0);  /* LDAR */
    add_form(0x38bfc000u, 0x38bfc000u, 0);  /* LDAPR */
    for (uint32_t opc = 0; opc < 4u; ++opc) /* STLUR, LDAPUR, LDAPURS; the A76 has STUR and LDUR */
        add_form(0x19000000u | opc << 22, 0x38000000u | opc << 22, opc == 0u);
}
static int unscaled(const struct form *f) {
    return (f->insn & 0x3f200c00u) == 0x19000000u;
}

static void random_state(arm_saved_state64_t *ss) {
    memset(ss, 0, sizeof *ss);
    ss->flavor = 0x15;
    for (uint32_t r = 0; r < 31u; ++r)
        set_reg(ss, r, rnd());
    ss->sp = USER + (DATA + 1u) * PAGE;
    ss->cpsr = (uint32_t)(rnd() & 15u) << 28;
    ss->pc = USER;
}
static int same_registers(const arm_saved_state64_t *a, const arm_saved_state64_t *b, uint32_t but) {
    int same = a->sp == b->sp && a->pc == b->pc && a->cpsr == b->cpsr;
    for (uint32_t r = 0; r < 31u; ++r)
        same &= r == but || get_reg(a, r) == get_reg(b, r);
    return same;
}

/* Every form at every offset gives what the CPU itself gives on aligned memory, and only touches its own bytes. */
static void test_forms(void) {
    static arm_saved_state64_t a, b;
    static uint8_t want[64];
    for (uint32_t i = 0; i < form_count; ++i) {
        const struct form *f = &forms[i];
        for (uint32_t off = 0; off < 32u; ++off) {
            for (uint32_t n = 0; n < 24u; ++n) {
                /* the last 32 bytes of the page; the page after it is there too */
                const uint64_t at = USER + DATA * PAGE + PAGE - 32u + off;
                uint8_t *const mem = &phys[DATA][PAGE - 32u];
                const uint32_t across = (off & 15u) + f->bytes > 16u, aligned = off % f->bytes == 0u;
                const int32_t imm = unscaled(f) ? (int32_t)(rnd() % 512u) - 256 : 0;
                uint32_t insn = f->insn | ((uint32_t)imm & 0x1ffu) << 12, rn = RN;
                uint32_t native = f->native;
                if (n % 8u == 7u) { /* the zero register, and SP as the base */
                    insn |= 31u;
                    native |= 31u;
                }
                if (n % 8u == 6u && !unscaled(f)) {
                    rn = 31;
                    insn |= 31u << 5;
                    native |= 31u << 5;
                }
                random_state(&a);
                uint64_t old = rnd();
                if (n % 3u == 0u) old |= 1ull << (8u * f->bytes - 1u); /* negative */
                if (n % 4u == 0u) set_reg(&a, RS, n % 8u ? old : old | (f->bytes < 8u ? 1ull << 63 : 0ull));
                if (n % 5u == 0u) set_reg(&a, RS, old + 1u);
                b = a;
                for (uint32_t k = 0; k < 64u; ++k)
                    want[k] = (uint8_t)rnd();
                memcpy(want + off, &old, f->bytes);

                memcpy(phys[DATA + 1u] + 64, &old, 8);
                const uint32_t ref[2] = {native, 0xd4000001u};
                set_code(ref, 2);
                map(DATA + 1u, phys[DATA + 1u], RW);
                if (rn == 31u)
                    b.sp = USER + (DATA + 1u) * PAGE + 64u;
                else
                    set_reg(&b, rn, USER + (DATA + 1u) * PAGE + 64u);
                if (run(&b) != DONE) check(0, "the reference does not run");
                if (!across || aligned) memcpy(want + off, phys[DATA + 1u] + 64, f->bytes);

                memcpy(mem, want, 32);
                if (!across || aligned) memcpy(mem + off, &old, f->bytes);
                const uint64_t tag = n & 1u ? rnd() << 56 : 0u;
                const uint64_t base = (at - (uint64_t)(int64_t)imm) | tag;
                if (rn == 31u)
                    a.sp = b.sp = at; /* EL0's SP must be aligned to 16 */
                else
                    set_reg(&a, rn, base);
                if (rn == 31u && (at & 15u)) continue;
                const uint32_t code[2] = {insn, 0xd4000001u};
                set_code(code, 2);
                self()->passed = 0;
                const uint64_t how = run(&a);
                if (across && !aligned) {
                    check(how == SIG_BUS && self()->passed == 1u && a.pc == USER, "across 16 bytes");
                    check(self()->far == (rn == 31u ? at : at | tag), "across 16 bytes: the address");
                } else {
                    check(how == DONE && self()->passed == 0u, "form does not run");
                    check(same_registers(&a, &b, rn), "registers");
                }
                int same = 1;
                for (uint32_t k = 0; k < 32u; ++k)
                    same &= mem[k] == want[k];
                check(same, "memory");
            }
        }
    }
}

/* One form at offset off of the DATA page. */
static uint64_t one(const struct form *f, uint64_t at, arm_saved_state64_t *ss) {
    const uint32_t code[2] = {f->insn, 0xd4000001u};
    set_code(code, 2);
    random_state(ss);
    set_reg(ss, RN, at);
    set_reg(ss, RS, 0x1111111111111111ull); /* what is there, so that CAS stores */
    set_reg(ss, RT, 0x2222222222222222ull);
    memset(phys[DATA], 0x11, 64);
    self()->passed = 0;
    return run(ss);
}
static int changed(const uint8_t *mem) {
    int c = 0;
    for (uint32_t k = 0; k < 64u; ++k)
        c |= mem[k] != 0x11u;
    return c;
}
static int may_not_change(const struct form *f) { /* SET, min, max and SWP of these operands */
    const uint32_t op = f->insn >> 12 & 7u;
    return ((f->insn & 0x3f208c00u) == 0x38200000u && op >= 3u) || (f->insn & 0x3f20fc00u) == 0x38208000u;
}

static void test_pages(void) {
    static arm_saved_state64_t ss;
    static const uint32_t offs[2] = {1, 7}; /* inside 8 bytes (up to 4), across them */
    for (uint32_t i = 0; i < form_count; ++i) {
        for (uint32_t o = 0; o < 4u; ++o) {
            const struct form *f = &forms[i];
            const uint32_t off = offs[o & 1u];
            /* With a tag every other time: the signal has the address as the program used it. */
            const uint64_t at = (USER + DATA * PAGE + off) | (o & 2u ? 0x5aull << 56 : 0u);
            const int still = may_not_change(f);

            fresh(NONE, SEGV);
            check(one(f, at, &ss) == SIG_SEGV && self()->far == at && ss.pc == USER && !changed(phys[DATA]),
                  "unmapped");
            fresh(NONE, LAZY);
            check(one(f, at, &ss) == DONE && (still || changed(phys[DATA]) == (int)f->stores), "paged in");
            fresh(RO, SEGV);
            check(one(f, at, &ss) == (f->stores ? SIG_SEGV : DONE) && !changed(phys[DATA]), "read-only");
            check(!f->stores || self()->far == at, "read-only, the address");
            fresh(RO, COPY);
            memset(copy_page, 0, 64);
            check(one(f, at, &ss) == DONE && !changed(phys[DATA]), "copy-on-write");
            check(!f->stores || still || (changed(copy_page) && copy_page[63] == 0x11u),
                  "copy-on-write, the copy");
            fresh(UNCACHED, SEGV);
            check(one(f, at, &ss) == SIG_BUS && self()->passed == 1u && !changed(phys[DATA]), "uncached");

            /* The page changes after the check and before the compare-and-swap. */
            const uint32_t swaps = f->stores || (off & 7u) + f->bytes > 8u;
            fresh(RW, SEGV);
            race_page = DATA, race_rights = NONE, race_fault = SEGV, race_armed = 1;
            check(one(f, at, &ss) == (swaps ? SIG_SEGV : DONE) && race_armed != swaps && !changed(phys[DATA]),
                  "unmapped before the store");
            fresh(RW, SEGV);
            race_rights = RO, race_armed = 1;
            check(one(f, at, &ss) == (f->stores ? SIG_SEGV : DONE) && race_armed != swaps &&
                      !changed(phys[DATA]),
                  "read-only before the store");
            fresh(RW, SEGV);
            race_fault = COPY, race_armed = 1;
            memset(copy_page, 0x11, 64);
            check(one(f, at, &ss) == DONE && race_armed != swaps && !changed(phys[DATA]) &&
                      (still || changed(copy_page) == (int)f->stores),
                  "copy-on-write before the store");
            race_armed = 0;
        }
    }
    fresh(RW, SEGV);
}

/* Across 16 bytes the alignment fault comes before everything that the page tables have to say, as on an M1. */
static void test_across(void) {
    static arm_saved_state64_t ss;
    static const uint32_t first[4] = {NONE, RO, RW, UNCACHED};
    for (uint32_t i = 0; i < form_count; ++i) {
        const struct form *f = &forms[i];
        for (uint32_t n = 0; n < 16u; ++n) {
            const uint32_t over =
                1u + (uint32_t)(rnd() % (f->bytes - 1u)); /* this many bytes on the far side */
            const uint64_t tag = n & 8u ? 0x5aull << 56 : 0u;
            const uint64_t at = (USER + (DATA + 1u) * PAGE - (n & 4u ? 0u : 512u) - over) | tag;
            fresh(first[n & 3u], LAZY); /* nothing may be paged in either */
            map(DATA + 1u, phys[DATA + 1u], n & 1u ? NONE : RO);
            memset(phys[DATA], 0x11, PAGE);
            memset(phys[DATA + 1u], 0x11, PAGE);
            const uint64_t how = one(f, at, &ss);
            check(how == SIG_BUS && self()->far == at && self()->passed == 1u && ss.pc == USER,
                  "across 16 bytes, whatever the pages are");
            check(get_reg(&ss, RT) == 0x2222222222222222ull && on_fault[DATA] == LAZY, "across, registers");
            int same = 1;
            for (uint32_t k = 0; k < PAGE; ++k)
                same &= phys[DATA][k] == 0x11u && phys[DATA + 1u][k] == 0x11u;
            check(same, "across 16 bytes, memory");
        }
        if (!unscaled(f)) continue;
        /* Addresses that are not the program's: the same across 16 bytes. Inside them there is no memory. */
        static const uint64_t others[] = {0xfffffe0008d80000ull, 0x0000800000000000ull,
                                          0x5a00800000000000ull};
        for (uint32_t k = 0; k < sizeof others / sizeof *others; ++k) {
            check(one(f, others[k] + 15u, &ss) == SIG_BUS && self()->far == others[k] + 15u,
                  "kernel address, across");
            check(one(f, others[k] + 1u, &ss) == SIG_SEGV && self()->far == others[k] + 1u &&
                      self()->passed == 0u,
                  "kernel address, inside");
        }
    }
    fresh(RW, SEGV);
}

/* Threads of Rosetta: byte by byte, and nothing is stored if a page is missing. */
static void test_across_translated(void) {
    static arm_saved_state64_t ss;
    self()->translated = self()->bound = 1;
    for (uint32_t i = 0; i < form_count; ++i) {
        const struct form *f = &forms[i];
        if (!unscaled(f)) continue;
        for (uint32_t over = 1; over < f->bytes; ++over) {
            for (uint32_t end = 0; end < 2u; ++end) { /* 1: over the end of the page */
                const uint64_t at = USER + (DATA + 1u) * PAGE - (end ? 0u : 512u) - over;
                fresh(RW, SEGV);
                uint8_t *const low = &phys[DATA][PAGE - (end ? 0u : 512u) - over];
                uint8_t *const high = end ? phys[DATA + 1u] : low + over;
                memset(phys[DATA + 1u], 0x11, 64);
                const uint32_t code[2] = {f->insn, 0xd4000001u};
                set_code(code, 2);
                random_state(&ss);
                set_reg(&ss, RN, at);
                set_reg(&ss, RT, 0x8877665544332211ull);
                memset(phys[DATA], 0x11, PAGE);
                self()->passed = 0;
                check(run(&ss) == DONE && self()->passed == 0u, "translated, across 16 bytes");
                for (uint32_t b = 0; b < f->bytes; ++b) {
                    const uint8_t is = b < over ? low[b] : high[b - over];
                    check(is == (f->stores ? 0x11u * (b + 1u) : 0x11u), "translated, across: memory");
                }
                if (!f->stores)
                    check(get_reg(&ss, RT) == (~0ull >> (64u - 8u * f->bytes) & 0x1111111111111111ull),
                          "translated, across: value");
                if (!end) continue;
                map(DATA + 1u, phys[DATA + 1u], NONE); /* nothing is stored if the second page is missing */
                memset(phys[DATA], 0x11, PAGE);
                check(one(f, at, &ss) == SIG_SEGV && self()->far == USER + (DATA + 1u) * PAGE &&
                          low[0] == 0x11u,
                      "translated, across: no second page");
            }
        }
    }
    self()->translated = self()->bound = 0;
    fresh(RW, SEGV);
}

/* An aligned LDAPUR or STLUR is emulated through the kernel's alias of the page. A device has none. */
static void test_device(void) {
    static arm_saved_state64_t ss;
    fresh(RW, SEGV);
    for (uint32_t i = 0; i < form_count; ++i) {
        if (!unscaled(&forms[i])) continue;
        map(DATA, phys[DATA], RW);
        check(one(&forms[i], USER + DATA * PAGE, &ss) == DONE && !illegal, "LDAPUR or STLUR in RAM");
        map(DATA, (const void *)FLASH, UNCACHED);
        check(one(&forms[i], USER + DATA * PAGE, &ss) == SIG_ILL && ss.pc == USER && !illegal,
              "device memory");
        /* the last bytes of RAM, then a device */
        map(DATA, (const void *)(RAM + fake_phys_size - PAGE), RW);
        map(DATA + 1u, (const void *)FLASH, UNCACHED);
        self()->translated = self()->bound = 1; /* a native program gets SIGBUS before that */
        check(one(&forms[i], USER + (DATA + 1u) * PAGE - 1u, &ss) == SIG_ILL && !illegal,
              "RAM, then a device");
        self()->translated = self()->bound = 0;
        illegal = 0;
    }
    fresh(RW, SEGV);
}

/* RAM that is not write-back, like a graphics buffer: an aligned LDAPUR or STLUR has to use the program's address, as
 * the kernel's alias of the page is cached. */
static void test_uncached(void) {
    static arm_saved_state64_t ss, ref;
    for (uint32_t i = 0; i < form_count; ++i) {
        const struct form *f = &forms[i];
        if (!unscaled(f)) continue;
        for (uint32_t off = 0; off < 32u; off += f->bytes) {
            const uint64_t at = USER + DATA * PAGE + off;
            for (uint32_t tag = 0; tag < 4u; ++tag) {
                struct form native = *f;
                self()->translated = self()->bound = tag >> 1;
                fresh(RW, SEGV); /* what the CPU's own instruction does */
                native.insn = f->native;
                check(one(&native, at, &ref) == DONE, "the reference");
                static uint8_t want[64];
                memcpy(want, phys[DATA], 64);
                fresh(UNCACHED, SEGV);
                memset(decoy, 0x77, 64);
                use_decoy = 1;
                const uint64_t how = one(f, at | (tag & 1u ? 0x5aull << 56 : 0u), &ss);
                use_decoy = 0;
                int same = 1;
                for (uint32_t k = 0; k < 64u; ++k)
                    same &= phys[DATA][k] == want[k] && decoy[k] == 0x77u;
                check(how == DONE && ss.pc == ref.pc && self()->passed == 0u, "uncached, aligned");
                check(same, "uncached: through the kernel's alias");
                check(f->stores || get_reg(&ss, RT) == get_reg(&ref, RT), "uncached: what was loaded");
            }
        }
        self()->translated = self()->bound = 0;
    }
    fresh(RW, SEGV);
}

/* What has to go to XNU's own helper, untouched. */
static void test_passed_on(void) {
    static arm_saved_state64_t ss;
    static const uint32_t others[] = {
        0x885ffc00u | RN << 5 | RT,            /* LDAXR W */
        0x885f7c00u | RN << 5 | RT,            /* LDXR W */
        0x8800fc00u | RS << 16 | RN << 5 | RT, /* STLXR W */
        0x48207c00u | RS << 16 | RN << 5 | 8u, /* CASP X */
    };
    fresh(RW, SEGV);
    for (uint32_t i = 0; i < sizeof others / sizeof *others; ++i) {
        int kr = 0; /* called directly: qemu may end STLXR without a fault, as there is no reservation */
        set_code(&others[i], 1);
        random_state(&ss);
        set_reg(&ss, RN, USER + DATA * PAGE + 1u);
        self()->passed = 0;
        check(malum_lse2_align_fault(&ss, &kr) == -1 && self()->passed == 1u, "exclusive or pair");
    }
    self()->translated = self()->bound = 1;
    for (uint32_t i = 0; i < form_count; ++i) {
        if (unscaled(&forms[i])) {
            check(one(&forms[i], USER + DATA * PAGE + 1u, &ss) == DONE, "translated LDAPUR");
            continue;
        }
        check(one(&forms[i], USER + DATA * PAGE + 1u, &ss) == SIG_BUS && self()->passed == 1u &&
                  !changed(phys[DATA]),
              "translated thread");
    }
    self()->translated = 0;

    /* Kernel addresses: EL0 can't reach them, so EL1 must not do it instead. The state is as the CPU leaves it. */
    static const uint64_t kernel[] = {0xfffffe0008d80001ull, 0x0080000000000001ull, 0x0000800000000001ull,
                                      0xff80000000000001ull, 0x00007fffffffffffull};
    for (uint32_t i = 0; i < form_count; ++i) {
        const uint32_t code[1] = {forms[i].insn};
        set_code(code, 1);
        for (uint32_t k = 0; k < sizeof kernel / sizeof *kernel; ++k) {
            int kr = 0;
            random_state(&ss);
            set_reg(&ss, RN, kernel[k]);
            self()->passed = 0;
            check(malum_lse2_align_fault(&ss, &kr) == -1 && self()->passed == 1u, "kernel address");
        }
    }
    /* This program is mapped for EL1 only. */
    static uint64_t secret[4] __attribute__((aligned(32))) = {0x1111111111111111ull, 0x1111111111111111ull};
    for (uint32_t i = 0; i < form_count; ++i) {
        check(one(&forms[i], (uint64_t)secret + 1u, &ss) == SIG_SEGV && secret[0] == 0x1111111111111111ull &&
                  secret[1] == secret[0] && get_reg(&ss, RT) == 0x2222222222222222ull,
              "memory of EL1");
    }
}

/* FRINT32Z in generated JavaScript: when the shim calls the kext (core/kext/jit_code.cpp), and what a slower core does that finds
 * the SCVTF in its place already. */
#define IN_FAKE_KEXT __attribute__((section("fake_kext"), noinline, used))
static uint64_t frint_seen[3], frint_calls, census_insn, census_disp, census_calls;
static _Bool frint_answer;
IN_FAKE_KEXT static _Bool fake_replace_frint(uint64_t pc, uint64_t pa, uint64_t kva) {
    frint_seen[0] = pc;
    frint_seen[1] = pa;
    frint_seen[2] = kva;
    ++frint_calls;
    return frint_answer;
}
IN_FAKE_KEXT static void fake_record(uint64_t pc, uint32_t insn, uint32_t disp, uint32_t detail) {
    (void)pc;
    (void)detail;
    census_insn = insn;
    census_disp = disp;
    ++census_calls;
}
static uint64_t outside_calls;
static _Bool outside_the_kext(uint64_t pc, uint64_t pa, uint64_t kva) {
    (void)pc, (void)pa, (void)kva;
    ++outside_calls;
    return 1;
}
static void test_frint(void) {
    static uint64_t context[0x350 / 8]; /* arm_context_t: with the FP registers behind the others */
    arm_saved_state64_t *const ss = (arm_saved_state64_t *)context;
    uint64_t *const q = (uint64_t *)((uint8_t *)context + CTX_NEON_Q_OFF);
    const uint64_t at = 8u, pc = USER + CODE * PAGE + at;
    static const struct {
        uint32_t insn;
        int magic, function, translated, answer, rc, call;
        uint64_t disp;
        const char *name;
    } cases[] = {
        {0x1e684043u, 1, 1, 0, 1, SHIM_HANDLED, 1, CENSUS_WORD_REWRITE, "FRINT32Z replaced"},
        {0x1e684043u, 1, 1, 0, 0, SHIM_HANDLED, 1, CENSUS_EMUL_TIER3, "FRINT32Z kept"},
        {0x1e684043u, 1, 0, 0, 1, SHIM_HANDLED, 0, CENSUS_EMUL_TIER3, "FRINT32Z, switched off"},
        {0x1e684043u, 1, 2, 0, 1, SHIM_HANDLED, 0, CENSUS_EMUL_TIER3, "FRINT32Z, not a function of the kext"},
        {0x1e684043u, 0, 1, 0, 1, SHIM_HANDLED, 0, 0, "FRINT32Z without a kext"},
        {0x1e684043u, 1, 1, 1, 1, SHIM_HANDLED, 0, CENSUS_EMUL_TIER3, "FRINT32Z of an x86 program"},
        {0x1e284043u, 1, 1, 0, 1, SHIM_HANDLED, 0, CENSUS_EMUL_TIER3, "FRINT32Z of a float"},
        {0x1e68c043u, 1, 1, 0, 1, SHIM_HANDLED, 0, CENSUS_EMUL_TIER3, "FRINT32X"},
        {0x1e694043u, 1, 1, 0, 1, SHIM_HANDLED, 0, CENSUS_EMUL_TIER3, "FRINT64Z"},
        {0x1e7e0043u, 1, 1, 0, 1, SHIM_HANDLED, 0, CENSUS_EMUL_TIER3, "FJCVTZS"},
        /* another core has just put it there: fetch it again, no SIGILL */
        {0x1e6200a3u, 1, 1, 0, 1, SHIM_HANDLED, 0, CENSUS_RETRY, "SCVTF of a faster core"},
        {0x1e6203ffu, 1, 1, 0, 1, SHIM_HANDLED, 0, CENSUS_RETRY, "SCVTF D31, WZR of a faster core"},
        {0x00000000u, 1, 1, 0, 1, SHIM_UNHANDLED, 0, CENSUS_UNHANDLED, "UDF"},
    };
    for (uint32_t i = 0; i < sizeof cases / sizeof *cases; ++i) {
        const uint32_t code[4] = {0xd503201fu, 0x1e780045u, cases[i].insn, 0xd4000001u};
        set_code(code, 4);
        memset(context, 0, sizeof context);
        ss->flavor = 0x15u;
        ss->pc = pc;
        *(uint32_t *)((uint8_t *)context + CTX_NEON_FLAVOR_OFF) = ARM_NEON_SAVED_STATE64;
        q[4] = 0xc01e000000000000ull; /* d2 = -7.5 */
        fake_abi[0] = cases[i].magic ? TRAP_ABI_MAGIC : 1u;
        fake_abi[1] = (uint64_t)&fake_record;
        fake_abi[TRAP_ABI_FRINT] = cases[i].function == 1   ? (uint64_t)&fake_replace_frint
                                   : cases[i].function == 2 ? (uint64_t)&outside_the_kext
                                                            : 0u;
        self()->translated = (uint64_t)cases[i].translated;
        self()->bound = 1;
        frint_answer = cases[i].answer != 0;
        frint_calls = census_calls = outside_calls = 0;
        const int rc = malum_arm64e_el1_shim(ss, 0);
        const int again = cases[i].disp == CENSUS_RETRY;
        check(rc == cases[i].rc && ss->pc == pc + (rc == SHIM_HANDLED && !again ? 4u : 0u), cases[i].name);
        check(frint_calls == (uint64_t)cases[i].call && outside_calls == 0u, cases[i].name);
        check(census_calls == (uint64_t)cases[i].magic, cases[i].name);
        if (cases[i].magic)
            check(census_disp == cases[i].disp && census_insn == cases[i].insn, cases[i].name);
        if (cases[i].call)
            check(frint_seen[0] == pc && frint_seen[1] == (uint64_t)phys[CODE] + at &&
                      frint_seen[2] == frint_seen[1],
                  "what the kext is told");
        if (cases[i].insn == 0x1e684043u)
            check(q[6] == 0xc01c000000000000ull && q[7] == 0u, "-7.5 becomes -7");
    }
    memset(fake_abi, 0, sizeof fake_abi);
    self()->translated = 0;
}

/* LDRAA and LDRAB. In the shared cache the plain load takes the place of one that follows the LDR of its base register.
 * Everywhere else, and in a page that the program can write, they are emulated and the page stays as it is. */
#define LDRAA(m, imm, back, rn, rt)                                                                          \
    (0xf8200400u | (uint32_t)(m) << 23 | ((uint32_t)(imm) & 0x200u) << 13 |                                  \
     ((uint32_t)(imm) & 0x1ffu) << 12 | (uint32_t)(back) << 11 | (rn) << 5 | (rt))
#define LDR_BASE (0xf9400000u | 4u << 5 | RN) /* LDR X5, [X4] */
#define NOP 0xd503201fu
#define SVC 0xd4000001u
static void ldraa_one(uint64_t base, uint32_t before, uint32_t insn, uint32_t first, uint32_t rights,
                      int replaced) {
    static arm_saved_state64_t ss;
    const uint32_t code[3] = {before, insn, SVC};
    uint64_t *const mem = (uint64_t *)phys[DATA];
    const uint32_t back = insn >> 11 & 1u;
    const int64_t offset =
        (int64_t)((uint64_t)(insn >> 22 & 1u) << 63 | (uint64_t)(insn >> 12 & 0x1ffu) << 54) >> 51;
    const uint64_t object = USER + DATA * PAGE + 2048u;
    fresh(RW, SEGV);
    map(CODE, phys[CODE], rights);
    memset(phys[CODE], 0, PAGE);
    memcpy(phys[CODE] + first * 4u, code, sizeof code);
    __asm__ volatile("dsb ish\nic ialluis\ndsb ish\nisb" ::: "memory");
    for (uint32_t i = 0; i < PAGE / 8u; ++i)
        mem[i] = 0x1000u + i;
    *(uint64_t *)phys[DATA + 1u] = object;
    for (uint32_t turn = 0; turn < 2u; ++turn) {
        random_state(&ss);
        ss.pc = base + USER + first * 4u;
        set_reg(&ss, 4, USER + (DATA + 1u) * PAGE);
        set_reg(&ss, RN, object);
        check(run(&ss) == DONE && ss.pc == base + USER + first * 4u + 12u, "LDRAA does not run");
        check(get_reg(&ss, RT) == 0x1000u + 256u + (uint64_t)(offset / 8), "LDRAA: what was loaded");
        check(get_reg(&ss, RN) == object + (uint64_t)(back ? offset : 0), "LDRAA: write-back");
        const uint32_t now = *(volatile uint32_t *)(phys[CODE] + first * 4u + 4u);
        check((now != insn) == replaced, replaced ? "LDRAA was not replaced" : "LDRAA was replaced");
    }
    int same = 1;
    for (uint32_t i = 0; i < PAGE / 4u; ++i)
        same &= i - first < 3u || ((volatile uint32_t *)phys[CODE])[i] == 0u;
    check(same, "LDRAA: the words around it");
    map(CODE, phys[CODE], RO);
}
static void test_ldraa(void) {
    static arm_saved_state64_t ss;
    static const int32_t imms[] = {0, 1, 5, 31, 32, 255, -1, -32, -33, -256};
    for (uint32_t key = 0; key < 2u; ++key) {
        for (uint32_t back = 0; back < 2u; ++back) {
            for (uint32_t i = 0; i < sizeof imms / sizeof *imms; ++i) {
                const int32_t imm = imms[i];
                const uint32_t w = LDRAA(key, imm, back, RN, RT);
                const int fits = imm >= -32 && (!back || imm < 32);
                ldraa_one(LIBRARY, LDR_BASE, w, 8, RO, fits);
                ldraa_one(LIBRARY, NOP, w, 8, RO, 0);                        /* data that looks like one */
                ldraa_one(LIBRARY, 0xf9400000u | 4u << 5 | 9u, w, 8, RO, 0); /* LDR of another register */
                ldraa_one(LIBRARY, LDR_BASE, w, 8, RW, 0);                   /* a program's own copy */
                ldraa_one(0, LDR_BASE, w, 8, RO, 0);                         /* an app */
            }
        }
    }
    /* The first word of a page: what is before it is not looked for. */
    const uint32_t start_of_page[2] = {LDRAA(0, 1, 0, RN, RT), SVC};
    fresh(RW, SEGV);
    set_code(start_of_page, 2);
    random_state(&ss);
    ss.pc = LIBRARY + USER;
    set_reg(&ss, RN, USER + DATA * PAGE);
    check(run(&ss) == DONE && *(volatile uint32_t *)phys[CODE] == start_of_page[0],
          "LDRAA at the start of a page");

    /* Another core has replaced it between the trap and the look at it: run it again, no SIGILL. */
    for (uint32_t back = 0; back < 2u; ++back) {
        for (int32_t imm = -32; imm < 32; ++imm) {
            uint32_t w[2] = {0, SVC};
            check(ldraa_plain(LDRAA(0, imm, back, RN, RT), &w[0]), "has a plain load");
            set_code(w, 2);
            random_state(&ss);
            const arm_saved_state64_t before = ss;
            check(malum_arm64e_el1_shim(&ss, 0) == SHIM_HANDLED && same_registers(&ss, &before, 32),
                  "SIGILL when another core was faster");
        }
    }
}

/* Several CPUs. Programs: x0 address, x2 how often. */
extern const uint32_t adder[], byte_adder[], store_loop[], load_loop[], ldraa_loop[], programs_end[];
static uint32_t phase, finished, workers;
static uint64_t errors[CPUS];
struct job {
    const uint32_t *program;
    uint64_t at, base; /* base: 0 or LIBRARY */
};
static struct job jobs[CPUS];
enum { TIMES = 8000 };
static uint32_t times = TIMES;

static void work(uint32_t cpu) {
    static arm_saved_state64_t states[CPUS];
    arm_saved_state64_t *ss = &states[cpu];
    if (jobs[cpu].program == 0) return;
    memset(ss, 0, sizeof *ss);
    ss->flavor = 0x15;
    ss->pc = jobs[cpu].base + USER + (uint64_t)((const uint8_t *)jobs[cpu].program - (const uint8_t *)adder);
    ss->x[0] = jobs[cpu].at;
    ss->x[2] = times;
    ss->x[6] = 0x1234;
    self()->spin = 1;
    if (run(ss) != DONE) errors[cpu] = 1ull << 32;
    errors[cpu] += ss->x[7];
    self()->spin = 0;
    __atomic_fetch_add(&finished, 1u, __ATOMIC_SEQ_CST);
}
void other_cpu(uint64_t cpu) {
    __asm__ volatile("msr tpidr_el1, %0\nisb" ::"r"(&threads[cpu]));
    for (uint32_t seen = 0;;) {
        while (__atomic_load_n(&phase, __ATOMIC_ACQUIRE) == seen)
            __asm__("yield");
        seen++;
        work((uint32_t)cpu);
    }
}
static void start(void) {
    memset(errors, 0, sizeof errors);
    __atomic_store_n(&finished, 0u, __ATOMIC_SEQ_CST);
    workers = 0;
    for (uint32_t c = 0; c < CPUS; ++c)
        workers += jobs[c].program != 0;
    __atomic_fetch_add(&phase, 1u, __ATOMIC_SEQ_CST);
}
/* While the others work, this CPU takes the page away and gives it back: nothing may be written in between. */
static uint32_t flipper(void) {
    uint32_t flips = 0;
    while (__atomic_load_n(&finished, __ATOMIC_ACQUIRE) != workers) {
        const volatile uint64_t *m = (const volatile uint64_t *)phys[DATA];
        map(DATA, phys[DATA], flips & 1u ? RO : NONE);
        const uint64_t a = m[0], b = m[1];
        for (uint32_t i = 0; i < 50u; ++i)
            __asm__("yield");
        check(m[0] == a && m[1] == b, "written after the page was taken away");
        map(DATA, phys[DATA], RW);
        while (m[0] == a && m[1] == b && __atomic_load_n(&finished, __ATOMIC_ACQUIRE) != workers)
            __asm__("yield");
        for (uint64_t i = rnd() & 63u; i != 0u; --i)
            __asm__("yield");
        flips++;
    }
    return flips;
}
/* Three CPUs run one LDRAA while it is replaced, again and again. */
static void test_ldraa_threads(void) {
    const uint32_t at = (uint32_t)(ldraa_loop - adder) + 1u;
    uint64_t *const mem = (uint64_t *)phys[DATA];
    fresh(RW, SEGV);
    for (uint32_t turn = 0; turn < 300u; ++turn) {
        set_code(adder, (uint32_t)(programs_end - adder));
        mem[0] = USER + DATA * PAGE + 64u;
        mem[8 + 2] = 0x1234;
        jobs[0].program = 0;
        jobs[1] = jobs[2] = jobs[3] = (struct job){ldraa_loop, USER + DATA * PAGE, LIBRARY};
        times = 40;
        start();
        while (__atomic_load_n(&finished, __ATOMIC_ACQUIRE) != workers)
            __asm__("yield");
        check(errors[1] + errors[2] + errors[3] == 0u, "LDRAA on several CPUs");
        check(((volatile uint32_t *)phys[CODE])[at] == 0xf94008a3u, "LDRAA on several CPUs: not replaced");
    }
    times = TIMES;
}
static void test_threads(void) {
    const uint64_t data = USER + DATA * PAGE;
    set_code(adder, (uint32_t)(programs_end - adder));
    for (uint32_t flip = 0; flip < 2u; ++flip) {
        for (uint32_t off = 1; off < 8u; off += 3u) { /* 1, 4 and 7 */
            fresh(RW, SEGV);
            memset(phys[DATA], 0, 64);
            jobs[0].program = 0;
            jobs[1] = jobs[2] = (struct job){adder, data + off, 0};
            jobs[3] = (struct job){byte_adder, data + 15u, 0}; /* a neighbour, with the CPU's own LDADDB */
            start();
            const uint32_t flips = flip ? flipper() : 0u;
            while (__atomic_load_n(&finished, __ATOMIC_ACQUIRE) != workers)
                __asm__("yield");
            uint64_t sum = 0;
            memcpy(&sum, phys[DATA] + off, 8);
            check(errors[1] + errors[2] + errors[3] == 0u, "adder stopped");
            check(sum == (off == 7u ? sum : 2ull * TIMES), "lost an add");
            if (off == 7u) check((sum & 0xffffffffull) == 2u * TIMES, "lost an add across 8 bytes");
            check(off == 7u || phys[DATA][15] == (uint8_t)TIMES, "lost a neighbour's add");
            if (flip) {
                print("page taken away");
                print_hex(flips);
                print(" times\n");
            }
        }
        for (uint32_t off = 1; off < 8u; off += 2u) {
            fresh(RW, SEGV);
            memset(phys[DATA], 0, 64);
            jobs[1] = (struct job){store_loop, data + off, 0};
            jobs[2] = (struct job){load_loop, data + off, 0};
            jobs[3] = (struct job){load_loop, USER + DATA2 * PAGE + off, 0}; /* read-only here */
            start();
            if (flip) (void)flipper();
            while (__atomic_load_n(&finished, __ATOMIC_ACQUIRE) != workers)
                __asm__("yield");
            check(errors[1] + errors[2] + errors[3] == 0u, "torn or stopped");
        }
    }
    print("faults inside the routines");
    print_hex(lost_race);
    print("\n");
    check(lost_race > 0u, "the pages never changed inside the routines");
}

extern void other_start(void);
void test_main(void) {
    __asm__ volatile("msr tpidr_el1, %0\nisb" ::"r"(&threads[0]));
    map(CODE, phys[CODE], RO);
    fresh(RW, SEGV);
    list_forms();
    test_forms();
    print("forms\n");
    test_pages();
    print("pages\n");
    test_across();
    test_across_translated();
    print("across 16 bytes\n");
    test_device();
    test_uncached();
    test_passed_on();
    print("passed on\n");
    test_frint();
    print("frint\n");
    test_ldraa();
    print("LDRAA\n");
    for (uint64_t c = 1; c < CPUS; ++c) {
        register uint64_t x0 __asm__("x0") = 0xc4000003; /* PSCI CPU_ON */
        register uint64_t x1 __asm__("x1") = c;
        register uint64_t x2 __asm__("x2") = (uint64_t)&other_start;
        register uint64_t x3 __asm__("x3") = c;
        __asm__ volatile("hvc #0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x3) : "memory");
        check(x0 == 0u, "CPU_ON");
    }
    test_ldraa_threads();
    print("LDRAA on several CPUs\n");
    test_threads();
    print(bad ? "lse2: FAIL\n" : "lse2: PASS\n");
    register uint64_t x0 __asm__("x0") = 0x84000008; /* PSCI SYSTEM_OFF */
    __asm__ volatile("hvc #0" : "+r"(x0));
}
void first_cpu(void) {
    tables();
}

/* clang-format off */
__asm__(".section .text.boot, \"ax\"\n.global _start, other_start\n"
        "_start:\n"
        "adrp x0, stacks\nadd x0, x0, :lo12:stacks\nadd sp, x0, #0x4000\nadr x0, vectors\nmsr vbar_el1, x0\n"
        "bl first_cpu\nbl mmu_on\nbl test_main\n1: wfi\nb 1b\n"
        "other_start:\n" /* x0: number */
        "mov x19, x0\nadrp x0, stacks\nadd x0, x0, :lo12:stacks\nadd x1, x19, #1\nadd x0, x0, x1, lsl #14\nmov sp, x0\n"
        "adr x0, vectors\nmsr vbar_el1, x0\nbl mmu_on\nmov x0, x19\nbl other_cpu\n"

        ".balign 2048\nvectors:\n"
        ".rept 4\nb .\n.balign 128\n.endr\n"
        "b from_el1\n.balign 128\n.rept 3\nb .\n.balign 128\n.endr\n"
        "b from_el0\n.balign 128\n.rept 3\nb .\n.balign 128\n.endr\n"
        ".rept 4\nb .\n.balign 128\n.endr\n"

        ".macro all op, p1=0\n"
        "\\op x2, x3, [sp, #0x18]\n\\op x4, x5, [sp, #0x28]\n\\op x6, x7, [sp, #0x38]\n\\op x8, x9, [sp, #0x48]\n"
        "\\op x10, x11, [sp, #0x58]\n\\op x12, x13, [sp, #0x68]\n\\op x14, x15, [sp, #0x78]\n\\op x16, x17, [sp, #0x88]\n"
        "\\op x18, x19, [sp, #0x98]\n\\op x20, x21, [sp, #0xa8]\n\\op x22, x23, [sp, #0xb8]\n\\op x24, x25, [sp, #0xc8]\n"
        "\\op x26, x27, [sp, #0xd8]\n\\op x28, x29, [sp, #0xe8]\n.endm\n"

        /* arm_saved_state64_t at SP; its address is also kept for leave_el0 */
        "from_el0:\nsub sp, sp, #0x130\nstp x0, x1, [sp, #8]\nall stp\nstr x30, [sp, #0xf8]\n"
        "mov x0, #0x15\nstr x0, [sp]\nmrs x0, sp_el0\nmrs x1, elr_el1\nstp x0, x1, [sp, #0x100]\n"
        "mrs x0, spsr_el1\nstr w0, [sp, #0x110]\nmov x0, sp\nbl el0_sync\n"
        "to_el0:\nldp x0, x1, [sp, #0x100]\nmsr sp_el0, x0\nmsr elr_el1, x1\nldr w0, [sp, #0x110]\nmsr spsr_el1, x0\n"
        "all ldp\nldr x30, [sp, #0xf8]\nldp x0, x1, [sp, #8]\nadd sp, sp, #0x130\neret\n"

        /* run_el0(state): the state goes to the stack, and comes back from there when leave_el0 is called */
        ".global run_el0, leave_el0\nrun_el0:\n"
        "stp x29, x30, [sp, #-0x70]!\nstp x19, x20, [sp, #0x10]\nstp x21, x22, [sp, #0x20]\nstp x23, x24, [sp, #0x30]\n"
        "stp x25, x26, [sp, #0x40]\nstp x27, x28, [sp, #0x50]\nstr x0, [sp, #0x60]\n"
        "mrs x1, tpidr_el1\nmov x2, sp\nstr x2, [x1]\nsub sp, sp, #0x130\nmov x3, #0\n"
        "1: ldr x4, [x0, x3]\nstr x4, [sp, x3]\nadd x3, x3, #8\ncmp x3, #0x118\nb.ne 1b\nb to_el0\n"
        "leave_el0:\nmov sp, x0\nldr x0, [sp, #0x60]\nsub x1, sp, #0x130\nmov x3, #0\n"
        "1: ldr x4, [x1, x3]\nstr x4, [x0, x3]\nadd x3, x3, #8\ncmp x3, #0x118\nb.ne 1b\n"
        "ldp x19, x20, [sp, #0x10]\nldp x21, x22, [sp, #0x20]\nldp x23, x24, [sp, #0x30]\nldp x25, x26, [sp, #0x40]\n"
        "ldp x27, x28, [sp, #0x50]\nldp x29, x30, [sp], #0x70\nret\n"

        "from_el1:\nsub sp, sp, #0x120\nstp x0, x1, [sp, #8]\nall stp\nstr x30, [sp, #0xf8]\n"
        "mrs x0, elr_el1\nstr x0, [sp, #0x100]\nmrs x0, spsr_el1\nstr x0, [sp, #0x108]\nadd x0, sp, #8\nbl el1_sync\n"
        "ldr x0, [sp, #0x100]\nmsr elr_el1, x0\nldr x0, [sp, #0x108]\nmsr spsr_el1, x0\n"
        "all ldp\nldr x30, [sp, #0xf8]\nldp x0, x1, [sp, #8]\nadd sp, sp, #0x120\neret\n"

        ".global recovery\nrecovery:\nmov sp, x29\nldp x29, x30, [sp], #16\nret\n" /* 0xfffffe0009ed52fc */

        ".balign 4\n.global adder, byte_adder, store_loop, load_loop, ldraa_loop, programs_end\n"
        "adder:\nmov x1, #1\n1: ldaddal x1, x3, [x0]\nsubs x2, x2, #1\nb.ne 1b\nsvc #0\n"
        "byte_adder:\nmov x1, #1\n1: ldaddalb w1, w3, [x0]\nsubs x2, x2, #1\nb.ne 1b\nsvc #0\n"
        "store_loop:\nmov x6, #0x0101010101010101\n1: and x5, x2, #0xff\nmul x5, x5, x6\nstlr x5, [x0]\n"
        "subs x2, x2, #1\nb.ne 1b\nsvc #0\n"
        /* x1: the object. x7 counts wrong values */
        "ldraa_loop:\n1: ldr x5, [x0]\n.inst 0xf82024a3\ncmp x3, x6\ncinc x7, x7, ne\nsubs x2, x2, #1\nb.ne 1b\nsvc #0\n"
        "load_loop:\nmov x6, #0x0101010101010101\n1: ldar x3, [x0]\nand x5, x3, #0xff\nmul x5, x5, x6\ncmp x3, x5\n"
        "cinc x7, x7, ne\nsubs x2, x2, #1\nb.ne 1b\nsvc #0\nprograms_end:\n"
        ".bss\n.balign 16\nstacks: .space 0x10000\n.text\n");
