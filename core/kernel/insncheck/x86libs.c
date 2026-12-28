// x86libs: results of Apple's Intel system libraries under Rosetta 2, compared with an M1.
//
// Those libraries (libm, libc, Accelerate) come already translated by Apple, in aot_shared_cache.* beside the
// x86_64 shared cache, so a patched translator (rosetta_nep_patch.py) doesn't reach them. The "own" lines run
// scalar SSE code of this program, which the Pi translates itself: if only they are right, the system
// libraries' translations are at fault, not the translator or the shim.
//
// Build (macOS, any arch host):
//   clang -arch x86_64 -O1 -mno-avx -fno-builtin -mmacosx-version-min=13.3 x86libs.c -framework Accelerate -o x86libs
// x86libs > x86libs_m1.txt    on an Apple silicon Mac: writes the reference
// x86libs x86libs_m1.txt      on the Pi: names what differs, ends with X86LIBS_OK or X86LIBS_BAD
#define ACCELERATE_NEW_LAPACK
#include <Accelerate/Accelerate.h>
#include <emmintrin.h>
#include <math.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define N 8

typedef float (*f1)(float);
typedef double (*d1)(double);
typedef float (*f2)(float, float);
typedef double (*d2)(double, double);

static const double kAny[N] = {0.8339, -2.5, 0.0123, 7.25, -0.3, 31.4, 1.0, -11.7};
static const double kPos[N] = {0.8339, 2.5, 0.0123, 7.25, 1234.5, 31.4, 1.0, 1e-9};
static const double kUnit[N] = {0.8339, -0.5, 0.0123, 0.25, -0.999, 0.314, 0.75, -0.07};
static const double kAbove1[N] = {1.8339, 2.5, 1.0123, 7.25, 1234.5, 31.4, 1.0, 1.5};
static const double kSecond[N] = {2.0, 3.0, -1.5, 0.5, 2.0, -0.75, 9.0, 3.0};

static const char *g_name = "start";
static FILE *g_ref;
static unsigned g_own_bad, g_lib_bad, g_checks;

static void say(const char *s) {
    ssize_t n = write(STDOUT_FILENO, s, strlen(s));
    (void)n;
}

static void on_signal(int sig) {
    say("\nstopped in ");
    say(g_name);
    say(sig == SIGALRM ? " (no answer in 50 s)\nX86LIBS_BAD\n" : " (crash)\nX86LIBS_BAD\n");
    _exit(3);
}

// Steps between two values of a format with `bits` bits: 1 is the last digit, a huge number is a wrong result.
static uint64_t steps(uint64_t a, uint64_t b, unsigned bits) {
    uint64_t sign = 1ull << (bits - 1);
    int64_t x = a & sign ? -(int64_t)(a & (sign - 1)) : (int64_t)a;
    int64_t y = b & sign ? -(int64_t)(b & (sign - 1)) : (int64_t)b;
    return x > y ? (uint64_t)x - (uint64_t)y : (uint64_t)y - (uint64_t)x;
}

static double value(uint64_t v, unsigned bits) {
    double d;
    float f;
    uint32_t w = (uint32_t)v;
    memcpy(&d, &v, 8);
    memcpy(&f, &w, 4);
    return bits == 32 ? (double)f : d;
}

