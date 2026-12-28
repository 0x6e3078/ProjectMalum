// pfcheck: x86 parity flag (PF) after floating-point compares, for Rosetta 2.
//
// Rosetta reads PF from an Apple-only NZCV bit, which a core without Apple's x86 flag mode leaves at 0, so a
// NaN compares "equal" to every number. This program prints what x86 code sees after ucomisd/comisd/ucomiss/
// comiss/fucomi through every way of reading PF (jp, jnp, setp, setnp, cmovp, lahf, pushf), and the NaN checks
// compilers and V8 build from them. The output of this binary under Rosetta on an Apple M1 is the reference
// (pfcheck_m1.txt); the "int" lines test PF after integer instructions, which the patched translator does not fix.
//
// Build (macOS, any arch host): clang -arch x86_64 -O1 -mno-avx pfcheck.c -o pfcheck
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static double dv(uint64_t bits) {
    double d;
    memcpy(&d, &bits, 8);
    return d;
}

#define CF 0x001u
#define PF 0x004u
#define AF 0x010u
#define ZF 0x040u
#define SF 0x080u
#define OF 0x800u

static void flags_line(const char *what, const char *pair, uint64_t fl) {
    printf("%-9s %-10s ZF=%u PF=%u CF=%u | OF=%u SF=%u AF=%u\n", what, pair, !!(fl & ZF), !!(fl & PF),
           !!(fl & CF), !!(fl & OF), !!(fl & SF), !!(fl & AF));
}

__attribute__((noinline)) static uint64_t f_ucomisd(double a, double b) {
    uint64_t fl;
    __asm__ volatile("ucomisd %2, %1\n\tpushfq\n\tpopq %0" : "=r"(fl) : "x"(a), "x"(b) : "cc");
    return fl;
}
__attribute__((noinline)) static uint64_t f_comisd(double a, double b) {
    uint64_t fl;
    __asm__ volatile("comisd %2, %1\n\tpushfq\n\tpopq %0" : "=r"(fl) : "x"(a), "x"(b) : "cc");
    return fl;
}
__attribute__((noinline)) static uint64_t f_ucomiss(float a, float b) {
    uint64_t fl;
    __asm__ volatile("ucomiss %2, %1\n\tpushfq\n\tpopq %0" : "=r"(fl) : "x"(a), "x"(b) : "cc");
    return fl;
}
__attribute__((noinline)) static uint64_t f_comiss(float a, float b) {
    uint64_t fl;
    __asm__ volatile("comiss %2, %1\n\tpushfq\n\tpopq %0" : "=r"(fl) : "x"(a), "x"(b) : "cc");
    return fl;
}
// x87: fucomip compares st(0) with st(1) and pops one; the second fstp pops the other.
__attribute__((noinline)) static uint64_t f_fucomi(double a, double b) {
    uint64_t fl;
    __asm__ volatile("fldl %2\n\tfldl %1\n\tfucomip %%st(1), %%st\n\tfstp %%st(0)\n\tpushfq\n\tpopq %0"
                     : "=r"(fl)
                     : "m"(a), "m"(b)
                     : "cc", "st");
    return fl;
}

// Each way of reading PF right after ucomisd, as separate instructions (no pushf in between).
__attribute__((noinline)) static unsigned r_jp(double a, double b) {
    unsigned r;
    __asm__ volatile("ucomisd %2, %1\n\tmovl $0, %0\n\tjnp 1f\n\tmovl $1, %0\n1:"
                     : "=&r"(r)
                     : "x"(a), "x"(b)
                     : "cc");
    return r;
}
__attribute__((noinline)) static unsigned r_jnp(double a, double b) {
    unsigned r;
    __asm__ volatile("ucomisd %2, %1\n\tmovl $1, %0\n\tjp 1f\n\tmovl $0, %0\n1:"
                     : "=&r"(r)
                     : "x"(a), "x"(b)
                     : "cc");
    return r;
}
__attribute__((noinline)) static unsigned r_setp(double a, double b) {
    uint8_t r;
    __asm__ volatile("ucomisd %2, %1\n\tsetp %0" : "=r"(r) : "x"(a), "x"(b) : "cc");
    return r;
}
__attribute__((noinline)) static unsigned r_setnp(double a, double b) {
    uint8_t r;
    __asm__ volatile("ucomisd %2, %1\n\tsetnp %0" : "=r"(r) : "x"(a), "x"(b) : "cc");
    return r;
}
__attribute__((noinline)) static unsigned r_cmovp(double a, double b) {
    unsigned r = 0, one = 1;
    __asm__ volatile("ucomisd %2, %1\n\tcmovpl %3, %0" : "+r"(r) : "x"(a), "x"(b), "r"(one) : "cc");
    return r;
}
__attribute__((noinline)) static unsigned r_lahf(double a, double b) {
    uint64_t ax = 0;
    __asm__ volatile("ucomisd %2, %1\n\tlahf" : "+a"(ax) : "x"(a), "x"(b) : "cc");
    return (unsigned)(ax >> 8) & 0xd5u; // SF ZF AF PF CF
}

