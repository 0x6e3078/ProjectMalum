/* Stage-1: give macOS the RAM the board really has.
 *
 * The image is packed for one RAM size. The firmware's device tree says what is installed: /memory nodes and
 * /system/linux,revision, whose bits 22:20 are the factory RAM size. Both have to agree, and the firmware must not
 * reserve anything in the part that is added, or where the panic log and the framebuffer move to in a smaller size.
 * Then boot_args and the Apple DeviceTree copies in RAM are changed to the layout malum_pack.py's
 * panic_region_layout() makes for that size. In every other case nothing is changed and
 * the packed size stays. The result goes into /chosen/malum-ram (docs in malum_pack.py), whatever happens.
 *
 * Runs at EL2 with the MMU off, where an unaligned access faults: build with -mstrict-align, read the FDT one byte
 * at a time, and write the DeviceTree in 32-bit words. No libc and no globals. */
#include <stdint.h>

#define FDT_MAGIC 0xd00dfeedu
#define FDT_BEGIN_NODE 1u
#define FDT_END_NODE 2u
#define FDT_PROP 3u
#define FDT_NOP 4u
#define FDT_END 9u

#define GIB 0x40000000ull
#define BELOW 0x44000000ull /* installed RAM - this = malum_pack.py's MEM_PROFILES */
#define MAX_RANGES 16u
#define SMALL __attribute__((noinline)) /* Stage-1 has 8 KiB for everything: one copy of each */

enum {
    RAM_CHANGED = 1,
    RAM_AS_PACKED = 2,
    /* The packed size stays because: */
    RAM_NO_FDT = 16,
    RAM_BAD_FDT = 17,
    RAM_NO_REVISION = 18,
    RAM_BAD_REVISION = 19, /* not a BCM2712 with 4, 8 or 16 GB */
    RAM_NOT_COVERED = 20,  /* the /memory nodes don't hold all of the range */
    RAM_TOO_MUCH = 21,     /* they hold more than the revision says */
    RAM_RESERVED = 22,     /* the firmware keeps something in the added part or at the new top */
    RAM_BAD_LAYOUT = 23,   /* the copies in RAM aren't what malum_pack.py packed */
};

/* malum_pack.py writes this table as .quad values. dt_* are offsets into the DeviceTree. */
struct ram_layout {
    uint64_t dt, boot_args;
    uint64_t dt_fdt, dt_dram_size, dt_memory, dt_pram, dt_framebuffer, dt_result;
    uint64_t phys_base, mem_size, fb_reserve, panic_size, lowest_panic;
};

struct range {
    uint64_t start, end;
};

struct found {
    struct range memory[MAX_RANGES];
    uint32_t count, revision;
    int has_revision, reserved;
    struct range added; /* look for reservations in here */
};

int malum_stage1_ram(const struct ram_layout *l);

SMALL static uint32_t be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

SMALL static uint64_t be64(const uint8_t *p) {
    return ((uint64_t)be32(p) << 32) | be32(p + 4);
}

/* s is NUL-terminated before end, and is word, or word@something when unit is set. */
SMALL static int named(const uint8_t *s, const uint8_t *end, const char *word, int unit) {
    while (s < end && *word && *s == (uint8_t)*word) {
        ++s;
        ++word;
    }
    return !*word && s < end && (*s == 0 || (unit && *s == '@'));
}

static int overlaps(struct range a, struct range b) {
    return a.start < b.end && b.start < a.end;
}

/* <address size> pairs of two cells each. Returns 0 if they make no sense. */
SMALL static int read_ranges(const uint8_t *v, uint32_t len, int memory, struct found *f) {
    if (len % 16) return 0;
    for (; len; v += 16, len -= 16) {
        struct range r = {be64(v), be64(v + 8)};
        if (!r.end) continue;
        if (r.end > ~0ull - r.start) return 0;
        r.end += r.start;
        if (!memory) {
            f->reserved |= overlaps(r, f->added);
        } else {
            if (f->count == MAX_RANGES) return 0;
            f->memory[f->count++] = r;
        }
    }
    return 1;
}

