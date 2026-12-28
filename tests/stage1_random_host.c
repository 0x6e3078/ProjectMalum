/* Host driver for boards/raspberry-pi-5/boot/stage1_random.c, built with -DMALUM_STAGE1_RANDOM_HOST so
 * the four functions below stand for the RNG200 and the counter. tests/test_stage1_random.py
 * builds it and runs one scenario per invocation.
 *
 * The model is strict: it gives no word before the control register's enable bits were
 * cleared, both soft resets pulsed and the generator enabled again; it notes a read of an
 * empty FIFO, a read or write of an unknown register, and a status that still holds the
 * failure bits the reset was meant to clear. The counter ticks once per register read.
 *
 *   argv[1]: good | never | stops | fails-first | fails-last | zero | ones | repeats | wraps
 *   argv[2]: seed size in bytes (default 256), or "null" for a NULL seed
 *
 * It prints one line: <bytes mixed> <words given> <misuse> <ctrl hex> <counter> <seed hex>
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int malum_stage1_random(uint8_t *seed, uint64_t size);

uint32_t malum_stage1_rng_read(uint32_t offset);
void malum_stage1_rng_write(uint32_t offset, uint32_t value);
uint64_t malum_stage1_rng_count(void);
uint64_t malum_stage1_rng_rate(void);

#define RATE 1000000ull /* counter ticks in one second, what CNTFRQ_EL0 would give */

enum mode { GOOD, NEVER, STOPS, FAILS_FIRST, FAILS_LAST, ZERO, ONES, REPEATS, WRAPS };

static struct {
    enum mode mode;
    uint64_t now;
    uint32_t since; /* register reads since the last word was taken */
    uint32_t ctrl;
    uint32_t rng_reset;
    uint32_t rbg_reset;
    uint32_t status;
    uint32_t resets;
    uint32_t given;
    uint64_t state;
    int misuse;
} m;

static uint32_t next_word(void) {
    uint32_t word;

    m.state = m.state * 6364136223846793005ull + 1442695040888963407ull;
    word = (uint32_t)(m.state >> 32);
    if (m.mode == ZERO && m.given >= 8 && m.given < 12) {
        word = 0;
    } else if (m.mode == ONES && m.given >= 8 && m.given < 12) {
        word = 0xffffffffu;
    } else if (m.mode == REPEATS && m.given >= 8) {
        word = 0x1000u + m.given % 4u;
    }
    return word;
}

static int running(void) {
    return (m.ctrl & 0x1fffu) == 1u && m.rng_reset == 0 && m.rbg_reset == 0 && m.resets == 2;
}

uint32_t malum_stage1_rng_read(uint32_t offset) {
    m.now += 1;
    m.since += 1;
    switch (offset) {
    case 0x00:
        return m.ctrl;
    case 0x18:
        if (m.mode == FAILS_FIRST) return 0x20u;
        if (m.mode == FAILS_LAST && m.given >= 64) return 0x80000000u;
        return m.status | 0x20001u; /* start-up done, bits counted: no failure */
    case 0x24:
        if (!running() || m.mode == NEVER || (m.mode == STOPS && m.given >= 40) || m.since < 3)
            return 0x100u; /* bits above the count are not the count */
        return 0x101u;
    case 0x20:
        if (!running() || m.since < 3) {
            m.misuse = 1; /* read while empty */
            return 0xdeadbeefu;
        }
        m.since = 0;
        {
            uint32_t word = next_word();
            m.given += 1;
            return word;
        }
    default:
        m.misuse = 1;
        return 0;
    }
}

void malum_stage1_rng_write(uint32_t offset, uint32_t value) {
    switch (offset) {
    case 0x00:
        m.ctrl = value;
        break;
    case 0x04:
        m.resets += value == 1u && (m.ctrl & 0x1fffu) == 0;
        m.rng_reset = value;
        break;
    case 0x08:
        m.resets += value == 1u && (m.ctrl & 0x1fffu) == 0;
        m.rbg_reset = value;
        break;
    case 0x18:
        m.status &= ~value;
        break;
    default:
        m.misuse = 1;
    }
}

uint64_t malum_stage1_rng_count(void) {
    return m.now;
}

uint64_t malum_stage1_rng_rate(void) {
    return RATE;
}

int main(int argc, char **argv) {
    static const char *const names[] = {"good", "never", "stops",   "fails-first", "fails-last",
                                        "zero", "ones",  "repeats", "wraps"};
    uint8_t seed[272];
    uint64_t size = 256;
    int null_seed = 0;
    int i, mixed;

    for (i = 0; i < (int)(sizeof(names) / sizeof(names[0])); ++i) {
        if (argc > 1 && strcmp(argv[1], names[i]) == 0) break;
    }
    if (i == (int)(sizeof(names) / sizeof(names[0]))) {
        fprintf(stderr, "unknown scenario: %s\n", argc > 1 ? argv[1] : "");
        return 2;
    }
    if (argc > 2) {
        if (strcmp(argv[2], "null") == 0)
            null_seed = 1;
        else
            size = strtoul(argv[2], NULL, 0);
    }
    m.mode = (enum mode)i;
    m.ctrl = 0xa000u | 0x7u;
    m.status = 0x80000020u; /* a previous failure's bits, for the reset to clear */
    m.state = 42;
    m.now = m.mode == WRAPS ? 0xffffffffffffff00ull : 0; /* the counter wraps during the read */
    memset(seed, 0x5a, sizeof(seed));
    mixed = malum_stage1_random(null_seed ? NULL : seed, size);
    printf("%d %u %d %x %llu ", mixed, m.given, m.misuse, m.ctrl, (unsigned long long)m.now);
    for (i = 0; i < (int)sizeof(seed); ++i)
        printf("%02x", seed[i]);
    printf("\n");
    return 0;
}
