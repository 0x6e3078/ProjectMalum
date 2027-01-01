/* SPDX-License-Identifier: MIT
 *
 * Boot-time RAM window selection from U-Boot's FDT and in-place relocation of boot_args and the
 * Apple DeviceTree. Modeled on boards/raspberry-pi-5/boot/stage1_ram.c, extended to move PHYS_BASE
 * between the low (< 4 GiB) and high (>= 4 GiB) RK3588 banks.
 *
 * Runs at EL2 with MMU off: read the FDT byte-by-byte and read/write the Apple DeviceTree in 32-bit
 * words (-mstrict-align). Keep zero globals and no string pointer tables (static-pie zero-reloc). */
#include "rk3588_ram.h"

#define FDT_MAGIC 0xD00DFEEDu
#define FDT_BEGIN_NODE 1u
#define FDT_END_NODE 2u
#define FDT_PROP 3u
#define FDT_NOP 4u
#define FDT_END 9u

/* Allow 32 GiB plus the 4 GiB gap seen on the 16 GB Orange Pi 5, whose last bank ends at 20 GiB. */
#define MAX_BANK_END (36ULL << 30)
#define MAX_BANKS 32u
#define MAX_RESERVED 64u
#define MAX_NODE_RANGES 16u
#define MAX_DEPTH 32u

struct ram_range {
    uint64_t start;
    uint64_t end;
};

struct fdt_found {
    struct ram_range banks[MAX_BANKS];
    struct ram_range reserved[MAX_RESERVED];
    uint32_t bank_count;
    uint32_t reserved_count;
    uint32_t root_addr_cells;
    uint32_t root_size_cells;
    uint32_t rsv_addr_cells;
    uint32_t rsv_size_cells;
    int has_rsv_children;
};

struct node_buf {
    struct ram_range reg[MAX_NODE_RANGES];
    struct ram_range alloc_ranges[MAX_NODE_RANGES];
    uint32_t reg_count;
    uint32_t alloc_count;
    int has_reg;
    int disabled;
};

static uint32_t be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static uint64_t be64(const uint8_t *p) {
    return ((uint64_t)be32(p) << 32) | be32(p + 4);
}

static int ranges_overlap(uint64_t a_lo, uint64_t a_hi, uint64_t b_lo, uint64_t b_hi) {
    return a_lo < b_hi && b_lo < a_hi;
}

/* s is NUL-terminated before end, and matches word, or word@unit when allow_unit is non-zero. */
static int named(const uint8_t *s, const uint8_t *end, const char *word, int allow_unit) {
    while (s < end && *word && *s == (uint8_t)*word) {
        ++s;
        ++word;
    }
    return !*word && s < end && (*s == 0 || (allow_unit && *s == '@'));
}

/* Exact NUL-terminated property string match. */
static int prop_equals(const uint8_t *v, uint32_t len, const char *word) {
    uint32_t i = 0;
    while (i < len && word[i] && v[i] == (uint8_t)word[i])
        ++i;
    return !word[i] && i + 1u == len && v[i] == 0u;
}

static int parse_tuples(const uint8_t *v, uint32_t len, struct ram_range *dst, uint32_t *count,
                        uint32_t max_count) {
    if (len % 16u != 0u) return 0;
    for (; len; v += 16, len -= 16) {
        const uint64_t start = be64(v);
        const uint64_t size = be64(v + 8);
        if (!size) continue;
        if (size > ~0ULL - start) return 0;
        if (*count >= max_count) return 0;
        dst[*count].start = start;
        dst[*count].end = start + size;
        (*count)++;
    }
    return 1;
}

static int commit_ranges(const struct ram_range *src, uint32_t n, struct ram_range *dst, uint32_t *count,
                         uint32_t max_count) {
    for (uint32_t i = 0; i < n; ++i) {
        if (*count >= max_count) return 0;
        dst[(*count)++] = src[i];
    }
    return 1;
}

static void reset_node_buf(struct node_buf *nb) {
    nb->reg_count = 0;
    nb->alloc_count = 0;
    nb->has_reg = 0;
    nb->disabled = 0;
}

