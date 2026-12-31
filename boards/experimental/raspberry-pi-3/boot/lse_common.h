/* SPDX-License-Identifier: MIT */
/* Pure ARMv8.0-A LSE atomic primitives shared between EL1 (lse_el1.c) and EL0 Tier 3 (malum_el1_shim.c). */
#ifndef MALUM_PI3_LSE_COMMON_H
#define MALUM_PI3_LSE_COMMON_H

#include <stdint.h>

static inline uint64_t lse_compute_op(uint32_t opc, uint32_t bytes, uint64_t old_v, uint64_t op_v) {
    uint32_t up = 64u - 8u * bytes;
    uint64_t x = old_v << up, y = op_v << up;
    switch (opc) {
    case 0u:
        return old_v + op_v;
    case 1u:
        return old_v & ~op_v;
    case 2u:
        return old_v ^ op_v;
    case 3u:
        return old_v | op_v;
    case 4u:
        return ((int64_t)x > (int64_t)y) ? old_v : op_v;
    case 5u:
        return ((int64_t)x < (int64_t)y) ? old_v : op_v;
    case 6u:
        return (x > y) ? old_v : op_v;
    case 7u:
        return (x < y) ? old_v : op_v;
    default:
        return op_v; /* SWP */
    }
}

static inline uint64_t lse_unaligned_read(volatile const uint8_t *p0, volatile const uint8_t *p1,
                                          uint32_t len0, uint32_t bytes) {
    uint64_t v = 0;
    for (uint32_t i = 0; i < bytes; ++i) {
        volatile const uint8_t *p = (i < len0) ? (p0 + i) : (p1 + (i - len0));
        v |= (uint64_t)*p << (8u * i);
    }
    return v;
}

static inline void lse_unaligned_write(volatile uint8_t *p0, volatile uint8_t *p1, uint32_t len0,
                                       uint32_t bytes, uint64_t v) {
    for (uint32_t i = 0; i < bytes; ++i) {
        volatile uint8_t *p = (i < len0) ? (p0 + i) : (p1 + (i - len0));
        *p = (uint8_t)(v >> (8u * i));
    }
}

static inline int pi3_lse_cas_aligned_try(volatile void *addr, uint32_t bytes, uint64_t cmp_v, uint64_t new_v,
                                          uint64_t *old_out, uint32_t max_tries) {
    uint32_t tries = 0;
    if (bytes == 1u) {
        uint32_t old_v, tmp;
        for (;;) {
            __asm__ volatile("ldaxrb %w0, [%1]" : "=&r"(old_v) : "r"(addr) : "memory");
            if ((uint8_t)old_v != (uint8_t)cmp_v) {
                __asm__ volatile("clrex\ndmb ish" ::: "memory");
                *old_out = (uint64_t)(uint8_t)old_v;
                return 1;
            }
            __asm__ volatile("stlxrb %w0, %w1, [%2]"
                             : "=&r"(tmp)
                             : "r"((uint32_t)(uint8_t)new_v), "r"(addr)
                             : "memory");
            if (tmp == 0u) {
                __asm__ volatile("dmb ish" ::: "memory");
                *old_out = (uint64_t)(uint8_t)old_v;
                return 1;
            }
            if (max_tries && ++tries >= max_tries) return 0;
        }
    }
    if (bytes == 2u) {
        uint32_t old_v, tmp;
        for (;;) {
            __asm__ volatile("ldaxrh %w0, [%1]" : "=&r"(old_v) : "r"(addr) : "memory");
            if ((uint16_t)old_v != (uint16_t)cmp_v) {
                __asm__ volatile("clrex\ndmb ish" ::: "memory");
                *old_out = (uint64_t)(uint16_t)old_v;
                return 1;
            }
            __asm__ volatile("stlxrh %w0, %w1, [%2]"
                             : "=&r"(tmp)
                             : "r"((uint32_t)(uint16_t)new_v), "r"(addr)
                             : "memory");
            if (tmp == 0u) {
                __asm__ volatile("dmb ish" ::: "memory");
                *old_out = (uint64_t)(uint16_t)old_v;
                return 1;
            }
            if (max_tries && ++tries >= max_tries) return 0;
        }
    }
    if (bytes == 4u) {
        uint32_t old_v, tmp;
        for (;;) {
            __asm__ volatile("ldaxr %w0, [%1]" : "=&r"(old_v) : "r"(addr) : "memory");
            if (old_v != (uint32_t)cmp_v) {
                __asm__ volatile("clrex\ndmb ish" ::: "memory");
                *old_out = (uint64_t)old_v;
                return 1;
            }
            __asm__ volatile("stlxr %w0, %w1, [%2]"
                             : "=&r"(tmp)
                             : "r"((uint32_t)new_v), "r"(addr)
                             : "memory");
            if (tmp == 0u) {
                __asm__ volatile("dmb ish" ::: "memory");
                *old_out = (uint64_t)old_v;
                return 1;
            }
            if (max_tries && ++tries >= max_tries) return 0;
        }
    }
    uint64_t old_v;
    uint32_t tmp;
    for (;;) {
        __asm__ volatile("ldaxr %0, [%1]" : "=&r"(old_v) : "r"(addr) : "memory");
        if (old_v != cmp_v) {
            __asm__ volatile("clrex\ndmb ish" ::: "memory");
            *old_out = old_v;
            return 1;
        }
        __asm__ volatile("stlxr %w0, %1, [%2]" : "=&r"(tmp) : "r"(new_v), "r"(addr) : "memory");
        if (tmp == 0u) {
            __asm__ volatile("dmb ish" ::: "memory");
            *old_out = old_v;
            return 1;
        }
        if (max_tries && ++tries >= max_tries) return 0;
    }
}