// bits: 32 float, 64 double, 0 a hash of text.
static void result(const char *group, const char *name, unsigned bits, const uint64_t *v) {
    if (!g_ref) {
        printf("%s %s", group, name);
        for (int i = 0; i < N; i++)
            printf(" %llx", (unsigned long long)v[i]);
        printf("\n");
        fflush(stdout);
        return;
    }
    char rg[16], rn[40];
    unsigned long long want[N];
    int ok = fscanf(g_ref, "%15s %39s", rg, rn) == 2 && !strcmp(rg, group) && !strcmp(rn, name);
    for (int i = 0; ok && i < N; i++)
        ok = fscanf(g_ref, "%llx", &want[i]) == 1;
    if (!ok) {
        printf("the reference file doesn't fit this program at %s %s\nX86LIBS_BAD\n", group, name);
        exit(2);
    }
    unsigned bad = 0;
    uint64_t worst = 0;
    int at = 0;
    for (int i = 0; i < N; i++) {
        if (v[i] == want[i]) continue;
        uint64_t s = bits ? steps(v[i], want[i], bits) : 1;
        bad++;
        if (s >= worst) worst = s, at = i;
    }
    g_checks++;
    if (!bad) return;
    if (!strcmp(group, "own"))
        g_own_bad++;
    else
        g_lib_bad++;
    printf("DIFF %-5s %-12s %u of %d", group, name, bad, N);
    // The raw bits too: printf is itself under test.
    if (bits)
        printf(", worst by %llu steps: %llx, M1 %llx (%.9g, M1 %.9g)", (unsigned long long)worst,
               (unsigned long long)v[at], want[at], value(v[at], bits), value(want[at], bits));
    printf("\n");
    fflush(stdout);
}

static uint64_t fbits(float f) {
    uint32_t w;
    memcpy(&w, &f, 4);
    return w;
}
static uint64_t dbits(double d) {
    uint64_t v;
    memcpy(&v, &d, 8);
    return v;
}
static uint64_t text(const char *s) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (; *s; s++)
        h = (h ^ (uint8_t)*s) * 0x100000001b3ull;
    return h;
}

static void run_f1(const char *group, const char *name, volatile f1 fn, const double *in) {
    uint64_t v[N];
    g_name = name;
    for (int i = 0; i < N; i++)
        v[i] = fbits(fn((float)in[i]));
    result(group, name, 32, v);
}
static void run_d1(const char *group, const char *name, volatile d1 fn, const double *in) {
    uint64_t v[N];
    g_name = name;
    for (int i = 0; i < N; i++)
        v[i] = dbits(fn(in[i]));
    result(group, name, 64, v);
}
static void run_f2(const char *name, volatile f2 fn, const double *in) {
    uint64_t v[N];
    g_name = name;
    for (int i = 0; i < N; i++)
        v[i] = fbits(fn((float)in[i], (float)kSecond[i]));
    result("libm", name, 32, v);
}
static void run_d2(const char *name, volatile d2 fn, const double *in) {
    uint64_t v[N];
    g_name = name;
    for (int i = 0; i < N; i++)
        v[i] = dbits(fn(in[i], kSecond[i]));
    result("libm", name, 64, v);
}

// Scalar operations that must leave the upper part of the register alone.
__attribute__((noinline)) static double own_upper(double x) {
    __m128d v = _mm_set_pd(x, 1.5), b = _mm_set_sd(x);
    __asm__ volatile("addsd %1, %0\n\tmulsd %1, %0\n\tsubsd %1, %0\n\tdivsd %1, %0" : "+x"(v) : "x"(b));
    double out[2];
    _mm_storeu_pd(out, v);
    return out[1];
}
__attribute__((noinline)) static double own_low(double x) {
    double r = 1.0;
    for (int k = 14; k > 0; k--)
        r = 1.0 + r * x / k;
    return r;
}
__attribute__((noinline)) static float own_upperf(float x) {
    __m128 v = _mm_set_ps(x, x, x, 1.5f), b = _mm_set_ss(x);
    __asm__ volatile("addss %1, %0\n\tmulss %1, %0\n\tminss %1, %0\n\tmaxss %1, %0" : "+x"(v) : "x"(b));
    float out[4];
    _mm_storeu_ps(out, v);
    return out[1] + out[2] * 2 + out[3] * 4;
}

#define BOTH(n, in) (run_d1("libm", #n, n, in), run_f1("libm", #n "f", n##f, in))
#define BOTH2(n, in) (run_d2(#n, n, in), run_f2(#n "f", n##f, in))