static int parse_fdt(const uint8_t *fdt, uint64_t max_bytes, struct fdt_found *f) {
    if (max_bytes < 40u || be32(fdt) != FDT_MAGIC) return RK3588_RAM_BAD_FDT;
    const uint32_t total = be32(fdt + 4);
    const uint32_t off_struct = be32(fdt + 8);
    const uint32_t off_strings = be32(fdt + 12);
    const uint32_t off_rsv = be32(fdt + 16);
    const uint32_t version = be32(fdt + 20);
    const uint32_t last_comp = be32(fdt + 24);
    const uint32_t size_strings = be32(fdt + 32);
    const uint32_t size_struct = be32(fdt + 36);

    if (total < 40u || total > max_bytes || total > RK3588_FDT_MAX) return RK3588_RAM_BAD_FDT;
    if (version < 17u || last_comp > 17u) return RK3588_RAM_BAD_FDT;
    if (off_rsv < 40u || (off_rsv & 7u) || off_rsv > total) return RK3588_RAM_BAD_FDT;
    if (off_struct < 40u || (off_struct & 3u) || off_struct > total || size_struct < 4u ||
        (size_struct & 3u) || size_struct > total - off_struct)
        return RK3588_RAM_BAD_FDT;
    if (off_strings < 40u || off_strings > total || size_strings > total - off_strings)
        return RK3588_RAM_BAD_FDT;

    /* Memory reservation map: <addr size> pairs terminated by <0 0>. */
    uint32_t rsv_end = off_rsv;
    for (uint32_t p = off_rsv;; p += 16u) {
        if (p > total || total - p < 16u) return RK3588_RAM_BAD_FDT;
        const uint64_t addr = be64(fdt + p);
        const uint64_t size = be64(fdt + p + 8);
        rsv_end = p + 16u;
        if (!addr && !size) break;
        if (!size) continue;
        if (size > ~0ULL - addr) return RK3588_RAM_BAD_FDT;
        if (f->reserved_count >= MAX_RESERVED) return RK3588_RAM_BAD_RESERVED;
        f->reserved[f->reserved_count].start = addr;
        f->reserved[f->reserved_count].end = addr + size;
        f->reserved_count++;
    }
    /* Reject overlapping FDT blocks (rsvmap, dt_struct, dt_strings). */
    if (ranges_overlap(off_rsv, rsv_end, off_struct, off_struct + size_struct) ||
        ranges_overlap(off_rsv, rsv_end, off_strings, off_strings + size_strings) ||
        ranges_overlap(off_struct, off_struct + size_struct, off_strings, off_strings + size_strings))
        return RK3588_RAM_BAD_FDT;

    const uint8_t *strings = fdt + off_strings;
    const uint8_t *strings_end = strings + size_strings;
    uint32_t pos = off_struct;
    const uint32_t end = off_struct + size_struct;
    uint32_t depth = 0;
    int root_seen = 0;
    enum { OTHER, MEMORY, RESERVED } top = OTHER;
    struct node_buf nb;
    reset_node_buf(&nb);

    while (end - pos >= 4u) {
        const uint32_t token = be32(fdt + pos);
        pos += 4u;
        if (token == FDT_BEGIN_NODE) {
            if (depth >= MAX_DEPTH) return RK3588_RAM_BAD_FDT;
            const uint8_t *name = fdt + pos;
            uint32_t name_len = 0;
            while (pos < end && fdt[pos]) {
                ++pos;
                ++name_len;
            }
            if (pos >= end || end - pos < 4u) return RK3588_RAM_BAD_FDT;
            if (depth == 0u) {
                if (root_seen || name_len != 0u) return RK3588_RAM_BAD_FDT;
                root_seen = 1;
            } else if (name_len == 0u) {
                return RK3588_RAM_BAD_FDT;
            }
            ++depth;
            if (depth == 2u) {
                top = named(name, fdt + end, "memory", 1)            ? MEMORY
                      : named(name, fdt + end, "reserved-memory", 0) ? RESERVED
                                                                     : OTHER;
                if (top == MEMORY) reset_node_buf(&nb);
            } else if (depth == 3u && top == RESERVED) {
                f->has_rsv_children = 1;
                reset_node_buf(&nb);
            }
            pos = (pos + 4u) & ~3u;
            if (pos > end) return RK3588_RAM_BAD_FDT;
        } else if (token == FDT_END_NODE) {
            if (!depth) return RK3588_RAM_BAD_FDT;
            if (depth == 2u && top == MEMORY) {
                if (!nb.disabled && nb.reg_count > 0u) {
                    if (!commit_ranges(nb.reg, nb.reg_count, f->banks, &f->bank_count, MAX_BANKS))
                        return RK3588_RAM_BAD_FDT;
                }
            } else if (depth == 3u && top == RESERVED && !nb.disabled) {
                if (nb.has_reg) {
                    if (!commit_ranges(nb.reg, nb.reg_count, f->reserved, &f->reserved_count, MAX_RESERVED))
                        return RK3588_RAM_BAD_RESERVED;
                }
                /* Without `reg` nothing is there yet: an OS that wants such a pool places it later, and
                 * `alloc-ranges` only says where it may. The Orange Pi 5 Plus has one for its HDMI input
                 * that may go anywhere below 4 GiB. */
            }
            if (--depth < 2u) top = OTHER;
        } else if (token == FDT_PROP) {
            if (!depth || end - pos < 8u) return RK3588_RAM_BAD_FDT;
            const uint32_t len = be32(fdt + pos);
            const uint32_t name_off = be32(fdt + pos + 4);
            const uint8_t *v = fdt + pos + 8;
            pos += 8u;
            if (len > end - pos || name_off >= size_strings) return RK3588_RAM_BAD_FDT;
            const uint8_t *key = strings + name_off;
            /* Verify property name is NUL-terminated inside the strings block. */
            const uint8_t *k = key;
            while (k < strings_end && *k)
                ++k;
            if (k == strings_end || k == key) return RK3588_RAM_BAD_FDT;

            if (depth == 1u) {
                if (named(key, strings_end, "#address-cells", 0)) {
                    if (len != 4u) return RK3588_RAM_BAD_FDT;
                    f->root_addr_cells = be32(v);
                } else if (named(key, strings_end, "#size-cells", 0)) {
                    if (len != 4u) return RK3588_RAM_BAD_FDT;
                    f->root_size_cells = be32(v);
                }
            } else if (depth == 2u && top == RESERVED) {
                if (named(key, strings_end, "#address-cells", 0)) {
                    if (len != 4u) return RK3588_RAM_BAD_FDT;
                    f->rsv_addr_cells = be32(v);
                } else if (named(key, strings_end, "#size-cells", 0)) {
                    if (len != 4u) return RK3588_RAM_BAD_FDT;
                    f->rsv_size_cells = be32(v);
                }
            } else if ((depth == 2u && top == MEMORY) || (depth == 3u && top == RESERVED)) {
                if (named(key, strings_end, "status", 0)) {
                    if (len == 0u || v[len - 1u] != 0u) return RK3588_RAM_BAD_FDT;
                    nb.disabled = !(prop_equals(v, len, "okay") || prop_equals(v, len, "ok"));
                } else if (named(key, strings_end, "reg", 0)) {
                    if (top == RESERVED && !len) return RK3588_RAM_BAD_RESERVED;
                    nb.has_reg = 1;
                    if (!parse_tuples(v, len, nb.reg, &nb.reg_count, MAX_NODE_RANGES))
                        return top == RESERVED ? RK3588_RAM_BAD_RESERVED : RK3588_RAM_BAD_FDT;
                } else if (top == RESERVED && named(key, strings_end, "size", 0)) {
                    if (len != 8u) return RK3588_RAM_BAD_RESERVED;
                } else if (top == RESERVED && named(key, strings_end, "alloc-ranges", 0)) {
                    if (!parse_tuples(v, len, nb.alloc_ranges, &nb.alloc_count, MAX_NODE_RANGES) ||
                        !nb.alloc_count)
                        return RK3588_RAM_BAD_RESERVED;
                }
            }
            const uint32_t padded = (len + 3u) & ~3u;
            if (padded < len || padded > end - pos) return RK3588_RAM_BAD_FDT;
            pos += padded;
        } else if (token == FDT_END) {
            if (!root_seen || depth != 0u || pos != end) return RK3588_RAM_BAD_FDT;
            if (f->root_addr_cells != 2u || f->root_size_cells != 2u) return RK3588_RAM_BAD_FDT;
            if (f->has_rsv_children && (f->rsv_addr_cells != 2u || f->rsv_size_cells != 2u))
                return RK3588_RAM_BAD_RESERVED;
            return RK3588_RAM_OK;
        } else if (token != FDT_NOP) {
            return RK3588_RAM_BAD_FDT;
        }
    }
    return RK3588_RAM_BAD_FDT;
}

