/* Stage-1 check for the words Malum knows in the firmware's /chosen/bootargs (BOOT/cmdline.txt): "quiet", and
 * "malum_native_irq=0", so that one image can boot with and without the EL2 interrupt relay.
 *
 * Stage-1 runs at EL2 with the MMU off, where every data access is Device memory and an
 * unaligned access faults. Build with -mstrict-align and read the tree one byte at a time.
 * The caller has already checked the FDT magic and that [fdt, fdt + size) lies below the EL2
 * stub. No libc, no globals, no writes: only the stack the caller sets up.
 *
 * Follows Pectin's kernel/shim/console.cpp (github.com/Cosmo/pectin, f2e29a0) by Cosmo, which
 * picks the macOS serial console from the same bootargs.
 */
#include <stdint.h>

#define FDT_MAGIC 0xd00dfeedu
#define FDT_BEGIN_NODE 1u
#define FDT_END_NODE 2u
#define FDT_PROP 3u
#define FDT_NOP 4u
#define FDT_END 9u

/* Bit n is set when WORDS[n] is there; malum_pack.py tests the same bits. */
int malum_stage1_words(const uint8_t *fdt, uint64_t size);

static uint32_t be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static int is_space(uint8_t c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == 0;
}

/* Exact NUL-terminated match of s against a string that must end inside [s, end). */
static int equals(const uint8_t *s, const uint8_t *end, const char *word) {
    while (s < end && *word && *s == (uint8_t)*word) {
        ++s;
        ++word;
    }
    return !*word && s < end && *s == 0;
}

static int same(const uint8_t *v, uint32_t len, const char *word) {
    while (len && *word && *v == (uint8_t)*word) {
        ++v;
        ++word;
        --len;
    }
    return !len && !*word;
}

/* Which known words the property value holds as whole, whitespace-separated words. */
static int find_words(const uint8_t *v, uint32_t len) {
    int found = 0;
    uint32_t i = 0;
    while (i < len) {
        if (is_space(v[i])) {
            ++i;
            continue;
        }
        uint32_t begin = i;
        while (i < len && !is_space(v[i]))
            ++i;
        if (same(v + begin, i - begin, "quiet")) found |= 1;
        if (same(v + begin, i - begin, "malum_native_irq=0")) found |= 2;
    }
    return found;
}

int malum_stage1_words(const uint8_t *fdt, uint64_t size) {
    if (!fdt || size < 40 || size > 0x100000 || be32(fdt) != FDT_MAGIC) return 0;
    uint32_t total = be32(fdt + 4), off_struct = be32(fdt + 8), off_strings = be32(fdt + 12);
    uint32_t size_strings = be32(fdt + 32), size_struct = be32(fdt + 36);
    if (total > size || off_struct > total || size_struct > total - off_struct || off_strings > total ||
        size_strings > total - off_strings)
        return 0;

    const uint8_t *strings = fdt + off_strings, *strings_end = strings + size_strings;
    uint32_t pos = off_struct, end = off_struct + size_struct, depth = 0;
    int in_chosen = 0;
    while (end - pos >= 4) {
        uint32_t token = be32(fdt + pos);
        pos += 4;
        if (token == FDT_BEGIN_NODE) {
            uint32_t name = pos;
            while (pos < end && fdt[pos])
                ++pos;
            if (pos >= end) return 0;
            ++depth;
            if (depth == 2 && equals(fdt + name, fdt + end, "chosen")) in_chosen = 1;
            pos = (pos + 1 + 3) & ~3u;
            if (pos > end) return 0;
        } else if (token == FDT_END_NODE) {
            if (!depth) return 0;
            if (in_chosen && depth == 2) return 0;
            --depth;
        } else if (token == FDT_PROP) {
            if (end - pos < 8) return 0;
            uint32_t len = be32(fdt + pos), name = be32(fdt + pos + 4);
            pos += 8;
            if (len > end - pos) return 0;
            if (in_chosen && depth == 2 && name < size_strings &&
                equals(strings + name, strings_end, "bootargs"))
                return find_words(fdt + pos, len);
            pos = (pos + len + 3) & ~3u;
            if (pos > end) return 0;
        } else if (token != FDT_NOP) {
            return 0; /* FDT_END or an unknown token */
        }
    }
    return 0;
}
