/* SPDX-License-Identifier: MIT
 *
 * core/kext/frint_site.h against the processor's own FRINT32Z, on one that has it (qemu-aarch64 -cpu max): the same way at
 * the branch, the same integer and flags for it, for values around every border. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>

#include "frint_site.h"

/* Da = d2, Ds = d3 or d31, Wn = w5. Returns x0 = Wn, x1 = whether the branch was taken. */
static void put(uint32_t *p, uint32_t convert, uint32_t s) {
    unsigned i = 0;
    p[i++] = 0x1e604002u;                     /* fmov d2, d0 */
    p[i++] = convert | 2u << 5 | 5u;          /* fcvtzs or fcvtns w5, d2 */
    p[i++] = 0x1e684000u | 2u << 5 | s;       /* frint32z Ds, d2 */
    p[i++] = 0x1e602000u | s << 16 | 2u << 5; /* fcmp d2, Ds */
    p[i++] = 0x54000081u;                     /* b.ne taken */
    p[i++] = 0x2a0503e0u;                     /* mov w0, w5 */
    p[i++] = 0xd2800001u;                     /* mov x1, #0 */
    p[i++] = 0xd65f03c0u;                     /* ret */
    p[i++] = 0x2a0503e0u;                     /* taken: mov w0, w5 */
    p[i++] = 0xd2800021u;                     /* mov x1, #1 */
    p[i++] = 0xd65f03c0u;                     /* ret */
}

static uint64_t call(const uint32_t *code, double value, uint64_t *taken) {
    register uint64_t x0 __asm__("x0"), x1 __asm__("x1");
    register double d0 __asm__("d0") = value;
    __asm__ volatile("blr %2"
                     : "=r"(x0), "=r"(x1)
                     : "r"(code), "w"(d0)
                     : "x5", "x30", "d2", "d3", "d31", "cc", "memory");
    *taken = x1;
    return x0;
}

int main(void) {
    static const double values[] = {0.0,
                                    0x1p-1074,
                                    0.25,
                                    0.5,
                                    0.75,
                                    1.0,
                                    1.5,
                                    2.5,
                                    7.0,
                                    0x1p30,
                                    0x1p31 - 1.0,
                                    0x1p31 - 0.5,
                                    0x1p31,
                                    0x1p31 + 0.5,
                                    0x1p31 + 1.0,
                                    0x1p31 + 1.5,
                                    0x1p32,
                                    0x1p52,
                                    0x1p53,
                                    0x1p63,
                                    0x1p64,
                                    1e300,
                                    __builtin_inf(),
                                    __builtin_nan("")};
    uint32_t *page = mmap(0, 16384, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    unsigned long cases = 0;
    unsigned bad = 0;
    if (page == MAP_FAILED) return 2;
    for (unsigned kind = 0; kind < 4u; ++kind) {
        const uint32_t convert = kind & 1u ? 0x1e600000u : 0x1e780000u;
        uint32_t *own = page, *site = page + 64;
        put(own, convert, kind & 2u ? 31u : 3u);
        put(site, convert, kind & 2u ? 31u : 3u);
        const uint32_t instead = frint_site(site + 2);
        if (instead == 0u) return printf("FAIL not recognised\n"), 1;
        site[2] = instead;
        /* another instruction, register or condition in any of the four places */
        for (unsigned word = 1; word < 5u; ++word)
            for (unsigned bit = 0; bit < 32u; ++bit) {
                own[word] ^= 1u << bit;
                /* the register of the integer and the distance of the branch may be any */
                const int same = (word == 1u && bit < 5u) || (word == 4u && bit >= 5u && bit < 24u);
                if ((frint_site(own + 2) != 0u) != same) ++bad, printf("FAIL word %u bit %u\n", word, bit);
                own[word] ^= 1u << bit;
            }
        /* an integer that nobody keeps (WZR): SCVTF would make 0 of it */
        own[1] |= 31u;
        if (frint_site(own + 2) != 0u) ++bad, printf("FAIL WZR\n");
        own[1] = convert | 2u << 5 | 5u;
        __builtin___clear_cache((char *)page, (char *)(page + 4096));
        for (unsigned i = 0; i < 2u * sizeof(values) / sizeof(*values) + 100000u; ++i) {
            double v;
            if (i < 2u * sizeof(values) / sizeof(*values)) {
                v = i & 1u ? -values[i / 2u] : values[i / 2u];
            } else { /* any fraction with exponents from 2^-3 to 2^92, and integers */
                const uint64_t r = (i + 1u) * 0x9e3779b97f4a7c15ull;
                const uint64_t bits = (r & 0x800fffffffffffffull) | (1020ull + i % 96u) << 52;
                memcpy(&v, &bits, 8);
                if (i % 3u == 0u) v = (double)(int64_t)(r >> (i % 40u + 20u)) - 0x1p31;
            }
            uint64_t taken_own, taken_site;
            const uint64_t a = call(own, v, &taken_own), b = call(site, v, &taken_site);
            ++cases;
            if (a != b || taken_own != taken_site)
                ++bad, printf("FAIL kind %u of %a: %llx %llu, wanted %llx %llu\n", kind, v,
                              (unsigned long long)b, (unsigned long long)taken_site, (unsigned long long)a,
                              (unsigned long long)taken_own);
            if (bad > 8u) return 1;
        }
    }
    printf("%lu cases, %u bad\n", cases, bad);
    if (!bad) puts("PASS");
    return bad != 0;
}