static uint64_t round_up_page(uint64_t v) {
    if (v > ~0ULL - (RK3588_PAGE_SIZE - 1u)) return ~0ULL;
    return (v + (RK3588_PAGE_SIZE - 1u)) & ~(RK3588_PAGE_SIZE - 1u);
}

/* Highest contiguous RAM address reachable starting from `at` across touching banks. */
static uint64_t covered_to(const struct fdt_found *f, uint64_t at) {
    for (uint32_t pass = 0; pass < f->bank_count; ++pass) {
        for (uint32_t i = 0; i < f->bank_count; ++i) {
            if (f->banks[i].start <= at && f->banks[i].end > at) at = f->banks[i].end;
        }
    }
    return at;
}

static int hits_reserved(const struct fdt_found *f, uint64_t lo, uint64_t hi) {
    for (uint32_t i = 0; i < f->reserved_count; ++i) {
        const uint64_t r_lo = f->reserved[i].start & ~(RK3588_PAGE_SIZE - 1u);
        const uint64_t r_hi = round_up_page(f->reserved[i].end);
        if (ranges_overlap(lo, hi, r_lo, r_hi)) return 1;
    }
    return 0;
}

static int plan_valid(const struct rk3588_ram_plan *p) {
    if (!p || p->magic != RK3588_RAM_PLAN_MAGIC || p->has_ramdisk > 1u) return 0;
    if (p->el2_lo >= p->el2_hi || p->el2_protect_lo > p->el2_lo) return 0;
    if ((p->low_phys_base & (RK3588_PAGE_SIZE - 1u)) || (p->high_phys_base & (RK3588_PAGE_SIZE - 1u)))
        return 0;
    if (p->drivers_lo < p->el2_hi || p->low_phys_base <= p->drivers_lo ||
        p->high_phys_base <= p->low_phys_base)
        return 0;
    if ((p->high_phys_base - p->low_phys_base) % RK3588_BLOCK_ALIGN != 0u) return 0;
    if (p->packed_phys_base != p->low_phys_base) return 0;
    if (p->high_bank_base < RK3588_MMIO_HI || p->high_phys_base < p->high_bank_base) return 0;
    if (p->low_ram_ceiling <= p->low_phys_base || p->low_ram_ceiling > RK3588_MMIO_LO) return 0;
    if (p->min_mem_size == 0u || p->top_kd_off > p->min_mem_size || p->packed_mem_size < p->top_kd_off)
        return 0;
    if (p->dt_gpu && (p->min_mem_size > ~0ULL - RK3588_GPU_RESERVE || p->dt_bytes < 16 ||
                      p->dt_gpu > p->dt_bytes - 16 || (p->dt_gpu & 3u)))
        return 0;
    const int has_usb = (p->dt_usb_pcie != 0u) || (p->dt_usb_gic != 0u) || (p->usb_msi_base != 0u);
    if (has_usb && (!p->dt_usb_pcie || !p->dt_usb_gic || !p->usb_msi_base || p->dt_bytes < 8u ||
                    p->dt_usb_pcie > p->dt_bytes - 8u || (p->dt_usb_pcie & 3u) ||
                    p->dt_usb_gic > p->dt_bytes - 8u || (p->dt_usb_gic & 3u)))
        return 0;
    if (p->kernel_entry_off >= p->top_kd_off || p->tc_off >= p->top_kd_off) return 0;
    if ((p->dt_off & 3u) != 0u || p->dt_bytes < 32u || p->dt_off > p->top_kd_off ||
        p->dt_bytes > p->top_kd_off - p->dt_off)
        return 0;
    if ((p->ba_off & 7u) != 0u || p->ba_off > p->top_kd_off || p->top_kd_off - p->ba_off < 0x1000u) return 0;
    if (p->has_ramdisk && p->rd_off > p->top_kd_off) return 0;
    return 1;
}

