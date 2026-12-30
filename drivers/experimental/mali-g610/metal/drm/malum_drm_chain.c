/* SPDX-License-Identifier: MIT */
#include "malum_drm_chain.h"

#include <string.h>

#include "malum_drm_internal.h"

/* Mesa allocates from 32 MB up (PAN_VA_USER_START in pan_device.h), so these addresses are never its own. */
#define CHAIN_VA 0x1000000ull
#define CHAIN_BYTES 16384u
#define DONE_AT 12288u

/* Mesa's streams expect nothing in registers from the one before (pan_csf.c sets up each batch anew), and the
 * kernel keeps the last four of the 96 for its own call (g610_stream.hpp). */
enum { REG_ADDRESS = 88, REG_VALUE = 90 };

/* A 64-bit sync object of the command stream frontend. */
struct done {
    uint64_t value;
    uint32_t error, unused;
};
#define CLOCK_AT (DONE_AT + MALUM_DRM_CHAIN_MAX * sizeof(struct done))
#define WORDS_PER_STREAM 17u
_Static_assert(MALUM_DRM_CHAIN_MAX *WORDS_PER_STREAM * 8u <= DONE_AT, "the calls fit");
_Static_assert(CLOCK_AT + sizeof(uint64_t) <= CHAIN_BYTES, "the notes and the clock fit");

/* Encodings from Mesa's src/panfrost/genxml/v10.xml. */
static uint64_t op(uint64_t code) {
    return code << 56;
}
static uint64_t move48(unsigned reg, uint64_t value) {
    return op(1u) | (uint64_t)reg << 48 | (value & 0xFFFFFFFFFFFFull);
}
static uint64_t move32(unsigned reg, uint32_t value) {
    return op(2u) | (uint64_t)reg << 48 | value;
}
static uint64_t wait_slot0(void) {
    return op(3u) | 1ull << 16;
}
static uint64_t add32(unsigned reg, uint32_t value) {
    return op(16u) | (uint64_t)reg << 48 | (uint64_t)reg << 40 | value;
}
static uint64_t load32(unsigned reg, unsigned address) {
    return op(20u) | (uint64_t)reg << 48 | (uint64_t)address << 40 | 1u << 16;
}
/* Skips `count` instructions if the register is greater than 0, as a signed number. */
static uint64_t skip_if_greater(unsigned reg, unsigned count) {
    return op(22u) | (uint64_t)reg << 40 | 1u << 28 | count;
}
static uint64_t store_timestamp(unsigned address) {
    return op(40u) | (uint64_t)address << 40;
}
static uint64_t call(unsigned address, unsigned length) {
    return op(32u) | (uint64_t)address << 40 | (uint64_t)length << 32;
}
/* Shader cores: write back and drop the load/store cache, drop the read-only ones. All of them share the L2. */
static uint64_t flush_core_caches(unsigned flush_id) {
    return op(36u) | (uint64_t)flush_id << 40 | 2u << 8 | 3u << 4;
}
/* Scope 2 is the group's own, which raises no interrupt. Bit 0 hands on the error of an earlier instruction. */
static uint64_t sync_set64(unsigned address, unsigned value) {
    return op(52u) | (uint64_t)address << 40 | (uint64_t)value << 32 | 2u << 1 | 1u;
}

static struct done *notes(const struct malum_drm_chain *chain) {
    return (struct done *)((uint8_t *)chain->cpu + DONE_AT);
}