/* One pass over the tree. Returns 0 if it is damaged or has cell sizes this code doesn't know. */
SMALL static int walk(const uint8_t *fdt, uint64_t size, struct found *f) {
    enum { OTHER, MEMORY, RESERVED, SYSTEM } top = OTHER;
    if (size < 40 || size > 0x100000 || be32(fdt) != FDT_MAGIC) return 0;
    const uint32_t total = be32(fdt + 4), off_struct = be32(fdt + 8), off_strings = be32(fdt + 12);
    const uint32_t size_strings = be32(fdt + 32), size_struct = be32(fdt + 36);
    if (total > size || off_struct > total || size_struct > total - off_struct || off_strings > total ||
        size_strings > total - off_strings)
        return 0;

    /* The memory reservation block: <address size> pairs up to 0 0. */
    for (uint32_t p = be32(fdt + 16);; p += 16) {
        if (p > total || total - p < 16) return 0;
        if (!be64(fdt + p) && !be64(fdt + p + 8)) break;
        if (!read_ranges(fdt + p, 16, 0, f)) return 0;
    }

    const uint8_t *strings = fdt + off_strings, *strings_end = strings + size_strings;
    uint32_t pos = off_struct, depth = 0;
    const uint32_t end = off_struct + size_struct;
    while (end - pos >= 4) {
        const uint32_t token = be32(fdt + pos);
        pos += 4;
        if (token == FDT_BEGIN_NODE) {
            const uint8_t *name = fdt + pos;
            while (pos < end && fdt[pos])
                ++pos;
            if (end - pos < 4) return 0; /* an END_NODE has to follow */
            if (++depth == 2)
                top = named(name, fdt + end, "memory", 1)            ? MEMORY
                      : named(name, fdt + end, "reserved-memory", 0) ? RESERVED
                      : named(name, fdt + end, "system", 0)          ? SYSTEM
                                                                     : OTHER;
            pos = (pos + 4) & ~3u;
        } else if (token == FDT_END_NODE) {
            if (!depth) return 0;
            if (--depth < 2) top = OTHER;
        } else if (token == FDT_PROP) {
            if (end - pos < 8) return 0;
            const uint32_t len = be32(fdt + pos), name = be32(fdt + pos + 4);
            const uint8_t *key = strings + name, *v = fdt + pos + 8;
            pos += 8;
            if (len > end - pos || name >= size_strings || !depth) return 0;
            if (depth == 1 || (depth == 2 && top == RESERVED)) {
                if ((named(key, strings_end, "#address-cells", 0) ||
                     named(key, strings_end, "#size-cells", 0)) &&
                    (len != 4 || be32(v) != 2))
                    return 0;
            } else if (depth == 2 && top == SYSTEM && named(key, strings_end, "linux,revision", 0)) {
                if (len != 4) return 0;
                f->revision = be32(v);
                f->has_revision = 1;
            } else if (((depth == 2 && top == MEMORY) || (depth == 3 && top == RESERVED)) &&
                       named(key, strings_end, "reg", 0)) {
                if (!read_ranges(v, len, top == MEMORY, f)) return 0;
            }
            pos += (len + 3) & ~3u;
            if (pos > end) return 0;
        } else if (token == FDT_END) {
            return !depth;
        } else if (token != FDT_NOP) {
            return 0;
        }
    }
    return 0;
}

/* Where RAM that starts at or below `at` and has no hole ends. */
static uint64_t covered_to(const struct found *f, uint64_t at) {
    for (uint32_t pass = 0; pass < f->count; ++pass)
        for (uint32_t i = 0; i < f->count; ++i)
            if (f->memory[i].start <= at && f->memory[i].end > at) at = f->memory[i].end;
    return at;
}

SMALL static uint64_t dt_read(const struct ram_layout *l, uint64_t offset) {
    const volatile uint32_t *p = (const volatile uint32_t *)(uintptr_t)(l->dt + offset);
    const uint64_t low = p[0];
    return low | (uint64_t)p[1] << 32;
}

SMALL static void dt_write(const struct ram_layout *l, uint64_t offset, uint64_t value) {
    volatile uint32_t *p = (volatile uint32_t *)(uintptr_t)(l->dt + offset);
    p[0] = (uint32_t)value;
    p[1] = (uint32_t)(value >> 32);
}