static int try_window(const struct fdt_found *f, uint64_t bank_anchor, uint64_t phys_base, uint64_t ceiling,
                      uint64_t min_mem_size, uint64_t *out_bank_end, uint64_t *out_mem_size) {
    const uint64_t bank_end = covered_to(f, bank_anchor);
    if (bank_end <= phys_base) return 0;

    uint64_t usable_end = (ceiling != 0u && bank_end > ceiling) ? ceiling : bank_end;
    if (usable_end <= phys_base) return 0;

    /* Clamp usable_end below any firmware reservation inside [phys_base, usable_end). */
    for (uint32_t i = 0; i < f->reserved_count; ++i) {
        const uint64_t r_lo = f->reserved[i].start & ~(RK3588_PAGE_SIZE - 1u);
        const uint64_t r_hi = round_up_page(f->reserved[i].end);
        if (!ranges_overlap(phys_base, usable_end, r_lo, r_hi)) continue;
        if (r_lo <= phys_base) return 0;
        usable_end = r_lo;
    }

    usable_end &= ~(RK3588_PAGE_SIZE - 1u);
    if (usable_end <= phys_base || usable_end - phys_base < min_mem_size) return 0;

    *out_bank_end = bank_end;
    *out_mem_size = usable_end - phys_base;
    return 1;
}