static inline uint64_t pi3_lse_cas_aligned(volatile void *addr, uint32_t bytes, uint64_t cmp_v,
                                           uint64_t new_v) {
    uint64_t old_v = 0;
    (void)pi3_lse_cas_aligned_try(addr, bytes, cmp_v, new_v, &old_v, 0u);
    return old_v;
}

static inline int pi3_lse_casp_aligned_try(volatile void *addr, uint32_t reg_bytes, uint64_t cmp0,
                                           uint64_t cmp1, uint64_t new0, uint64_t new1, uint64_t *old0_out,
                                           uint64_t *old1_out, uint32_t max_tries) {
    uint32_t tries = 0, tmp;
    if (reg_bytes == 4u) {
        uint32_t o0, o1;
        for (;;) {
            __asm__ volatile("ldaxp %w0, %w1, [%2]" : "=&r"(o0), "=&r"(o1) : "r"(addr) : "memory");
            if (o0 != (uint32_t)cmp0 || o1 != (uint32_t)cmp1) {
                __asm__ volatile("clrex\ndmb ish" ::: "memory");
                *old0_out = (uint64_t)o0;
                *old1_out = (uint64_t)o1;
                return 1;
            }
            __asm__ volatile("stlxp %w0, %w1, %w2, [%3]"
                             : "=&r"(tmp)
                             : "r"((uint32_t)new0), "r"((uint32_t)new1), "r"(addr)
                             : "memory");
            if (tmp == 0u) {
                __asm__ volatile("dmb ish" ::: "memory");
                *old0_out = (uint64_t)o0;
                *old1_out = (uint64_t)o1;
                return 1;
            }
            if (max_tries && ++tries >= max_tries) return 0;
        }
    }
    uint64_t o0, o1;
    for (;;) {
        __asm__ volatile("ldaxp %0, %1, [%2]" : "=&r"(o0), "=&r"(o1) : "r"(addr) : "memory");
        if (o0 != cmp0 || o1 != cmp1) {
            __asm__ volatile("clrex\ndmb ish" ::: "memory");
            *old0_out = o0;
            *old1_out = o1;
            return 1;
        }
        __asm__ volatile("stlxp %w0, %1, %2, [%3]" : "=&r"(tmp) : "r"(new0), "r"(new1), "r"(addr) : "memory");
        if (tmp == 0u) {
            __asm__ volatile("dmb ish" ::: "memory");
            *old0_out = o0;
            *old1_out = o1;
            return 1;
        }
        if (max_tries && ++tries >= max_tries) return 0;
    }
}

