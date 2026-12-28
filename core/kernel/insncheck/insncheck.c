// insncheck: run each stub from stubs.s on random register and memory contents and record the outcome.
//
// Build one binary, run it on real Apple hardware and on the system under test, then diff the two
// result files with compare.py. The random sequence is fixed, so both runs see the same inputs.
//
// Usage: insncheck OUT [CASES]   (CASES per stub, default 200)
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

// Layout is shared with run.s and compare.py.
struct record {
    uint64_t x[16];
    uint64_t nzcv;
    uint64_t fpsr;
    uint64_t memory_hash;
    uint64_t signal;
    uint64_t v[32][2];
};
_Static_assert(sizeof(struct record) == 84 * 8, "record layout is shared with run.s and compare.py");

enum {
    STUB_WORDS = 3,
    BUFFER_BYTES = 16384,
    // Loads and stores reach at most 1 KiB either side of the middle of the buffer.
    LIVE_START = 3200,
    LIVE_END = 13120,
};

// The buffer must sit at the same address on both machines, since its address is in x12-x15 and
// several instructions copy or store a base register.
#define BUFFER_ADDRESS ((void *)0x200000000000ull)

extern const uint32_t stubs[];
extern const uint32_t count;
void insncheck_run(struct record *r, const void *stub);

static sigjmp_buf fault_jump;

static void on_fault(int sig) {
    siglongjmp(fault_jump, sig);
}

static uint64_t rng_state = 88172645463325252ull;

static uint64_t rnd(void) {
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 7;
    rng_state ^= rng_state << 17;
    return rng_state * 2685821657736338717ull;
}

static uint64_t double_bits(double d) {
    uint64_t bits;
    memcpy(&bits, &d, sizeof bits);
    return bits;
}

// Vector register halves are biased towards values that exercise FP conversion and rounding:
// integers, halves, the int32/int64 boundaries, infinities, NaNs and denormals.
static uint64_t rnd_vector_half(void) {
    static const double edges[] = {0,
                                   -0.0,
                                   1,
                                   -1,
                                   0.5,
                                   -0.5,
                                   2147483647,
                                   2147483648.,
                                   -2147483648.,
                                   -2147483649.,
                                   4294967296.,
                                   9223372036854775808.,
                                   -9223372036854775808.,
                                   1. / 0,
                                   -1. / 0,
                                   5e-324};
    switch (rnd() % 9) {
    case 0:
        return double_bits((int32_t)rnd());
    case 1:
        return double_bits((int32_t)rnd() + 0.5);
    case 2:
        return double_bits((double)(int64_t)rnd());
    case 3:
        return double_bits((double)((int64_t)rnd() >> 20) / 1024);
    case 4:
        return double_bits(edges[rnd() % (sizeof edges / sizeof edges[0])]);
    case 5: { // two single-precision values
        float lo = (float)((int32_t)rnd() >> (rnd() % 31)) / 2, hi = (float)(int32_t)rnd();
        uint64_t bits;
        memcpy(&bits, &lo, 4);
        memcpy((char *)&bits + 4, &hi, 4);
        return bits;
    }
    case 6: // quiet NaN with a payload
        return 0x7ff8000000000000ull | (rnd() & 0xffff);
    case 7: // exponent up to 2^89, either sign
        return (rnd() & 0x800fffffffffffffull) | (uint64_t)(1023 + rnd() % 90) << 52;
    default:
        return rnd();
    }
}

static void fill_inputs(struct record *r, uint8_t *buffer) {
    memset(r, 0, sizeof *r);
    for (int i = 0; i < 16; i++)
        r->x[i] = rnd() >> (rnd() % 3 ? 0 : rnd() % 64);
    for (int i = 0; i < 32; i++) {
        r->v[i][0] = rnd_vector_half();
        r->v[i][1] = rnd_vector_half();
    }
    r->nzcv = (rnd() & 15) << 28;
    for (int i = LIVE_START; i < LIVE_END; i += 8) {
        uint64_t word = rnd();
        memcpy(buffer + i, &word, sizeof word);
    }
    r->x[12] = (uint64_t)buffer + BUFFER_BYTES / 2;
    r->x[13] = (uint64_t)buffer + BUFFER_BYTES / 2 + 8 * (rnd() % 32);
    r->x[14] = (uint64_t)buffer + BUFFER_BYTES / 2 + 1;
    r->x[15] = (uint64_t)buffer + BUFFER_BYTES / 2 + 5;
}

static uint64_t hash_buffer(const uint8_t *buffer) {
    uint64_t hash = 1469598103934665603ull; // FNV-1a
    for (int i = LIVE_START; i < LIVE_END; i++)
        hash = (hash ^ buffer[i]) * 1099511628211ull;
    return hash;
}

int main(int argc, char **argv) {
    if (argc < 2 || argc > 3) {
        fprintf(stderr, "usage: %s OUT [CASES]\n", argv[0]);
        return 2;
    }
    int cases = argc == 3 ? atoi(argv[2]) : 200;
    if (cases < 1) {
        fprintf(stderr, "CASES must be a positive number\n");
        return 2;
    }
    FILE *out = fopen(argv[1], "wb");
    if (!out) {
        perror(argv[1]);
        return 1;
    }
    uint8_t *buffer =
        mmap(BUFFER_ADDRESS, BUFFER_BYTES, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
    if (buffer != BUFFER_ADDRESS) {
        perror("mmap of the data buffer at its fixed address");
        return 1;
    }
    stack_t alt_stack = {.ss_sp = malloc(SIGSTKSZ), .ss_size = SIGSTKSZ};
    if (!alt_stack.ss_sp || sigaltstack(&alt_stack, NULL)) {
        perror("sigaltstack");
        return 1;
    }
    struct sigaction action = {.sa_handler = on_fault, .sa_flags = SA_ONSTACK};
    static const int signals[] = {SIGILL, SIGBUS, SIGSEGV, SIGTRAP, SIGFPE};
    for (size_t i = 0; i < sizeof signals / sizeof signals[0]; i++)
        sigaction(signals[i], &action, NULL);

    for (uint32_t stub = 0; stub < count; stub++) {
        for (int k = 0; k < cases; k++) {
            static struct record r; // static: must survive siglongjmp
            fill_inputs(&r, buffer);
            int sig = sigsetjmp(fault_jump, 1);
            if (sig == 0) {
                insncheck_run(&r, &stubs[stub * STUB_WORDS]);
            } else {
                // Registers at the fault are not captured; record the signal and memory only.
                memset(&r, 0, sizeof r);
            }
            r.memory_hash = hash_buffer(buffer);
            r.signal = (uint64_t)sig;
            if (fwrite(&r, sizeof r, 1, out) != 1) {
                perror(argv[1]);
                return 1;
            }
        }
    }
    if (fclose(out)) {
        perror(argv[1]);
        return 1;
    }
    printf("%u stubs, %d cases each\n", count, cases);
    return 0;
}