int rk3588_ram_select(const struct rk3588_ram_plan *plan, const uint8_t *fdt, uint64_t fdt_max_bytes,
                      uint64_t image_base, uint64_t image_bytes, struct rk3588_ram_choice *out) {
    if (!plan_valid(plan) || !out) return RK3588_RAM_BAD_PACKED_LAYOUT;
    if (!fdt || ((uintptr_t)fdt & 7u) != 0u) return RK3588_RAM_NO_FDT;

    struct fdt_found f;
    f.bank_count = 0;
    f.reserved_count = 0;
    f.root_addr_cells = 0;
    f.root_size_cells = 0;
    f.rsv_addr_cells = 0;
    f.rsv_size_cells = 0;
    f.has_rsv_children = 0;

    const int err = parse_fdt(fdt, fdt_max_bytes, &f);
    if (err != RK3588_RAM_OK) return err;
    if (f.bank_count == 0u) return RK3588_RAM_NO_MEMORY;

    /* Reject overlapping /memory banks or any bank entering the RK3588 MMIO window. */
    for (uint32_t i = 0; i < f.bank_count; ++i) {
        if (f.banks[i].end > MAX_BANK_END) return RK3588_RAM_BANK_TOO_HIGH;
        if (ranges_overlap(f.banks[i].start, f.banks[i].end, RK3588_MMIO_LO, RK3588_MMIO_HI))
            return RK3588_RAM_OVERLAP_BANKS;
        for (uint32_t j = i + 1u; j < f.bank_count; ++j) {
            if (ranges_overlap(f.banks[i].start, f.banks[i].end, f.banks[j].start, f.banks[j].end))
                return RK3588_RAM_OVERLAP_BANKS;
        }
    }

    /* The EL2 stub and the drivers' memory stay below 4 GiB on all board sizes. */
    if (covered_to(&f, plan->el2_lo) < plan->low_phys_base || hits_reserved(&f, plan->el2_lo, plan->el2_hi) ||
        hits_reserved(&f, plan->drivers_lo, plan->low_phys_base))
        return RK3588_RAM_EL2_UNCOVERED;

    /* Prefer the high bank starting at 0x100000000 (8/16/32 GB); if it does not fit, try the low bank. */
    uint64_t phys_base = 0;
    uint64_t bank_end = 0;
    uint64_t mem_size = 0;
    uint32_t is_high = 0;

    const uint64_t reserve = plan->dt_gpu ? RK3588_GPU_RESERVE : 0;
    const uint64_t needed = plan->min_mem_size + reserve;
    if (try_window(&f, plan->high_bank_base, plan->high_phys_base, 0u, needed, &bank_end, &mem_size)) {
        is_high = 1u;
        phys_base = plan->high_phys_base;
    } else if (try_window(&f, plan->low_phys_base, plan->low_phys_base, plan->low_ram_ceiling, needed,
                          &bank_end, &mem_size)) {
        is_high = 0u;
        phys_base = plan->low_phys_base;
    } else {
        return RK3588_RAM_TOO_LITTLE;
    }

    /* Check loaded image overlap against both EL2 and the chosen kernel window before any write. */
    if (image_bytes == 0u || image_bytes > ~0ULL - image_base) return RK3588_RAM_IMAGE_OVERLAP;
    const uint64_t image_end = image_base + image_bytes;
    if (ranges_overlap(image_base, image_end, plan->el2_protect_lo, plan->el2_hi) ||
        ranges_overlap(image_base, image_end, plan->drivers_lo, plan->low_phys_base) ||
        ranges_overlap(image_base, image_end, phys_base, phys_base + mem_size))
        return RK3588_RAM_IMAGE_OVERLAP;

    out->phys_base = phys_base;
    /* Reserve only after testing overlap with the entire selected window. */
    out->mem_size = mem_size - reserve;
    out->delta = phys_base - plan->packed_phys_base;
    out->kernel_entry_pa = phys_base + plan->kernel_entry_off;
    out->boot_args_pa = phys_base + plan->ba_off;
    out->dt_pa = phys_base + plan->dt_off;
    out->bank_end = bank_end;
    out->is_high = is_high;
    out->reserved_pad = 0u;
    return RK3588_RAM_OK;
}