static inline void pi3_lse_casp_aligned(volatile void *addr, uint32_t reg_bytes, uint64_t cmp0, uint64_t cmp1,
                                        uint64_t new0, uint64_t new1, uint64_t *old0_out,
                                        uint64_t *old1_out) {
    (void)pi3_lse_casp_aligned_try(addr, reg_bytes, cmp0, cmp1, new0, new1, old0_out, old1_out, 0u);
}

static inline int pi3_lse_rmw_aligned_try(volatile void *addr, uint32_t bytes, uint32_t opc, uint64_t op_v,
                                          uint64_t *old_out, uint32_t max_tries) {
    uint32_t tries = 0, tmp;
    if (bytes == 1u) {
        uint32_t old_v;
        for (;;) {
            __asm__ volatile("ldaxrb %w0, [%1]" : "=&r"(old_v) : "r"(addr) : "memory");
            uint8_t neu = (uint8_t)lse_compute_op(opc, 1u, (uint64_t)(uint8_t)old_v, op_v);
            __asm__ volatile("stlxrb %w0, %w1, [%2]" : "=&r"(tmp) : "r"((uint32_t)neu), "r"(addr) : "memory");
            if (tmp == 0u) {
                __asm__ volatile("dmb ish" ::: "memory");
                *old_out = (uint64_t)(uint8_t)old_v;
                return 1;
            }
            if (max_tries && ++tries >= max_tries) return 0;
        }
    }
    if (bytes == 2u) {
        uint32_t old_v;
        for (;;) {
            __asm__ volatile("ldaxrh %w0, [%1]" : "=&r"(old_v) : "r"(addr) : "memory");
            uint16_t neu = (uint16_t)lse_compute_op(opc, 2u, (uint64_t)(uint16_t)old_v, op_v);
            __asm__ volatile("stlxrh %w0, %w1, [%2]" : "=&r"(tmp) : "r"((uint32_t)neu), "r"(addr) : "memory");
            if (tmp == 0u) {
                __asm__ volatile("dmb ish" ::: "memory");
                *old_out = (uint64_t)(uint16_t)old_v;
                return 1;
            }
            if (max_tries && ++tries >= max_tries) return 0;
        }
    }
    if (bytes == 4u) {
        uint32_t old_v;
        for (;;) {
            __asm__ volatile("ldaxr %w0, [%1]" : "=&r"(old_v) : "r"(addr) : "memory");
            uint32_t neu = (uint32_t)lse_compute_op(opc, 4u, (uint64_t)old_v, op_v);
            __asm__ volatile("stlxr %w0, %w1, [%2]" : "=&r"(tmp) : "r"(neu), "r"(addr) : "memory");
            if (tmp == 0u) {
                __asm__ volatile("dmb ish" ::: "memory");
                *old_out = (uint64_t)old_v;
                return 1;
            }
            if (max_tries && ++tries >= max_tries) return 0;
        }
    }
    uint64_t old_v;
    for (;;) {
        __asm__ volatile("ldaxr %0, [%1]" : "=&r"(old_v) : "r"(addr) : "memory");
        uint64_t neu = lse_compute_op(opc, 8u, old_v, op_v);
        __asm__ volatile("stlxr %w0, %1, [%2]" : "=&r"(tmp) : "r"(neu), "r"(addr) : "memory");
        if (tmp == 0u) {
            __asm__ volatile("dmb ish" ::: "memory");
            *old_out = old_v;
            return 1;
        }
        if (max_tries && ++tries >= max_tries) return 0;
    }
}

static inline uint64_t pi3_lse_rmw_aligned(volatile void *addr, uint32_t bytes, uint32_t opc, uint64_t op_v) {
    uint64_t old_v = 0;
    (void)pi3_lse_rmw_aligned_try(addr, bytes, opc, op_v, &old_v, 0u);
    return old_v;
}