bool malum_drm_chain_open(struct malum_drm_chain *chain, io_connect_t conn, unsigned slot) {
    const uint64_t in[2] = {CHAIN_BYTES, MALUM_MALI_BO_UNMAPPED | MALUM_MALI_BO_WC};
    uint64_t out[3] = {0};
    uint32_t count = 3u;
    memset(chain, 0, sizeof(*chain));
    if (malum_drm_call_scalar(conn, MALUM_MALI_BO_ALLOC, in, 2u, out, &count) || !out[0]) return false;
    chain->handle = (uint32_t)out[0];
    mach_vm_address_t at = 0u;
    mach_vm_size_t size = 0u;
    if (!malum_bo_map(conn, chain->handle, kIOMapAnywhere | kIOMapWriteCombineCache, &at, &size)) {
        chain->cpu = (uint64_t *)(uintptr_t)at;
        /* Uncached for the GPU too: after a fault nothing would flush the notes out of its caches. */
        const MalumMaliVmBind bind = {.bo_handle = chain->handle,
                                      .flags = MALUM_MALI_BIND_NOEXEC | MALUM_MALI_BIND_UNCACHED,
                                      .gpu_va = CHAIN_VA + (uint64_t)slot * CHAIN_BYTES,
                                      .size_bytes = CHAIN_BYTES};
        if (size >= CHAIN_BYTES &&
            !malum_drm_call_struct(conn, MALUM_MALI_VM_BIND, &bind, sizeof(bind), NULL, NULL)) {
            chain->va = bind.gpu_va;
            return true;
        }
    }
    malum_drm_chain_close(chain, conn);
    return false;
}

void malum_drm_chain_close(struct malum_drm_chain *chain, io_connect_t conn) {
    if (!chain->handle) return;
    if (chain->va) (void)malum_drm_unmap(chain->va, CHAIN_BYTES);
    if (chain->cpu) (void)malum_bo_unmap(conn, chain->handle, 0);
    const uint64_t handle = chain->handle;
    (void)malum_drm_call_scalar(conn, MALUM_MALI_BO_FREE, &handle, 1u, NULL, NULL);
    memset(chain, 0, sizeof(*chain));
}

/* The GPU's timestamp is the CPU's counter, see DRM_PANTHOR_DEV_QUERY_TIMESTAMP_INFO. */
static uint64_t latest_start(void) {
    uint64_t now, hz;
    __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(now));
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(hz));
    return now + hz * MALUM_DRM_CHAIN_START_US / 1000000u;
}

struct malum_drm_stream malum_drm_chain_write(struct malum_drm_chain *chain,
                                              const struct malum_drm_stream *streams, unsigned count) {
    uint64_t *w = chain->cpu, *late[MALUM_DRM_CHAIN_MAX];
    const uint32_t limit = (uint32_t)latest_start();
    for (unsigned i = 0u; i < count; ++i) {
        notes(chain)[i] = (struct done){0};
        if (i) {
            *w++ = move48(REG_ADDRESS, chain->va + CLOCK_AT);
            *w++ = store_timestamp(REG_ADDRESS);
            *w++ = wait_slot0();
            *w++ = load32(REG_VALUE, REG_ADDRESS); /* the low half: 89 s at 24 MHz */
            *w++ = wait_slot0();
            *w++ = add32(REG_VALUE, 0u - limit);
            late[i] = w++;
            /* The kernel does this before the first one. */
            *w++ = move32(REG_VALUE, 0u);
            *w++ = flush_core_caches(REG_VALUE);
            *w++ = wait_slot0();
        }
        *w++ = move48(REG_ADDRESS, streams[i].va);
        *w++ = move32(REG_VALUE, streams[i].size);
        *w++ = call(REG_ADDRESS, REG_VALUE); /* Mesa ends a stream with a wait for all it started */
        *w++ = move48(REG_ADDRESS, chain->va + DONE_AT + i * sizeof(struct done));
        *w++ = move32(REG_VALUE, 1u);
        *w++ = move32(REG_VALUE + 1u, 0u);
        *w++ = sync_set64(REG_ADDRESS, REG_VALUE);
    }
    for (unsigned i = 1u; i < count; ++i)
        *late[i] = skip_if_greater(REG_VALUE, (unsigned)(w - late[i] - 1));
    __asm__ volatile("dsb sy" ::: "memory");
    return (struct malum_drm_stream){chain->va, (uint32_t)((uint8_t *)w - (uint8_t *)chain->cpu)};
}

unsigned malum_drm_chain_finished(const struct malum_drm_chain *chain, unsigned count) {
    unsigned n = 0u;
    while (n < count) {
        const volatile struct done *d = &notes(chain)[n];
        if (d->value != 1u || d->error) break;
        ++n;
    }
    return n;
}