/* Checks (write = 0) or writes the seven places that hold the size. Returns whether all are for mem_size. */
SMALL static int layout(const struct ram_layout *l, uint64_t mem_size, int write) {
    volatile uint64_t *ba = (volatile uint64_t *)(uintptr_t)l->boot_args;
    const uint64_t fb = l->phys_base + mem_size - l->fb_reserve, panic = fb - l->panic_size;
    const uint64_t managed = panic - l->phys_base, dram = fb - l->phys_base;
    if (!write)
        return ba[2] == l->phys_base && ba[3] == managed && ba[5] == fb && ba[0x478 / 8] == dram &&
               dt_read(l, l->dt_dram_size) == dram && dt_read(l, l->dt_memory) == l->phys_base &&
               dt_read(l, l->dt_memory + 8) == managed && dt_read(l, l->dt_pram) == panic &&
               dt_read(l, l->dt_framebuffer) == fb;
    ba[3] = managed;      /* memSize */
    ba[5] = fb;           /* Video.v_baseAddr; the HDMI framebuffer replaces it later */
    ba[0x478 / 8] = dram; /* memSizeActual */
    dt_write(l, l->dt_dram_size, dram);
    dt_write(l, l->dt_memory + 8, managed);
    dt_write(l, l->dt_pram, panic);
    dt_write(l, l->dt_framebuffer, fb);
    return layout(l, mem_size, 0);
}

/* Works out the RAM size and, if it differs from the packed one, changes it: layout(..., 1) writes the numbers that
 * macOS reads. The result only reports what happened. Nothing acts on it except the choice of console message. */
static int decide(const struct ram_layout *l, struct found *f, uint64_t *covered) {
    const uint8_t *fdt = (const uint8_t *)(uintptr_t)dt_read(l, l->dt_fdt);
    const uint64_t size = dt_read(l, l->dt_fdt + 8);
    if (!fdt || !size) return RAM_NO_FDT;
    /* The first pass only collects; the range to look for reservations in is not known yet. */
    f->added.start = f->added.end = 0;
    if (!walk(fdt, size, f)) return RAM_BAD_FDT;
    *covered = covered_to(f, l->phys_base);
    if (!f->has_revision) return RAM_NO_REVISION;

    /* New-style revision, BCM2712 (processor 4), 256 MiB << 4, 5 or 6. */
    const uint32_t memory = (f->revision >> 20) & 7u;
    if (!(f->revision & (1u << 23)) || ((f->revision >> 12) & 15u) != 4u || memory < 4u || memory > 6u)
        return RAM_BAD_REVISION;
    const uint64_t installed = (GIB / 4u) << memory, mem_size = installed - BELOW;
    const uint64_t packed_end = l->phys_base + l->mem_size, new_end = l->phys_base + mem_size;

    if (*covered < new_end) return RAM_NOT_COVERED;
    for (uint32_t i = 0; i < f->count; ++i)
        if (f->memory[i].end > installed) return RAM_TOO_MUCH;
    if (new_end != packed_end) {
        /* From the lower of the two panic logs up: the added RAM, or the top 5 MiB of a smaller size. */
        f->added.start = (new_end < packed_end ? new_end : packed_end) - l->fb_reserve - l->panic_size;
        f->added.end = new_end;
        f->count = 0; /* the second pass reads the same nodes again */
        if (!walk(fdt, size, f)) return RAM_BAD_FDT;
        if (f->reserved) return RAM_RESERVED;
    }
    if (new_end - l->fb_reserve - l->panic_size < l->lowest_panic || !layout(l, l->mem_size, 0))
        return RAM_BAD_LAYOUT;
    if (mem_size == l->mem_size) return RAM_AS_PACKED;
    if (layout(l, mem_size, 1)) return RAM_CHANGED; /* this call changes the RAM size */
    layout(l, l->mem_size, 1);                      /* it didn't take: put the packed size back */
    return RAM_BAD_LAYOUT;
}

int malum_stage1_ram(const struct ram_layout *l) {
    struct found f;
    uint64_t covered = 0;
    f.count = f.revision = 0;
    f.has_revision = f.reserved = 0;
    const int result = decide(l, &f, &covered);
    dt_write(l, l->dt_result, (uint64_t)f.revision << 32 | (uint32_t)result);
    dt_write(l, l->dt_result + 8, covered);
    return result;
}