static void libm(void) {
    BOTH(sin, kAny), BOTH(cos, kAny), BOTH(tan, kAny);
    BOTH(asin, kUnit), BOTH(acos, kUnit), BOTH(atan, kAny);
    BOTH(sinh, kAny), BOTH(cosh, kAny), BOTH(tanh, kAny);
    BOTH(asinh, kAny), BOTH(acosh, kAbove1), BOTH(atanh, kUnit);
    BOTH(exp, kAny), BOTH(exp2, kAny), BOTH(expm1, kAny);
    BOTH(log, kPos), BOTH(log2, kPos), BOTH(log10, kPos), BOTH(log1p, kPos), BOTH(logb, kPos);
    BOTH(sqrt, kPos), BOTH(cbrt, kAny), BOTH(erf, kAny), BOTH(erfc, kAny);
    BOTH(tgamma, kPos), BOTH(lgamma, kPos);
    BOTH(floor, kAny), BOTH(ceil, kAny), BOTH(trunc, kAny), BOTH(round, kAny), BOTH(rint, kAny);
    BOTH(nearbyint, kAny), BOTH(fabs, kAny);
    BOTH2(pow, kPos), BOTH2(atan2, kAny), BOTH2(hypot, kAny), BOTH2(fmod, kAny), BOTH2(remainder, kAny);
    BOTH2(fdim, kAny), BOTH2(fmax, kAny), BOTH2(fmin, kAny), BOTH2(copysign, kAny), BOTH2(nextafter, kAny);
}

static void libc(void) {
    static const char *num[N] = {
        "0.1",     "-2.5e-7",  "3.14159265358979323846", "1e22", "123456789.123456789",
        "0x1.8p3", "4.9e-324", "1.7976931348623157e308"};
    static const char *fmt[] = {"%.17g", "%g", "%.3f", "%a", "%e"};
    uint64_t v[N];
    double (*volatile sd)(const char *, char **) = strtod;
    float (*volatile sf)(const char *, char **) = strtof;
    int (*volatile sn)(char *, size_t, const char *, ...) = snprintf;
    int (*volatile sc)(const char *, const char *, ...) = sscanf;
    g_name = "strtod";
    for (int i = 0; i < N; i++)
        v[i] = dbits(sd(num[i], NULL));
    result("libc", g_name, 64, v);
    g_name = "strtof";
    for (int i = 0; i < N; i++)
        v[i] = fbits(sf(num[i], NULL));
    result("libc", g_name, 32, v);
    g_name = "sscanf";
    for (int i = 0; i < N; i++) {
        double d = 0;
        sc(num[i], "%lf", &d);
        v[i] = dbits(d);
    }
    result("libc", g_name, 64, v);
    for (unsigned f = 0; f < sizeof fmt / sizeof *fmt; f++) {
        char name[24], out[400];
        strcpy(name, "printf");
        strcat(name, fmt[f]);
        g_name = name;
        for (int i = 0; i < N; i++) {
            sn(out, sizeof out, fmt[f], kAny[i] * 1.1);
            v[i] = text(out);
        }
        result("libc", name, 0, v);
    }
}

// A length that is no multiple of a vector, so the scalar ends of the loops run too.
enum { LEN = 23 };
static float fa[LEN], fb[LEN], fo[LEN];
static double da[LEN], db[LEN], dout[LEN];

static void put_f(const char *name) {
    uint64_t v[N];
    for (int i = 0; i < N; i++)
        v[i] = fbits(fo[LEN - 1 - i * 3]);
    result("accel", name, 32, v);
    memset(fo, 0, sizeof fo);
}
static void put_d(const char *name) {
    uint64_t v[N];
    for (int i = 0; i < N; i++)
        v[i] = dbits(dout[LEN - 1 - i * 3]);
    result("accel", name, 64, v);
    memset(dout, 0, sizeof dout);
}

