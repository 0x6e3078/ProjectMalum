// sselanes: x86 SSE scalar-lane and NaN/zero-semantics test for Rosetta 2.
//
// x86 scalar SSE instructions (addsd, minss, cvtsd2ss, ...) write only the low element of the destination
// and keep the rest of the XMM register. AArch64 scalar FP instructions zero bits above the element unless
// the core merges them (FEAT_AFP FPCR.NEP, or Apple's equivalent mode). min/max, NaN selection and the
// invalid flag also differ between x86 and plain Arm unless FPCR.AH (or Apple's equivalent) is set.
//
// Every line is "<name> <bits 127..64> <bits 63..0> [mxcsr=<flags>]" for the result register. The output of
// this binary under Rosetta on an Apple M1 is the reference; any line that differs on another machine is a
// translation that computes something an Intel CPU would not.
//
// Build (macOS, any arch host): clang -arch x86_64 -O1 -mno-avx sselanes.c -o sselanes
// Run: ./sselanes                (all tests)
//      ROSETTA_ADVERTISE_AVX=1 ./sselanes   (adds the VEX three-operand forms)
//      ./sselanes -d PREFIX       (also writes this process's mapped .aot translation to PREFIX.<n>.<addr>.bin)
#include <cpuid.h>
#include <inttypes.h>
#include <libproc.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <unistd.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <emmintrin.h>

typedef struct {
    uint64_t lo, hi;
} u128;

static __m128i mk(u128 v) {
    return _mm_set_epi64x((long long)v.hi, (long long)v.lo);
}

static void put(const char *name, __m128i r) {
    u128 o;
    memcpy(&o, &r, sizeof o);
    printf("%-26s %016" PRIx64 " %016" PRIx64 "\n", name, o.hi, o.lo);
}

static void put_fl(const char *name, __m128i r, unsigned mx) {
    u128 o;
    memcpy(&o, &r, sizeof o);
    printf("%-26s %016" PRIx64 " %016" PRIx64 " mxcsr=%02x\n", name, o.hi, o.lo, mx & 0x3fu);
}

/* Destination keeps a recognisable pattern above the low element; sources carry a different pattern so a
 * result whose upper half came from the wrong operand is visible too. */
#define HI_D 0x99aabbcc55667788ull
#define HI_S 0x1122334455667788ull
#define D_D(lo) ((u128){(lo), HI_D})
#define S_D(lo) ((u128){(lo), HI_S})
#define D_F(lo32) ((u128){0x13579bdf00000000ull | (uint32_t)(lo32), HI_D})
#define S_F(lo32) ((u128){0x2468ace000000000ull | (uint32_t)(lo32), HI_S})

#define F64_2_5 0x4004000000000000ull
#define F64_9 0x4022000000000000ull
#define F64_1 0x3ff0000000000000ull
#define F64_M1 0xbff0000000000000ull
#define F64_1_5 0x3ff8000000000000ull
#define F64_2_7 0x400599999999999aull
#define F64_INF 0x7ff0000000000000ull
#define F64_QNAN_A 0x7ff8000000000aaaull
#define F64_SNAN_B 0x7ff0000000000bbbull
#define F64_PZ 0x0000000000000000ull
#define F64_NZ 0x8000000000000000ull
#define F64_DENORM 0x0000000000000123ull
#define F32_2_5 0x40200000u
#define F32_9 0x41100000u
#define F32_1 0x3f800000u
#define F32_M1 0xbf800000u
#define F32_2_7 0x402ccccdu
#define F32_QNAN_A 0x7fc00aaau
#define F32_SNAN_B 0x7f800bbbu
#define F32_PZ 0x00000000u
#define F32_NZ 0x80000000u

static inline void mx_clear(void) {
    unsigned v = 0x1f80;
    __asm__ volatile("ldmxcsr %0" ::"m"(v));
}
static inline unsigned mx_get(void) {
    unsigned v;
    __asm__ volatile("stmxcsr %0" : "=m"(v));
    return v;
}