static uint64_t dt_read64(volatile uint8_t *dt, uint64_t off) {
    const volatile uint32_t *p = (const volatile uint32_t *)(dt + off);
    const uint64_t lo = p[0];
    return lo | ((uint64_t)p[1] << 32);
}

static void dt_write64(volatile uint8_t *dt, uint64_t off, uint64_t value) {
    volatile uint32_t *p = (volatile uint32_t *)(dt + off);
    p[0] = (uint32_t)value;
    p[1] = (uint32_t)(value >> 32);
}

static int offset_ok(uint64_t off, uint64_t width, uint64_t total) {
    return (off & 3u) == 0u && width <= total && off <= total - width;
}

static int check_or_write(const struct rk3588_ram_plan *p, volatile uint8_t *dt, volatile uint64_t *ba,
                          uint64_t phys_base, uint64_t mem_size, int write) {
    const uint64_t top_kd = phys_base + p->top_kd_off;
    const uint64_t tc_pa = phys_base + p->tc_off;
    const uint64_t rd_pa = phys_base + p->rd_off;
    if (!write) {
        if (ba[1] != p->virt_base || ba[2] != phys_base || ba[3] != mem_size || ba[4] != top_kd ||
            ba[0x478 / 8] != mem_size)
            return 0;
        if (dt_read64(dt, p->dt_dram_base) != phys_base || dt_read64(dt, p->dt_dram_size) != mem_size ||
            dt_read64(dt, p->dt_memory) != phys_base || dt_read64(dt, p->dt_memory + 8u) != mem_size ||
            dt_read64(dt, p->dt_trustcache) != tc_pa)
            return 0;
        if (p->has_ramdisk && dt_read64(dt, p->dt_ramdisk) != rd_pa) return 0;
        if (p->dt_usb_pcie) {
            if (p->usb_msi_base > ~0ULL - phys_base) return 0;
            const uint64_t msi = p->usb_msi_base + phys_base;
            if (dt_read64(dt, p->dt_usb_pcie) != msi || dt_read64(dt, p->dt_usb_gic) != msi) return 0;
        }
        return 1;
    }
    ba[2] = phys_base;
    ba[3] = mem_size;
    ba[4] = top_kd;
    ba[0x478 / 8] = mem_size;
    dt_write64(dt, p->dt_dram_base, phys_base);
    dt_write64(dt, p->dt_dram_size, mem_size);
    dt_write64(dt, p->dt_memory, phys_base);
    dt_write64(dt, p->dt_memory + 8u, mem_size);
    dt_write64(dt, p->dt_trustcache, tc_pa);
    if (p->has_ramdisk) dt_write64(dt, p->dt_ramdisk, rd_pa);
    if (p->dt_usb_pcie) {
        if (p->usb_msi_base > ~0ULL - phys_base) return 0;
        const uint64_t msi = p->usb_msi_base + phys_base;
        dt_write64(dt, p->dt_usb_pcie, msi);
        dt_write64(dt, p->dt_usb_gic, msi);
    }
    return check_or_write(p, dt, ba, phys_base, mem_size, 0);
}