// V8's ChangeFloat64ToTagged: a double that survives cvttsd2si/cvtsi2sd and compares equal (ZF=1, PF=0) is a
// small integer, anything else (NaN included) stays a heap number. Returns 1 for "small integer".
__attribute__((noinline)) static unsigned v8_is_smi(double x) {
    unsigned r;
    __asm__ volatile("cvttsd2si %1, %%eax\n\tcvtsi2sd %%eax, %%xmm7\n\tmovl $0, %0\n\tucomisd %%xmm7, %1\n\t"
                     "jne 1f\n\tjp 1f\n\tmovl $1, %0\n1:"
                     : "=&r"(r)
                     : "x"(x)
                     : "cc", "rax", "xmm7");
    return r;
}

// PF after integer instructions (parity of the low result byte).
__attribute__((noinline)) static unsigned int_test_setp(uint32_t v) {
    uint8_t r;
    __asm__ volatile("testl %1, %1\n\tsetp %0" : "=r"(r) : "r"(v) : "cc");
    return r;
}
__attribute__((noinline)) static unsigned int_add_setp(uint32_t a, uint32_t b) {
    uint8_t r;
    __asm__ volatile("addl %2, %1\n\tsetp %0" : "=r"(r), "+r"(a) : "r"(b) : "cc");
    return r;
}

int main(void) {
    static const struct {
        const char *name;
        uint64_t a, b;
    } pairs[] = {
        {"1,2", 0x3ff0000000000000ULL, 0x4000000000000000ULL},
        {"2,1", 0x4000000000000000ULL, 0x3ff0000000000000ULL},
        {"1,1", 0x3ff0000000000000ULL, 0x3ff0000000000000ULL},
        {"0,-0", 0, 0x8000000000000000ULL},
        {"nan,1", 0x7ff8000000000000ULL, 0x3ff0000000000000ULL},
        {"1,nan", 0x3ff0000000000000ULL, 0x7ff8000000000000ULL},
        {"nan,nan", 0x7ff8000000000000ULL, 0x7ff8000000000000ULL},
        {"snan,1", 0x7ff0000000000001ULL, 0x3ff0000000000000ULL},
        {"inf,nan", 0x7ff0000000000000ULL, 0xfff8000000000000ULL},
    };
    const int n = (int)(sizeof pairs / sizeof pairs[0]);
    for (int i = 0; i < n; i++) {
        const double a = dv(pairs[i].a), b = dv(pairs[i].b);
        flags_line("ucomisd", pairs[i].name, f_ucomisd(a, b));
        flags_line("comisd", pairs[i].name, f_comisd(a, b));
        flags_line("ucomiss", pairs[i].name, f_ucomiss((float)a, (float)b));
        flags_line("comiss", pairs[i].name, f_comiss((float)a, (float)b));
        flags_line("fucomip", pairs[i].name, f_fucomi(a, b));
    }
    for (int i = 0; i < n; i++) {
        const double a = dv(pairs[i].a), b = dv(pairs[i].b);
        printf("readers   %-10s jp=%u jnp=%u setp=%u setnp=%u cmovp=%u lahf=%02x\n", pairs[i].name,
               r_jp(a, b), r_jnp(a, b), r_setp(a, b), r_setnp(a, b), r_cmovp(a, b), r_lahf(a, b));
    }
    static const uint64_t xs[] = {0x4045000000000000ULL, 0xc1e0000000000000ULL, 0x7ff8000000000000ULL,
                                  0x3fe0000000000000ULL, 0x8000000000000000ULL};
    for (int i = 0; i < 5; i++) {
        volatile double x = dv(xs[i]);
        printf("v8 smi    %016llx %u   isnan=%d trunc=%g\n", (unsigned long long)xs[i], v8_is_smi(x),
               isnan(x) ? 1 : 0, trunc(x));
    }
    static const uint32_t ints[] = {0, 1, 3, 0x80, 0xff, 0x100};
    for (int i = 0; i < 6; i++)
        printf("int       test %03x setp=%u   add %03x+1 setp=%u\n", ints[i], int_test_setp(ints[i]), ints[i],
               int_add_setp(ints[i], 1));
    return 0;
}