/* insn %src, %dst  (register source) */
#define RR(name, insn, D, S)                                                                                 \
    do {                                                                                                     \
        __m128i d_ = mk(D), s_ = mk(S);                                                                      \
        __asm__ volatile(insn " %1, %0" : "+x"(d_) : "x"(s_));                                               \
        put(name, d_);                                                                                       \
    } while (0)
/* same, and report MXCSR exception flags raised by the instruction */
#define RRF(name, insn, D, S)                                                                                \
    do {                                                                                                     \
        __m128i d_ = mk(D), s_ = mk(S);                                                                      \
        mx_clear();                                                                                          \
        __asm__ volatile(insn " %1, %0" : "+x"(d_) : "x"(s_));                                               \
        unsigned m_ = mx_get();                                                                              \
        put_fl(name, d_, m_);                                                                                \
    } while (0)
/* insn mem, %dst */
#define RM(name, insn, D, S)                                                                                 \
    do {                                                                                                     \
        __m128i d_ = mk(D);                                                                                  \
        u128 m_ = S;                                                                                         \
        __asm__ volatile(insn " %1, %0" : "+x"(d_) : "m"(m_));                                               \
        put(name, d_);                                                                                       \
    } while (0)
/* insn $imm, %src, %dst */
#define RRI(name, insn, imm, D, S)                                                                           \
    do {                                                                                                     \
        __m128i d_ = mk(D), s_ = mk(S);                                                                      \
        __asm__ volatile(insn " $" #imm ", %1, %0" : "+x"(d_) : "x"(s_));                                    \
        put(name, d_);                                                                                       \
    } while (0)
/* insn %gpr, %dst */
#define GR(name, insn, D, G, T)                                                                              \
    do {                                                                                                     \
        __m128i d_ = mk(D);                                                                                  \
        T g_ = (G);                                                                                          \
        __asm__ volatile(insn " %1, %0" : "+x"(d_) : "r"(g_));                                               \
        put(name, d_);                                                                                       \
    } while (0)
/* insn $imm, %gpr, %dst */
#define GRI(name, insn, imm, D, G, T)                                                                        \
    do {                                                                                                     \
        __m128i d_ = mk(D);                                                                                  \
        T g_ = (G);                                                                                          \
        __asm__ volatile(insn " $" #imm ", %1, %0" : "+x"(d_) : "r"(g_));                                    \
        put(name, d_);                                                                                       \
    } while (0)

static void scalar_double(void) {
    RR("addsd", "addsd", D_D(F64_2_5), S_D(F64_9));
    RR("subsd", "subsd", D_D(F64_2_5), S_D(F64_9));
    RR("mulsd", "mulsd", D_D(F64_2_5), S_D(F64_9));
    RR("divsd", "divsd", D_D(F64_2_5), S_D(F64_9));
    RR("minsd", "minsd", D_D(F64_2_5), S_D(F64_9));
    RR("maxsd", "maxsd", D_D(F64_2_5), S_D(F64_9));
    RR("sqrtsd", "sqrtsd", D_D(F64_2_5), S_D(F64_9));
    RM("addsd mem", "addsd", D_D(F64_2_5), S_D(F64_9));
    RM("mulsd mem", "mulsd", D_D(F64_2_5), S_D(F64_9));
    RM("minsd mem", "minsd", D_D(F64_2_5), S_D(F64_9));
    RM("sqrtsd mem", "sqrtsd", D_D(F64_2_5), S_D(F64_9));
    RR("addsd same reg", "addsd", D_D(F64_2_5), D_D(F64_2_5));
    RRI("roundsd floor", "roundsd", 1, D_D(F64_2_5), S_D(F64_2_7));
    RRI("roundsd ceil", "roundsd", 2, D_D(F64_2_5), S_D(F64_2_7));
    RRI("roundsd trunc", "roundsd", 3, D_D(F64_2_5), S_D(F64_2_7));
    RRI("roundsd nearest", "roundsd", 0, D_D(F64_2_5), S_D(F64_2_7));
    RRI("roundsd mxcsr", "roundsd", 4, D_D(F64_2_5), S_D(F64_2_7));
    for (int i = 0; i < 8; i++) {
        char n[32];
        __m128i d_ = mk(D_D(F64_2_5)), s_ = mk(S_D(F64_9));
        switch (i) {
        case 0:
            __asm__ volatile("cmpsd $0, %1, %0" : "+x"(d_) : "x"(s_));
            break;
        case 1:
            __asm__ volatile("cmpsd $1, %1, %0" : "+x"(d_) : "x"(s_));
            break;
        case 2:
            __asm__ volatile("cmpsd $2, %1, %0" : "+x"(d_) : "x"(s_));
            break;
        case 3:
            __asm__ volatile("cmpsd $3, %1, %0" : "+x"(d_) : "x"(s_));
            break;
        case 4:
            __asm__ volatile("cmpsd $4, %1, %0" : "+x"(d_) : "x"(s_));
            break;
        case 5:
            __asm__ volatile("cmpsd $5, %1, %0" : "+x"(d_) : "x"(s_));
            break;
        case 6:
            __asm__ volatile("cmpsd $6, %1, %0" : "+x"(d_) : "x"(s_));
            break;
        default:
            __asm__ volatile("cmpsd $7, %1, %0" : "+x"(d_) : "x"(s_));
            break;
        }
        snprintf(n, sizeof n, "cmpsd %d", i);
        put(n, d_);
    }
}

static void scalar_single(void) {
    RR("addss", "addss", D_F(F32_2_5), S_F(F32_9));
    RR("subss", "subss", D_F(F32_2_5), S_F(F32_9));
    RR("mulss", "mulss", D_F(F32_2_5), S_F(F32_9));
    RR("divss", "divss", D_F(F32_2_5), S_F(F32_9));
    RR("minss", "minss", D_F(F32_2_5), S_F(F32_9));
    RR("maxss", "maxss", D_F(F32_2_5), S_F(F32_9));
    RR("sqrtss", "sqrtss", D_F(F32_2_5), S_F(F32_9));
    RR("rcpss", "rcpss", D_F(F32_2_5), S_F(F32_9));
    RR("rsqrtss", "rsqrtss", D_F(F32_2_5), S_F(F32_9));
    RM("addss mem", "addss", D_F(F32_2_5), S_F(F32_9));
    RM("sqrtss mem", "sqrtss", D_F(F32_2_5), S_F(F32_9));
    RRI("roundss floor", "roundss", 1, D_F(F32_2_5), S_F(F32_2_7));
    RRI("roundss trunc", "roundss", 3, D_F(F32_2_5), S_F(F32_2_7));
    RRI("cmpss 1 (lt)", "cmpss", 1, D_F(F32_2_5), S_F(F32_9));
    RRI("cmpss 3 (unord)", "cmpss", 3, D_F(F32_2_5), S_F(F32_9));
}

static void conversions(void) {
    GR("cvtsi2sd r64", "cvtsi2sdq", D_D(F64_2_5), -7, int64_t);
    GR("cvtsi2sd r32", "cvtsi2sdl", D_D(F64_2_5), -7, int32_t);
    GR("cvtsi2ss r64", "cvtsi2ssq", D_F(F32_2_5), -7, int64_t);
    GR("cvtsi2ss r32", "cvtsi2ssl", D_F(F32_2_5), -7, int32_t);
    RR("cvtss2sd", "cvtss2sd", D_D(F64_2_5), S_F(F32_9));
    RR("cvtsd2ss", "cvtsd2ss", D_F(F32_2_5), S_D(F64_9));
    RM("cvtss2sd mem", "cvtss2sd", D_D(F64_2_5), S_F(F32_9));
    RM("cvtsd2ss mem", "cvtsd2ss", D_F(F32_2_5), S_D(F64_9));
    RM("cvtsi2sd m64", "cvtsi2sdq", D_D(F64_2_5), ((u128){(uint64_t)-7, 0}));
}

static void moves(void) {
    RR("movsd reg", "movsd", D_D(F64_2_5), S_D(F64_9));
    RR("movss reg", "movss", D_F(F32_2_5), S_F(F32_9));
    RM("movsd load", "movsd", D_D(F64_2_5), S_D(F64_9));
    RM("movss load", "movss", D_F(F32_2_5), S_F(F32_9));
    RM("movlpd load", "movlpd", D_D(F64_2_5), S_D(F64_9));
    RM("movhpd load", "movhpd", D_D(F64_2_5), S_D(F64_9));
    RM("movlps load", "movlps", D_F(F32_2_5), S_F(F32_9));
    RM("movhps load", "movhps", D_F(F32_2_5), S_F(F32_9));
    RR("movq xmm,xmm", "movq", D_D(F64_2_5), S_D(F64_9));
    GR("movq r64->xmm", "movq", D_D(F64_2_5), 0x0123456789abcdefll, int64_t);
    GR("movd r32->xmm", "movd", D_D(F64_2_5), 0x01234567, int32_t);
    GRI("pinsrw 0", "pinsrw", 0, D_D(F64_2_5), 0xbeef, int32_t);
    GRI("pinsrd 0", "pinsrd", 0, D_D(F64_2_5), 0x0badf00d, int32_t);
    GRI("pinsrq 0", "pinsrq", 0, D_D(F64_2_5), 0x0123456789abcdefll, int64_t);
    GRI("pinsrb 0", "pinsrb", 0, D_D(F64_2_5), 0xab, int32_t);
    RRI("insertps 0x00", "insertps", 0x00, D_F(F32_2_5), S_F(F32_9));
    RRI("insertps 0x30", "insertps", 0x30, D_F(F32_2_5), S_F(F32_9));
}

/* min/max: x86 returns the second (source) operand when either input is NaN or both are zero, and raises
 * invalid for any NaN. Plain Arm FMIN/FMAX return NaN and order -0 < +0. */
static void minmax_nan(void) {
    RRF("minsd qnan,1", "minsd", D_D(F64_QNAN_A), S_D(F64_1));
    RRF("minsd 1,qnan", "minsd", D_D(F64_1), S_D(F64_QNAN_A));
    RRF("minsd +0,-0", "minsd", D_D(F64_PZ), S_D(F64_NZ));
    RRF("minsd -0,+0", "minsd", D_D(F64_NZ), S_D(F64_PZ));
    RRF("maxsd qnan,1", "maxsd", D_D(F64_QNAN_A), S_D(F64_1));
    RRF("maxsd 1,qnan", "maxsd", D_D(F64_1), S_D(F64_QNAN_A));
    RRF("maxsd +0,-0", "maxsd", D_D(F64_PZ), S_D(F64_NZ));
    RRF("maxsd -0,+0", "maxsd", D_D(F64_NZ), S_D(F64_PZ));
    RRF("minsd 1,snan", "minsd", D_D(F64_1), S_D(F64_SNAN_B));
    RRF("maxsd snan,1", "maxsd", D_D(F64_SNAN_B), S_D(F64_1));
    RRF("minss qnan,1", "minss", D_F(F32_QNAN_A), S_F(F32_1));
    RRF("maxss +0,-0", "maxss", D_F(F32_PZ), S_F(F32_NZ));
    RRF("minpd nan lanes", "minpd", ((u128){F64_QNAN_A, F64_1}), ((u128){F64_1, F64_QNAN_A}));
    RRF("maxpd zero lanes", "maxpd", ((u128){F64_PZ, F64_NZ}), ((u128){F64_NZ, F64_PZ}));
    RRF("minps nan lanes", "minps", ((u128){0x3f800000ull << 32 | F32_QNAN_A, 0}),
        ((u128){(uint64_t)F32_QNAN_A << 32 | F32_1, 0}));
    RRF("maxps zero lanes", "maxps", ((u128){(uint64_t)F32_NZ << 32 | F32_PZ, 0}),
        ((u128){(uint64_t)F32_PZ << 32 | F32_NZ, 0}));
}

/* NaN results: which input NaN propagates, and the default NaN (x86: negative quiet NaN). */
static void nan_results(void) {
    RRF("addsd qnanA,snanB", "addsd", D_D(F64_QNAN_A), S_D(F64_SNAN_B));
    RRF("addsd snanB,qnanA", "addsd", D_D(F64_SNAN_B), S_D(F64_QNAN_A));
    RRF("addsd 1,snanB", "addsd", D_D(F64_1), S_D(F64_SNAN_B));
    RRF("mulsd 0,inf", "mulsd", D_D(F64_PZ), S_D(F64_INF));
    RRF("subsd inf,inf", "subsd", D_D(F64_INF), S_D(F64_INF));
    RRF("sqrtsd -1", "sqrtsd", D_D(F64_2_5), S_D(F64_M1));
    RRF("sqrtss -1", "sqrtss", D_F(F32_2_5), S_F(F32_M1));
    RRF("addps qnanA,snanB", "addps", ((u128){(uint64_t)F32_QNAN_A << 32 | F32_QNAN_A, 0}),
        ((u128){(uint64_t)F32_SNAN_B << 32 | F32_SNAN_B, 0}));
    RRF("mulpd 0,inf", "mulpd", ((u128){F64_PZ, F64_PZ}), ((u128){F64_INF, F64_INF}));
    RRF("cvtsd2ss snan", "cvtsd2ss", D_F(F32_2_5), S_D(F64_SNAN_B));
    RRF("cvtss2sd snan", "cvtss2sd", D_D(F64_2_5), S_F(F32_SNAN_B));
    {
        int64_t r;
        __m128d n = _mm_castsi128_pd(mk(S_D(F64_QNAN_A)));
        __asm__ volatile("cvttsd2si %1, %0" : "=r"(r) : "x"(n));
        printf("%-26s %016" PRIx64 "\n", "cvttsd2si nan", (uint64_t)r);
    }
}

/* MXCSR.DAZ (denormal inputs are zero) and FTZ (flush denormal results to zero). */
static void denormals(void) {
    __m128i d_ = mk(D_D(F64_DENORM)), s_ = mk(S_D(F64_1));
    unsigned on = 0x1f80 | 0x8040, off = 0x1f80;
    __asm__ volatile("ldmxcsr %2\n\tmulsd %1, %0\n\tldmxcsr %3" : "+x"(d_) : "x"(s_), "m"(on), "m"(off));
    put("mulsd denorm DAZ+FTZ", d_);
}

__attribute__((target("avx"))) static void avx_forms(void) {
    __m128i a = mk(D_D(F64_2_5)), b = mk(S_D(F64_9)), r;
    __asm__ volatile("vaddsd %2, %1, %0" : "=x"(r) : "x"(a), "x"(b));
    put("vaddsd", r);
    __asm__ volatile("vminsd %2, %1, %0" : "=x"(r) : "x"(a), "x"(b));
    put("vminsd", r);
    __asm__ volatile("vsqrtsd %2, %1, %0" : "=x"(r) : "x"(a), "x"(b));
    put("vsqrtsd", r);
    __asm__ volatile("vcvtsd2ss %2, %1, %0" : "=x"(r) : "x"(mk(D_F(F32_2_5))), "x"(b));
    put("vcvtsd2ss", r);
    __asm__ volatile("vmovsd %2, %1, %0" : "=x"(r) : "x"(a), "x"(b));
    put("vmovsd reg", r);
    __m128i fa = mk(D_F(F32_2_5)), fb = mk(S_F(F32_9));
    __asm__ volatile("vaddss %2, %1, %0" : "=x"(r) : "x"(fa), "x"(fb));
    put("vaddss", r);
    __asm__ volatile("vrcpss %2, %1, %0" : "=x"(r) : "x"(fa), "x"(fb));
    put("vrcpss", r);
}

__attribute__((target("avx,fma"))) static void fma_forms(void) {
    __m128i a = mk(D_D(F64_2_5)), b = mk(S_D(F64_9)), c = mk(S_D(F64_1_5));
    __asm__ volatile("vfmadd231sd %2, %1, %0" : "+x"(a) : "x"(b), "x"(c));
    put("vfmadd231sd", a);
    a = mk(D_D(F64_2_5));
    __asm__ volatile("vfmadd213sd %2, %1, %0" : "+x"(a) : "x"(b), "x"(c));
    put("vfmadd213sd", a);
    __m128i fa = mk(D_F(F32_2_5)), fb = mk(S_F(F32_9)), fc = mk(S_F(F32_1));
    __asm__ volatile("vfnmadd231ss %2, %1, %0" : "+x"(fa) : "x"(fb), "x"(fc));
    put("vfnmadd231ss", fa);
}

static int have_fma(void) {
    unsigned a, b, c, d;
    return __get_cpuid(1, &a, &b, &c, &d) && (c & bit_FMA);
}

static int have_avx(void) {
    unsigned a, b, c, d;
    if (!__get_cpuid(1, &a, &b, &c, &d)) return 0;
    if (!(c & bit_AVX) || !(c & bit_OSXSAVE)) return 0;
    unsigned lo, hi;
    __asm__ volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
    return (lo & 6u) == 6u;
}

/* Writes every readable mapping backed by this binary's .aot file (Rosetta's ahead-of-time translation). */
static void dump_aot(const char *prefix) {
    mach_vm_address_t addr = 0;
    int n = 0;
    for (;;) {
        mach_vm_size_t size = 0;
        vm_region_basic_info_data_64_t info;
        mach_msg_type_number_t cnt = VM_REGION_BASIC_INFO_COUNT_64;
        mach_port_t obj;
        if (mach_vm_region(mach_task_self(), &addr, &size, VM_REGION_BASIC_INFO_64, (vm_region_info_t)&info,
                           &cnt, &obj) != KERN_SUCCESS)
            break;
        char path[PROC_PIDPATHINFO_MAXSIZE] = {0};
        proc_regionfilename(getpid(), addr, path, sizeof path);
        size_t len = strlen(path);
        if (len > 4 && strcmp(path + len - 4, ".aot") == 0 && strstr(path, "sselanes") &&
            (info.protection & VM_PROT_READ)) {
            char out[512];
            snprintf(out, sizeof out, "%s.%d.%llx.bin", prefix, n++, (unsigned long long)addr);
            FILE *f = fopen(out, "wb");
            if (f) {
                fwrite((const void *)(uintptr_t)addr, 1, (size_t)size, f);
                fclose(f);
                fprintf(stderr, "# wrote %s (%s, prot %d)\n", out, path, info.protection);
            }
        }
        addr += size;
    }
}

int main(int argc, char **argv) {
    printf("# sselanes v1: name bits[127:64] bits[63:0] [mxcsr exception flags]\n");
    scalar_double();
    scalar_single();
    conversions();
    moves();
    minmax_nan();
    nan_results();
    denormals();
    if (have_avx()) {
        avx_forms();
        if (have_fma()) fma_forms();
    } else
        printf("# AVX not advertised: VEX forms skipped (run with ROSETTA_ADVERTISE_AVX=1)\n");
    if (argc == 3 && strcmp(argv[1], "-d") == 0) dump_aot(argv[2]);
    return 0;
}