int rk3588_ram_patch(const struct rk3588_ram_plan *plan, const struct rk3588_ram_choice *choice,
                     volatile uint8_t *dt_mem, volatile uint64_t *ba_mem) {
    if (!plan_valid(plan) || !choice || !dt_mem || !ba_mem) return RK3588_RAM_BAD_PACKED_LAYOUT;
    if (!offset_ok(plan->dt_dram_base, 8u, plan->dt_bytes) ||
        !offset_ok(plan->dt_dram_size, 8u, plan->dt_bytes) ||
        !offset_ok(plan->dt_memory, 16u, plan->dt_bytes) ||
        !offset_ok(plan->dt_trustcache, 16u, plan->dt_bytes))
        return RK3588_RAM_BAD_PACKED_LAYOUT;
    if (plan->has_ramdisk && !offset_ok(plan->dt_ramdisk, 16u, plan->dt_bytes))
        return RK3588_RAM_BAD_PACKED_LAYOUT;
    if (plan->dt_usb_pcie && (!offset_ok(plan->dt_usb_pcie, 8u, plan->dt_bytes) ||
                              !offset_ok(plan->dt_usb_gic, 8u, plan->dt_bytes)))
        return RK3588_RAM_BAD_PACKED_LAYOUT;
    if (plan->dt_gpu &&
        (dt_read64(dt_mem, plan->dt_gpu) || dt_read64(dt_mem, plan->dt_gpu + 8) ||
         choice->phys_base > choice->bank_end || choice->mem_size > choice->bank_end - choice->phys_base ||
         choice->bank_end - choice->phys_base - choice->mem_size < RK3588_GPU_RESERVE))
        return RK3588_RAM_BAD_PACKED_LAYOUT;
    if (!check_or_write(plan, dt_mem, ba_mem, plan->packed_phys_base, plan->packed_mem_size, 0))
        return RK3588_RAM_BAD_PACKED_LAYOUT;
    if (!check_or_write(plan, dt_mem, ba_mem, choice->phys_base, choice->mem_size, 1))
        return RK3588_RAM_BAD_PACKED_LAYOUT;
    if (plan->dt_gpu) {
        dt_write64(dt_mem, plan->dt_gpu, choice->phys_base + choice->mem_size);
        dt_write64(dt_mem, plan->dt_gpu + 8, RK3588_GPU_RESERVE);
    }
    return RK3588_RAM_OK;
}

const char *rk3588_ram_error_text(int err) {
    switch (err) {
    case RK3588_RAM_OK:
        return "ok";
    case RK3588_RAM_NO_FDT:
        return "missing or misaligned firmware device tree (pass it to booti)";
    case RK3588_RAM_BAD_FDT:
        return "damaged or unsupported firmware device tree";
    case RK3588_RAM_NO_MEMORY:
        return "firmware device tree lists no enabled /memory bank";
    case RK3588_RAM_BANK_TOO_HIGH:
        return "firmware device tree lists RAM beyond the 36 GiB address limit";
    case RK3588_RAM_OVERLAP_BANKS:
        return "firmware device tree has overlapping /memory banks or RAM inside MMIO";
    case RK3588_RAM_BAD_RESERVED:
        return "damaged /reserved-memory in firmware device tree";
    case RK3588_RAM_EL2_UNCOVERED:
        return "no free RAM for the EL2 stub and the drivers below 4 GiB";
    case RK3588_RAM_TOO_LITTLE:
        return "too little contiguous RAM after firmware reservations";
    case RK3588_RAM_IMAGE_OVERLAP:
        return "the image lies where something has to go: load it lower, for example at ${kernel_addr_r}";
    case RK3588_RAM_BAD_PACKED_LAYOUT:
        return "copied boot_args or Apple device tree does not match the packed layout";
    default:
        return "unknown RAM detection error";
    }
}
