/* Every LDRAA and LDRAB against its plain load, by decoding both. */
#include "el0_translate.h"
#include <stdio.h>

static int decode(uint32_t w, int *back, int *offset, unsigned *rn, unsigned *rt) {
    *rn = w >> 5 & 31, *rt = w & 31, *back = 0;
    if ((w & 0xffc00000u) == 0xf9400000u) return *offset = (int)(w >> 10 & 0xfff) * 8, 1; /* LDR, unsigned offset */
    if ((w & 0xffe00000u) != 0xf8400000u) return 0;
    *offset = (int)(w >> 12 & 0x1ff) - (int)(w >> 12 & 0x100) * 2;
    if ((w & 0xc00u) == 0xc00u) return *back = 1;
    return (w & 0xc00u) == 0; /* LDUR */
}

int main(void) {
    unsigned replaced = 0, kept = 0;
    for (uint32_t m = 0; m < 2; m++)
        for (int imm = -512; imm < 512; imm++)
            for (uint32_t back = 0; back < 2; back++)
                for (uint32_t rn = 0; rn < 32; rn++)
                    for (uint32_t rt = 0; rt < 32; rt++) {
                        const uint32_t s = ((uint32_t)imm >> 9 & 1) << 22, i9 = ((uint32_t)imm & 0x1ff) << 12;
                        const uint32_t w = 0xf8200400u | m << 23 | s | i9 | back << 11 | rn << 5 | rt;
                        uint32_t out = 0;
                        if (!ldraa_plain(w, &out)) {
                            const int fits = back ? imm * 8 >= -256 && imm * 8 <= 255 : imm * 8 >= -256;
                            if (fits && !(back && rn == rt && rn != 31)) return printf("%08x has a plain load\n", w), 1;
                            kept++;
                            continue;
                        }
                        int b, o;
                        unsigned n, t;
                        if (!decode(out, &b, &o, &n, &t) || b != (int)back || o != imm * 8 || n != rn || t != rt)
                            return printf("%08x became %08x\n", w, out), 1;
                        replaced++;
                    }
    /* and nothing else: plain loads, the atomics that share the first bits, other pointer authentication */
    const uint32_t others[] = {0xf9400000u, 0xf8400c00u, 0xf8600800u, 0xf8200000u, 0xf8208000u, 0xd65f0fffu, 0xdac11800u};
    for (unsigned i = 0; i < sizeof others / sizeof *others; i++) {
        uint32_t out;
        if (ldraa_plain(others[i], &out)) return printf("%08x is no LDRAA\n", others[i]), 1;
    }
    printf("%u replaced, %u kept\n", replaced, kept);
    return 0;
}