#define VV(fn)                                                                                               \
    (g_name = #fn, fn(dout, da, &n), put_d(g_name), g_name = #fn "f", fn##f(fo, fa, &n), put_f(g_name))

static void accel(void) {
    const int n = LEN;
    for (int i = 0; i < LEN; i++) {
        da[i] = 0.37 + i * 0.21, db[i] = 4.1 - i * 0.17;
        fa[i] = (float)da[i], fb[i] = (float)db[i];
    }
    VV(vvsin), VV(vvcos), VV(vvexp), VV(vvlog), VV(vvsqrt), VV(vvtanh), VV(vvatan);
    g_name = "vvpowf", vvpowf(fo, fb, fa, &n), put_f(g_name);
    g_name = "vDSP_vadd", vDSP_vadd(fa, 1, fb, 1, fo, 1, LEN), put_f(g_name);
    g_name = "vDSP_vmulD", vDSP_vmulD(da, 1, db, 1, dout, 1, LEN), put_d(g_name);
    g_name = "vDSP_vdiv", vDSP_vdiv(fa, 1, fb, 1, fo, 1, LEN), put_f(g_name);
    g_name = "vDSP_vsma", vDSP_vsma(fa, 1, &fb[3], fb, 1, fo, 1, LEN), put_f(g_name);
    g_name = "vDSP_reduce";
    vDSP_dotpr(fa, 1, fb, 1, &fo[22], LEN), vDSP_sve(fa, 1, &fo[19], LEN), vDSP_maxv(fb, 1, &fo[16], LEN);
    vDSP_minv(fb, 1, &fo[13], LEN), vDSP_meanv(fa, 1, &fo[10], LEN), vDSP_rmsqv(fa, 1, &fo[7], LEN);
    vDSP_svesq(fa, 1, &fo[4], LEN), vDSP_maxmgv(fb, 1, &fo[1], LEN);
    put_f(g_name);
    g_name = "cblas_reduce";
    dout[22] = cblas_ddot(LEN, da, 1, db, 1), dout[19] = cblas_dnrm2(LEN, da, 1),
    dout[16] = cblas_dasum(LEN, db, 1);
    dout[13] = cblas_sdot(LEN, fa, 1, fb, 1), dout[10] = cblas_snrm2(LEN, fa, 1);
    put_d(g_name);
    g_name = "cblas_dgemm";
    cblas_dgemm(CblasRowMajor, CblasNoTrans, CblasNoTrans, 3, 3, 5, 1.25, da, 5, db, 3, 0, dout + 14, 3);
    put_d(g_name);
    g_name = "vDSP_fft";
    FFTSetup s = vDSP_create_fftsetup(4, kFFTRadix2);
    if (s) {
        float re[16], im[16];
        for (int i = 0; i < 16; i++)
            re[i] = fa[i], im[i] = fb[i];
        DSPSplitComplex z = {re, im};
        vDSP_fft_zip(s, &z, 1, 4, kFFTDirection_Forward);
        for (int i = 0; i < 4; i++)
            fo[22 - 6 * i] = re[i * 3], fo[19 - 6 * i] = im[i * 3 + 1];
        vDSP_destroy_fftsetup(s);
    }
    put_f(g_name);
}

int main(int argc, char **argv) {
    if (argc > 1 && !(g_ref = fopen(argv[1], "r"))) {
        perror(argv[1]);
        return 2;
    }
    signal(SIGILL, on_signal), signal(SIGSEGV, on_signal), signal(SIGBUS, on_signal),
        signal(SIGFPE, on_signal);
    signal(SIGALRM, on_signal);
    alarm(50);
    run_d1("own", "upper", own_upper, kAny);
    run_d1("own", "low", own_low, kAny);
    run_f1("own", "upperf", own_upperf, kAny);
    libm();
    libc();
    accel();
    if (!g_ref) return 0;
    printf("%u checks: %u of the system libraries differ, %u of this program's own code differ\n", g_checks,
           g_lib_bad, g_own_bad);
    puts(g_lib_bad || g_own_bad ? "X86LIBS_BAD" : "X86LIBS_OK");
    return g_lib_bad || g_own_bad;
}