static inline uint64_t pi3_lse_cas_split(volatile void *p0, volatile void *p1, uint32_t len0, uint32_t bytes,
                                         uint64_t cmp_v, uint64_t new_v) {
    if (len0 >= bytes && (((uintptr_t)p0 & (bytes - 1u)) == 0u)) {
        return pi3_lse_cas_aligned(p0, bytes, cmp_v, new_v);
    }
    uint64_t daif;
    __asm__ volatile("mrs %0, daif\nmsr daifset, #0xf" : "=r"(daif)::"memory");
    __asm__ volatile("dmb ish" ::: "memory");
    uint64_t mask = (bytes == 8u) ? ~0ULL : ((1ULL << (8u * bytes)) - 1ULL);
    uint64_t old_v =
        lse_unaligned_read((volatile const uint8_t *)p0, (volatile const uint8_t *)p1, len0, bytes);
    if ((old_v & mask) == (cmp_v & mask)) {
        lse_unaligned_write((volatile uint8_t *)p0, (volatile uint8_t *)p1, len0, bytes, new_v);
        __asm__ volatile("dmb ish" ::: "memory");
    }
    __asm__ volatile("msr daif, %0" ::"r"(daif) : "memory");
    return old_v & mask;
}

static inline uint64_t pi3_lse_rmw_split(volatile void *p0, volatile void *p1, uint32_t len0, uint32_t bytes,
                                         uint32_t opc, uint64_t op_v) {
    if (len0 >= bytes && (((uintptr_t)p0 & (bytes - 1u)) == 0u)) {
        return pi3_lse_rmw_aligned(p0, bytes, opc, op_v);
    }
    uint64_t daif;
    __asm__ volatile("mrs %0, daif\nmsr daifset, #0xf" : "=r"(daif)::"memory");
    __asm__ volatile("dmb ish" ::: "memory");
    uint64_t mask = (bytes == 8u) ? ~0ULL : ((1ULL << (8u * bytes)) - 1ULL);
    uint64_t old_v =
        lse_unaligned_read((volatile const uint8_t *)p0, (volatile const uint8_t *)p1, len0, bytes);
    uint64_t neu = lse_compute_op(opc, bytes, old_v, op_v) & mask;
    lse_unaligned_write((volatile uint8_t *)p0, (volatile uint8_t *)p1, len0, bytes, neu);
    __asm__ volatile("dmb ish" ::: "memory");
    __asm__ volatile("msr daif, %0" ::"r"(daif) : "memory");
    return old_v & mask;
}

static inline void pi3_lse_casp_split(volatile void *p0, volatile void *p1, uint32_t len0, uint32_t reg_bytes,
                                      uint64_t cmp0, uint64_t cmp1, uint64_t new0, uint64_t new1,
                                      uint64_t *old0_out, uint64_t *old1_out) {
    uint32_t total = reg_bytes * 2u;
    if (len0 >= total && (((uintptr_t)p0 & (total - 1u)) == 0u)) {
        pi3_lse_casp_aligned(p0, reg_bytes, cmp0, cmp1, new0, new1, old0_out, old1_out);
        return;
    }
    uint64_t daif;
    __asm__ volatile("mrs %0, daif\nmsr daifset, #0xf" : "=r"(daif)::"memory");
    __asm__ volatile("dmb ish" ::: "memory");
    uint64_t o0 =
        lse_unaligned_read((volatile const uint8_t *)p0, (volatile const uint8_t *)p1, len0, reg_bytes);
    uint32_t off1 = reg_bytes;
    volatile uint8_t *q0 =
        (off1 < len0) ? ((volatile uint8_t *)p0 + off1) : ((volatile uint8_t *)p1 + (off1 - len0));
    uint32_t qlen0 = (off1 < len0) ? (len0 - off1) : total;
    uint64_t o1 = lse_unaligned_read(q0, (volatile const uint8_t *)p1, qlen0, reg_bytes);
    uint64_t mask = (reg_bytes == 8u) ? ~0ULL : 0xffffffffULL;
    if ((o0 & mask) == (cmp0 & mask) && (o1 & mask) == (cmp1 & mask)) {
        lse_unaligned_write((volatile uint8_t *)p0, (volatile uint8_t *)p1, len0, reg_bytes, new0);
        lse_unaligned_write(q0, (volatile uint8_t *)p1, qlen0, reg_bytes, new1);
        __asm__ volatile("dmb ish" ::: "memory");
    }
    __asm__ volatile("msr daif, %0" ::"r"(daif) : "memory");
    *old0_out = o0 & mask;
    *old1_out = o1 & mask;
}

#endif