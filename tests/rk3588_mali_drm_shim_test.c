/* SPDX-License-Identifier: MIT */
/* Host unit test exercising our real Panthor libdrm shim (malum_drm_mali.c + malum_drm_sync.c)
 * against a mock IOKit user-client boundary speaking rk3588_mali_uapi.h.
 *
 * Verifies:
 *   - malum_drm_open_conn / drmGetVersion (panthor 1.7) / drmGetCap / DEV_QUERY
 *   - BO_CREATE (WB + WC) / BO_MMAP_OFFSET / malum_drm_mmap / munmap / drmCloseBufferHandle
 *   - External Metal BO wrapping (PRIME_EXT_TOKEN), refcount aliasing, BO_QUERY_INFO, never freed
 *   - One kernel call at a time per connection, as g610_client.hpp has it
 *   - VM_BIND (MAP + UNMAP + syncobj wait & signal)
 *   - TILER_HEAP_CREATE (with max_chunks clamp) / DESTROY
 *   - GROUP_CREATE / GROUP_SUBMIT async worker / binary & timeline syncobjs / sync_file / fatal fault
 *   - malum_drm_bo_sync / malum_drm_surface_writing / malum_drm_surfaces_wait
 */
#include <errno.h>
#include <mach/mach.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include <IOKit/IOKitLib.h>

#include "drm-uapi/panthor_drm.h"
#include "malum_drm_chain.h"
#include "malum_drm_internal.h"
#include "rk3588_mali_mock_chain.h"
#include "xf86drm.h"

#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            fprintf(stderr, "FAIL at %s:%d: %s (errno=%d)\n", __FILE__, __LINE__, #cond, errno);             \
            return 1;                                                                                        \
        }                                                                                                    \
    } while (0)

/* ---- Mock IOKit backend enforcing rk3588_mali_uapi.h contracts ---- */

#define MOCK_MAX_BO 128

struct mock_kbo {
    bool used;
    uint32_t handle;
    uint64_t size;
    void *mem;
    int mapped;
    bool closed;
};

static pthread_mutex_t g_mock_mu = PTHREAD_MUTEX_INITIALIZER;
static struct mock_kbo g_kbos[MOCK_MAX_BO];
static uint32_t g_next_kh = MALUM_MALI_BO_HANDLE_BASE;
static uint32_t g_next_heap_h = 1u;
static _Atomic uint32_t g_bo_allocs = 0, g_held_at = 0;
static _Atomic int g_hold_stream = 0; /* 1: the next stream waits for an allocation, -1: it waited in vain */
static _Atomic uint32_t g_bo_frees = 0;
static _Atomic uint32_t g_map_calls = 0;
static _Atomic uint32_t g_vm_binds = 0;
static _Atomic uint32_t g_vm_unbinds = 0;
static _Atomic uint32_t g_submits = 0;
static _Atomic uint32_t g_submits_at_unbind = 0;
static _Atomic uint32_t g_syncs = 0;
static _Atomic uint32_t g_surf_writes = 0;
static _Atomic uint32_t g_surf_waits = 0;
static _Atomic int short_alloc;
static _Atomic int fail_free, fail_unbind, fail_unmap;
static _Atomic uint64_t alloc_flags, sync_offset;
static _Atomic uint32_t wait_us, submitted_flush;
static _Atomic int g_fail_next_submit = 0;
static _Atomic uint32_t g_last_heap_max_chunks = 0;
static _Atomic int g_mock_other_version = 0;
static _Atomic uint32_t g_mock_abi_version = MALUM_MALI_ABI_VERSION;
static _Atomic uint32_t g_open_calls = 0;

static uint32_t mock_alloc_kbo(uint64_t sz) {
    sz = (sz + 16383ULL) & ~16383ULL;
    if (!sz) sz = 16384ULL;
    pthread_mutex_lock(&g_mock_mu);
    for (unsigned i = 0u; i < MOCK_MAX_BO; ++i) {
        if (!g_kbos[i].used) {
            void *p = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
            if (p == MAP_FAILED) {
                pthread_mutex_unlock(&g_mock_mu);
                return 0u;
            }
            g_kbos[i] = (struct mock_kbo){true, g_next_kh++, sz, p, 0, false};
            uint32_t h = g_kbos[i].handle;
            pthread_mutex_unlock(&g_mock_mu);
            atomic_fetch_add(&g_bo_allocs, 1u);
            return h;
        }
    }
    pthread_mutex_unlock(&g_mock_mu);
    return 0u;
}

static struct mock_kbo *mock_find_kbo_locked(uint32_t kh) {
    for (unsigned i = 0u; i < MOCK_MAX_BO; ++i) {
        if (g_kbos[i].used && g_kbos[i].handle == kh) return &g_kbos[i];
    }
    return NULL;
}

/* The buffer that malum_drm_chain.c writes its streams to, the only one that the GPU sees uncached. */
static _Atomic uint32_t chain_handle;
static _Atomic uint64_t chain_va, stream_ticks; /* how long each stream takes */
static _Atomic uint32_t streams_run, longest_us;
static uint64_t *chain_host(uint64_t va, uint32_t size) {
    pthread_mutex_lock(&g_mock_mu);
    const struct mock_kbo *b = mock_find_kbo_locked(chain_handle);
    uint8_t *at =
        b && va >= chain_va && va - chain_va + size <= b->size ? (uint8_t *)b->mem + (va - chain_va) : NULL;
    pthread_mutex_unlock(&g_mock_mu);
    return (uint64_t *)(void *)at;
}
static bool run_one(uint64_t va, uint32_t size) {
    (void)va, (void)size;
    streams_run++;
    mock_gpu_ticks += stream_ticks;
    return true;
}
static uint64_t ticks_per_s(void) {
    uint64_t hz;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(hz));
    return hz;
}

static kern_return_t mock_dispatch(uint32_t sel, const uint64_t *in_s, uint32_t in_sc, const void *in_st,
                                   size_t in_st_sz, uint64_t *out_s, uint32_t *out_sc, void *out_st,
                                   size_t *out_st_sz) {
    switch (sel) {
    case MALUM_MALI_GET_INFO: {
        if (!out_st || !out_st_sz || *out_st_sz < sizeof(MalumMaliInfo)) return kIOReturnBadArgument;
        MalumMaliInfo info;
        memset(&info, 0, sizeof(info));
        info.abi_version = atomic_load(&g_mock_abi_version);
        info.flags = MALUM_MALI_FLAG_ONLINE | MALUM_MALI_FLAG_FW_BOOTED | MALUM_MALI_FLAG_PANTHOR_VM;
        info.gpu_id = 0xa8670005u;
        info.csf_id = 0x10100100u;
        memcpy(out_st, &info, sizeof(info));
        *out_st_sz = sizeof(info);
        return KERN_SUCCESS;
    }
    case MALUM_MALI_GET_PANTHOR_INFO: {
        if (!out_st || !out_st_sz || *out_st_sz < sizeof(MalumMaliPanthorInfo)) return kIOReturnBadArgument;
        MalumMaliPanthorInfo info;
        memset(&info, 0, sizeof(info));
        info.gpu_id = 0xa8670005u;
        info.csf_id = 0x10100100u;
        info.l2_features = 0x07130206u;
        info.tiler_features = 0x00000809u;
        info.mem_features = 1u;
        info.mmu_features = 0x00002830u;
        info.max_threads = 256u;
        info.thread_max_workgroup_size = 1024u;
        info.thread_max_barrier_size = 1024u;
        info.as_present = 0xFFu;
        info.shader_present = 0x0Fu;
        info.l2_present = 1u;
        info.tiler_present = 1u;
        info.csg_slot_count = 8u;
        info.cs_slot_count = 8u;
        info.cs_reg_count = 96u;
        info.scoreboard_slot_count = 8u;
        info.unpreserved_cs_reg_count = 4u;
        info.user_va_range = 1ULL << 47;
        info.memory_bytes = 16ULL << 30;
        memcpy(out_st, &info, sizeof(info));
        *out_st_sz = sizeof(info);
        return KERN_SUCCESS;
    }
    case MALUM_MALI_BO_IMPORT_IOSURFACE:
    case MALUM_MALI_BO_ALLOC: {
        if (!in_s || in_sc != 2u || !out_s || !out_sc || *out_sc < 3u) return kIOReturnBadArgument;
        if (!(in_s[1] & MALUM_MALI_BO_UNMAPPED)) return kIOReturnUnsupported;
        const bool imported = sel == MALUM_MALI_BO_IMPORT_IOSURFACE;
        if (imported && in_s[1] != MALUM_MALI_BO_UNMAPPED) return kIOReturnBadArgument;
        alloc_flags = in_s[1];
        uint32_t kh = mock_alloc_kbo(imported ? 16384 : in_s[0]);
        if (!kh) return kIOReturnNoMemory;
        pthread_mutex_lock(&g_mock_mu);
        uint64_t sz = mock_find_kbo_locked(kh)->size;
        pthread_mutex_unlock(&g_mock_mu);
        out_s[0] = kh;
        out_s[1] = 0ULL;
        out_s[2] = sz;
        *out_sc = atomic_exchange(&short_alloc, 0) ? 1u : 3u;
        return KERN_SUCCESS;
    }
    case MALUM_MALI_BO_FREE: {
        if (atomic_exchange(&fail_free, 0)) return kIOReturnBusy;
        if (!in_s || in_sc != 1u) return kIOReturnBadArgument;
        pthread_mutex_lock(&g_mock_mu);
        struct mock_kbo *b = mock_find_kbo_locked((uint32_t)in_s[0]);
        if (!b) {
            pthread_mutex_unlock(&g_mock_mu);
            return kIOReturnNotFound;
        }
        if (!b->mapped) {
            munmap(b->mem, b->size);
            b->used = false;
        } else {
            b->closed = true;
        }
        pthread_mutex_unlock(&g_mock_mu);
        atomic_fetch_add(&g_bo_frees, 1u);
        return KERN_SUCCESS;
    }
    case MALUM_MALI_VM_BIND: {
        if (!in_st || in_st_sz != sizeof(MalumMaliVmBind)) return kIOReturnBadArgument;
        const MalumMaliVmBind *req = (const MalumMaliVmBind *)in_st;
        if (req->bo_handle) {
            if (!(req->flags & (MALUM_MALI_BIND_READONLY | MALUM_MALI_BIND_NOEXEC)))
                return kIOReturnBadArgument;
            if (req->flags & MALUM_MALI_BIND_UNCACHED) chain_handle = req->bo_handle, chain_va = req->gpu_va;
            atomic_fetch_add(&g_vm_binds, 1u);
        } else {
            if (atomic_exchange(&fail_unbind, 0)) return kIOReturnOffline;
            atomic_store(&g_submits_at_unbind, atomic_load(&g_submits));
            atomic_fetch_add(&g_vm_unbinds, 1u);
        }
        return KERN_SUCCESS;
    }
    case MALUM_MALI_HEAP_CREATE: {
        if (!in_s || in_sc != 4u || !out_s || !out_sc || *out_sc < 3u) return kIOReturnBadArgument;
        atomic_store(&g_last_heap_max_chunks, (uint32_t)in_s[2]);
        out_s[0] = g_next_heap_h++;
        out_s[1] = 0x100000000ULL;
        out_s[2] = 0x100010000ULL;
        *out_sc = 3u;
        return KERN_SUCCESS;
    }
    case MALUM_MALI_HEAP_DESTROY:
        return (in_s && in_sc == 1u) ? KERN_SUCCESS : kIOReturnBadArgument;
    case MALUM_MALI_SUBMIT_STREAM: {
        if (!in_st || in_st_sz != sizeof(MalumMaliStreamSubmit) || !out_s || !out_sc || *out_sc < 2u)
            return kIOReturnBadArgument;
        if (((const MalumMaliStreamSubmit *)in_st)->flags) return kIOReturnNotPrivileged;
        submitted_flush = ((const MalumMaliStreamSubmit *)in_st)->latest_flush;
        usleep(2000); /* Exercise real async worker thread + condvar wait path */
        if (atomic_load(&g_hold_stream)) { /* a slow one: until a buffer is made, or 2 s */
            const uint32_t before = atomic_load(&g_held_at);
            for (unsigned i = 0u; i < 2000u && atomic_load(&g_bo_allocs) == before; ++i)
                usleep(1000);
            atomic_store(&g_hold_stream, atomic_load(&g_bo_allocs) == before ? -1 : 0);
        }
        uint32_t seq = atomic_fetch_add(&g_submits, 1u) + 1u;
        int failure = atomic_exchange(&g_fail_next_submit, 0);
        if (failure) return failure == 1 ? kIOReturnTimeout : failure;
        const MalumMaliStreamSubmit *job = in_st;
        const uint64_t *chain = chain_host(job->cs_gpu_va, job->cs_size), began = mock_gpu_ticks;
        if (!(chain ? mock_run_chain(chain, job->cs_size / 8u, chain_host, run_one) : run_one(0u, 0u)))
            return kIOReturnIOError;
        const uint32_t us = (uint32_t)((mock_gpu_ticks - began) * 1000000u / ticks_per_s());
        mock_gpu_ticks = began; /* the CPU has waited as long */
        if (us > longest_us) longest_us = us;
        if (us > job->timeout_us) return kIOReturnTimeout;
        out_s[0] = seq;
        out_s[1] = 50u;
        *out_sc = 2u;
        return KERN_SUCCESS;
    }
    case MALUM_MALI_BO_SYNC:
        if (!in_s || in_sc != 4u) return kIOReturnBadArgument;
        sync_offset = in_s[1];
        atomic_fetch_add(&g_syncs, 1u);
        return KERN_SUCCESS;
    case MALUM_MALI_SURFACE_WRITING:
        if (!in_st || in_st_sz != sizeof(MalumMaliSurfaceWriting)) return kIOReturnBadArgument;
        atomic_fetch_add(&g_surf_writes, 1u);
        return KERN_SUCCESS;
    case MALUM_MALI_SURFACE_WAIT:
        if (!in_st || in_st_sz != sizeof(MalumMaliSurfaceWait)) return kIOReturnBadArgument;
        wait_us = ((const MalumMaliSurfaceWait *)in_st)->timeout_us;
        atomic_fetch_add(&g_surf_waits, 1u);
        return KERN_SUCCESS;
    default:
        return kIOReturnUnsupported;
    }
}

/* As g610_client.hpp has it: one call at a time, but streams and waits run beside the others. The kernel would let a second
 * call wait. Here it fails, because the layer keeps them apart itself. */
static _Atomic bool g_in_kernel = false;
static _Atomic uint32_t g_busy = 0;
static bool mock_enter(void) {
    if (!atomic_exchange(&g_in_kernel, true)) return true;
    atomic_fetch_add(&g_busy, 1u);
    return false;
}
static void mock_leave(void) {
    atomic_store(&g_in_kernel, false);
}

kern_return_t IOConnectCallMethod(mach_port_t c, uint32_t sel, const uint64_t *in_s, uint32_t in_sc,
                                  const void *in_st, size_t in_st_sz, uint64_t *out_s, uint32_t *out_sc,
                                  void *out_st, size_t *out_st_sz) {
    (void)c;
    if (sel == MALUM_MALI_SURFACE_WAIT || sel == MALUM_MALI_SUBMIT_STREAM)
        return mock_dispatch(sel, in_s, in_sc, in_st, in_st_sz, out_s, out_sc, out_st, out_st_sz);
    if (!mock_enter()) return kIOReturnBusy;
    const kern_return_t kr =
        mock_dispatch(sel, in_s, in_sc, in_st, in_st_sz, out_s, out_sc, out_st, out_st_sz);
    mock_leave();
    return kr;
}
kern_return_t IOConnectCallScalarMethod(mach_port_t c, uint32_t sel, const uint64_t *in_s, uint32_t in_sc,
                                        uint64_t *out_s, uint32_t *out_sc) {
    return IOConnectCallMethod(c, sel, in_s, in_sc, NULL, 0, out_s, out_sc, NULL, NULL);
}
kern_return_t IOConnectCallStructMethod(mach_port_t c, uint32_t sel, const void *in_st, size_t in_st_sz,
                                        void *out_st, size_t *out_st_sz) {
    return IOConnectCallMethod(c, sel, NULL, 0, in_st, in_st_sz, NULL, NULL, out_st, out_st_sz);
}
kern_return_t IOConnectMapMemory64(io_connect_t c, uint32_t type, task_port_t t, mach_vm_address_t *at,
                                   mach_vm_size_t *sz, IOOptionBits opt) {
    (void)c, (void)t, (void)opt;
    if (!mock_enter()) return kIOReturnBusy;
    pthread_mutex_lock(&g_mock_mu);
    struct mock_kbo *b = mock_find_kbo_locked(type);
    if (!b) {
        pthread_mutex_unlock(&g_mock_mu);
        mock_leave();
        return kIOReturnNotFound;
    }
    *at = (mach_vm_address_t)(uintptr_t)b->mem;
    *sz = b->size;
    b->mapped = 1; /* as IOKit: one mapping per buffer, whoever asks */
    atomic_fetch_add(&g_map_calls, 1u);
    pthread_mutex_unlock(&g_mock_mu);
    mock_leave();
    return KERN_SUCCESS;
}
kern_return_t IOConnectUnmapMemory64(io_connect_t c, uint32_t type, task_port_t t, mach_vm_address_t at) {
    (void)c, (void)t, (void)at;
    if (!mock_enter()) return kIOReturnBusy;
    pthread_mutex_lock(&g_mock_mu);
    struct mock_kbo *b = mock_find_kbo_locked(type);
    const int mapped = b && b->mapped;
    if (b && atomic_exchange(&fail_unmap, 0)) {
        pthread_mutex_unlock(&g_mock_mu);
        mock_leave();
        return kIOReturnBusy;
    }
    if (b) b->mapped = 0;
    if (b && b->closed) {
        munmap(b->mem, b->size);
        b->used = false;
    }
    pthread_mutex_unlock(&g_mock_mu);
    mock_leave();
    return mapped ? KERN_SUCCESS : kIOReturnBadArgument;
}
CFMutableDictionaryRef IOServiceMatching(const char *name) {
    return (name && strcmp(name, "MalumRk3588Accelerator") == 0) ? (CFMutableDictionaryRef)(uintptr_t)0x1234u
                                                                 : NULL;
}
io_service_t IOServiceGetMatchingService(mach_port_t p, CFDictionaryRef d) {
    (void)p;
    return d ? 0x5678u : 0u;
}
kern_return_t IOServiceOpen(io_service_t s, task_port_t t, uint32_t ty, io_connect_t *c) {
    (void)t;
    if (!s || !c) return kIOReturnBadArgument;
    atomic_fetch_add(&g_open_calls, 1u);
    if (atomic_load(&g_mock_other_version) || !malum_mali_client_type_matches(ty))
        return kIOReturnUnsupported;
    *c = 1u;
    return KERN_SUCCESS;
}
kern_return_t IOServiceClose(io_connect_t c) {
    (void)c;
    return KERN_SUCCESS;
}
kern_return_t IOObjectRelease(io_object_t o) {
    (void)o;
    return KERN_SUCCESS;
}

/* ---- Tests ---- */

static int mock_is_mapped(uint32_t kh) {
    pthread_mutex_lock(&g_mock_mu);
    const struct mock_kbo *b = mock_find_kbo_locked(kh);
    const int mapped = b && b->mapped;
    pthread_mutex_unlock(&g_mock_mu);
    return mapped;
}

struct tear_args {
    int fd;
    uint32_t group_handle;
};
static void *submit_until_destroyed(void *arg) {
    struct tear_args *ta = (struct tear_args *)arg;
    for (unsigned i = 0u; i < 64u; ++i) {
        struct drm_panthor_queue_submit qs = {
            .queue_index = 0u, .stream_size = 64u, .stream_addr = 0x3000000ULL};
        struct drm_panthor_group_submit gs = {
            .group_handle = ta->group_handle,
            .queue_submits = {.stride = sizeof(qs), .count = 1u, .array = (uintptr_t)&qs},
        };
        if (drmIoctl(ta->fd, DRM_IOCTL_PANTHOR_GROUP_SUBMIT, &gs) != 0) break;
    }
    return NULL;
}

struct map_args {
    int fd;
    unsigned done;
};
/* What the threads of a program do while others draw: allocate, map, bind, unbind, free. */
static void *use_buffers(void *arg) {
    struct map_args *a = (struct map_args *)arg;
    for (unsigned i = 0u; i < 32u; ++i) {
        struct drm_panthor_bo_create bc = {.size = 16384u};
        if (drmIoctl(a->fd, DRM_IOCTL_PANTHOR_BO_CREATE, &bc)) break;
        struct drm_panthor_bo_mmap_offset at = {.handle = bc.handle};
        if (drmIoctl(a->fd, DRM_IOCTL_PANTHOR_BO_MMAP_OFFSET, &at)) break;
        void *p = malum_drm_mmap(NULL, 16384u, PROT_READ, MAP_SHARED, a->fd, (long long)at.offset);
        if (p == MAP_FAILED || malum_drm_munmap(p, 16384u)) break;
        struct drm_panthor_vm_bind_op ops[2] = {
            {.flags = DRM_PANTHOR_VM_BIND_OP_TYPE_MAP | DRM_PANTHOR_VM_BIND_OP_MAP_NOEXEC,
             .bo_handle = bc.handle,
             .va = 0x4000000ULL,
             .size = 16384u},
            {.flags = DRM_PANTHOR_VM_BIND_OP_TYPE_UNMAP, .va = 0x4000000ULL, .size = 16384u},
        };
        struct drm_panthor_vm_bind vb = {
            .vm_id = 1u, .ops = {.stride = sizeof(ops[0]), .count = 2u, .array = (uintptr_t)ops}};
        if (drmIoctl(a->fd, DRM_IOCTL_PANTHOR_VM_BIND, &vb) || drmCloseBufferHandle(a->fd, bc.handle)) break;
        ++a->done;
    }
    return NULL;
}

/* Submits one stream which signals `point`, after waiting for `wait` on the same timeline if it is not 0. */
static int submit_point(int fd, uint32_t group, uint32_t timeline, uint64_t wait, uint64_t point) {
    const uint32_t type = DRM_PANTHOR_SYNC_OP_HANDLE_TYPE_TIMELINE_SYNCOBJ;
    struct drm_panthor_sync_op ops[2] = {
        {.flags = DRM_PANTHOR_SYNC_OP_SIGNAL | type, .handle = timeline, .timeline_value = point},
        {.flags = DRM_PANTHOR_SYNC_OP_WAIT | type, .handle = timeline, .timeline_value = wait},
    };
    struct drm_panthor_queue_submit qs = {
        .stream_size = 64u,
        .stream_addr = 0x3000000ULL,
        .syncs = {.stride = sizeof(ops[0]), .count = wait ? 2u : 1u, .array = (uintptr_t)ops},
    };
    struct drm_panthor_group_submit gs = {
        .group_handle = group,
        .queue_submits = {.stride = sizeof(qs), .count = 1u, .array = (uintptr_t)&qs},
    };
    return drmIoctl(fd, DRM_IOCTL_PANTHOR_GROUP_SUBMIT, &gs) ? errno : 0;
}

/* 1 if the work behind a point was lost, 0 if it finished, -1 on error. */
static int point_lost(int fd, uint32_t timeline, uint64_t point) {
    uint32_t copy = 0u;
    if (drmSyncobjTimelineWait(fd, &timeline, &point, 1u, INT64_MAX, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL, NULL) ||
        drmSyncobjCreate(fd, 0u, &copy))
        return -1;
    const int lost =
        drmSyncobjTransfer(fd, copy, 0u, timeline, point, 0u) ? -1 : malum_drm_syncobj_lost(copy);
    return drmSyncobjDestroy(fd, copy) ? -1 : lost;
}

int main(void) {
    /* 0a. A kernel with another version of the interface refuses the connection. */
    atomic_store(&g_mock_other_version, 1);
    CHECK(malum_drm_open() < 0 && errno == EOPNOTSUPP);
    CHECK(atomic_load(&g_open_calls) == 1u);
    CHECK(atomic_load(&g_bo_allocs) == 0u);

    /* 0b. Stale kernel ABI version on existing connection must fail with EOPNOTSUPP. */
    atomic_store(&g_mock_other_version, 0);
    atomic_store(&g_mock_abi_version, 1u);
    CHECK(malum_drm_open_conn(1u) < 0 && errno == EOPNOTSUPP);
    CHECK(atomic_load(&g_bo_allocs) == 0u);

    /* 1. Matching ABI pair: malum_drm_open() passes MALUM_MALI_CLIENT_TYPE and succeeds. */
    atomic_store(&g_mock_abi_version, MALUM_MALI_ABI_VERSION);
    int fd = malum_drm_open();
    CHECK(fd >= 0 && atomic_load(&g_open_calls) == 2u);
    drmVersionPtr ver = drmGetVersion(fd);
    CHECK(ver && strcmp(ver->name, "panthor") == 0 && ver->version_major == 1 && ver->version_minor == 7);
    drmFreeVersion(ver);

    uint64_t cap = 0u;
    CHECK(drmGetCap(fd, DRM_CAP_SYNCOBJ, &cap) == 0 && cap == 1u);
    CHECK(drmGetCap(fd, DRM_CAP_SYNCOBJ_TIMELINE, &cap) == 0 && cap == 1u);

    struct drm_panthor_gpu_info gi = {0};
    struct drm_panthor_dev_query q = {
        .type = DRM_PANTHOR_DEV_QUERY_GPU_INFO, .size = sizeof(gi), .pointer = (uintptr_t)&gi};
    CHECK(drmIoctl(fd, DRM_IOCTL_PANTHOR_DEV_QUERY, &q) == 0 && gi.gpu_id == 0xa8670005u);
    struct drm_panthor_csif_info cs = {0};
    q = (struct drm_panthor_dev_query){
        .type = DRM_PANTHOR_DEV_QUERY_CSIF_INFO, .size = sizeof(cs), .pointer = (uintptr_t)&cs};
    CHECK(!drmIoctl(fd, DRM_IOCTL_PANTHOR_DEV_QUERY, &q) && cs.cs_reg_count == 96);
    CHECK(malum_drm_to_errno(kIOReturnTimeout) == ETIMEDOUT);
    CHECK(malum_drm_to_errno(kIOReturnAborted) == ECANCELED);
    CHECK(malum_drm_to_errno(kIOReturnNoMemory) == ENOMEM && malum_drm_to_errno(kIOReturnOffline) == EIO);
    q.type = 0xFFFFu;
    CHECK(drmIoctl(fd, DRM_IOCTL_PANTHOR_DEV_QUERY, &q) < 0 && errno == EINVAL);

    /* 2. BO_CREATE (WB), MMAP_OFFSET, malum_drm_mmap (BO + LATEST_FLUSH_ID), VM_BIND, close. */
    struct drm_panthor_bo_create bc = {.size = 32768u, .flags = DRM_PANTHOR_BO_WB_MMAP};
    CHECK(drmIoctl(fd, DRM_IOCTL_PANTHOR_BO_CREATE, &bc) == 0 && bc.handle != 0u && bc.size == 32768u);
    /* The kernel rounds to 16 KB. Mesa must get the size it asked for, or its cache never finds the buffer. */
    CHECK(alloc_flags == MALUM_MALI_BO_UNMAPPED);
    struct drm_panthor_bo_create small = {.size = 4096u};
    CHECK(drmIoctl(fd, DRM_IOCTL_PANTHOR_BO_CREATE, &small) == 0 && small.size == 4096u);
    CHECK(malum_drm_surface_size(small.handle) == 16384u);
    CHECK(alloc_flags == (MALUM_MALI_BO_WC | MALUM_MALI_BO_UNMAPPED));
    CHECK(drmCloseBufferHandle(fd, small.handle) == 0);
    CHECK(atomic_exchange(&g_bo_frees, 0u) == 1u);

    struct drm_panthor_bo_mmap_offset mo = {.handle = bc.handle};
    CHECK(drmIoctl(fd, DRM_IOCTL_PANTHOR_BO_MMAP_OFFSET, &mo) == 0);
    void *mapped = malum_drm_mmap(NULL, 32768u, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (long long)mo.offset);
    CHECK(mapped != MAP_FAILED);
    ((uint32_t *)mapped)[0] = 0xCAFEBABEu;
    CHECK(malum_drm_munmap(mapped, 32768u) == 0);
    /* Mesa unmaps on every return to its cache: the next map must not go to the kernel. */
    const uint32_t map_calls = atomic_load(&g_map_calls);
    CHECK(malum_drm_mmap(NULL, 32768u, PROT_READ, MAP_SHARED, fd, (long long)mo.offset) == mapped);
    CHECK(malum_drm_munmap(mapped, 32768u) == 0 && atomic_load(&g_map_calls) == map_calls);

    void *flush_pg =
        malum_drm_mmap(NULL, 4096u, PROT_READ, MAP_SHARED, fd, (long long)DRM_PANTHOR_USER_MMIO_OFFSET);
    CHECK(flush_pg != MAP_FAILED && *(const uint32_t *)flush_pg == 0u);
    CHECK(malum_drm_munmap(flush_pg, 4096u) == 0);
    /* Mesa's other maps go through the same hook. */
    void *plain = malum_drm_mmap(NULL, 4096u, PROT_READ, MAP_PRIVATE | MAP_ANON, -1, 0);
    CHECK(plain != MAP_FAILED && *(const uint32_t *)plain == 0u && malum_drm_munmap(plain, 4096u) == 0);

    /* VM_BIND map + unmap with syncobj signal. */
    uint32_t bind_so = 0u;
    CHECK(drmSyncobjCreate(fd, 0u, &bind_so) == 0 && bind_so != 0u);
    struct drm_panthor_sync_op bso = {.flags = DRM_PANTHOR_SYNC_OP_SIGNAL, .handle = bind_so};
    struct drm_panthor_vm_bind_op vops[2] = {
        {.flags = DRM_PANTHOR_VM_BIND_OP_TYPE_MAP | DRM_PANTHOR_VM_BIND_OP_MAP_NOEXEC,
         .bo_handle = bc.handle,
         .va = 0x2000000ULL,
         .size = 32768u,
         .syncs = {.stride = sizeof(bso), .count = 1u, .array = (uintptr_t)&bso}},
        {.flags = DRM_PANTHOR_VM_BIND_OP_TYPE_UNMAP, .va = 0x2000000ULL, .size = 32768u},
    };
    struct drm_panthor_vm_bind vb = {
        .vm_id = 1u,
        .flags = DRM_PANTHOR_VM_BIND_ASYNC,
        .ops = {.stride = sizeof(vops[0]), .count = 2u, .array = (uintptr_t)vops}};
    struct drm_panthor_vm_bind invalid = vb;
    invalid.flags = 0;
    CHECK(drmIoctl(fd, DRM_IOCTL_PANTHOR_VM_BIND, &invalid) == -1 && errno == EINVAL);
    invalid = vb;
    bso.handle = UINT32_MAX;
    CHECK(drmIoctl(fd, DRM_IOCTL_PANTHOR_VM_BIND, &invalid) == -1 && errno == EINVAL && !g_vm_binds);
    bso.handle = bind_so;
    CHECK(drmIoctl(fd, DRM_IOCTL_PANTHOR_VM_BIND, &vb) == 0);
    CHECK(atomic_load(&g_vm_binds) == 1u && atomic_load(&g_vm_unbinds) == 1u);
    CHECK(drmSyncobjWait(fd, &bind_so, 1u, 0, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL, NULL) == 0);
    CHECK(drmSyncobjDestroy(fd, bind_so) == 0);

    CHECK(drmCloseBufferHandle(fd, bc.handle) == 0);
    CHECK(atomic_load(&g_bo_frees) == 1u);

    /* 2b. Mesa and the plug-in map one buffer: the first to leave must not end the other's mapping. */
    {
        const uint32_t kh = mock_alloc_kbo(16384u);
        mach_vm_address_t mine = 0;
        mach_vm_size_t size = 0;
        CHECK(malum_bo_map(g_malum_drm_conn, kh, kIOMapAnywhere, &mine, &size) == KERN_SUCCESS &&
              size >= 16384u);
        uint32_t dh = 0u;
        CHECK(drmPrimeFDToHandle(fd, malum_drm_wrap_kernel_bo(kh, 16384u, 1), &dh) == 0);
        struct drm_panthor_bo_mmap_offset at = {.handle = dh};
        CHECK(drmIoctl(fd, DRM_IOCTL_PANTHOR_BO_MMAP_OFFSET, &at) == 0);
        void *theirs = malum_drm_mmap(NULL, 16384u, PROT_READ, MAP_SHARED, fd, (long long)at.offset);
        CHECK((mach_vm_address_t)(uintptr_t)theirs == mine);
        CHECK(malum_drm_munmap(theirs, 16384u) == 0 && mock_is_mapped(kh));
        /* A mapped buffer is cleaned without the kernel, but not past its end, and not for the CPU's reads. */
        const uint32_t syncs = atomic_load(&g_syncs);
        CHECK(malum_drm_bo_sync(kh, 0u, 0u, MALUM_MALI_SYNC_CLEAN_FOR_GPU) == 0);
        CHECK(malum_drm_bo_sync(kh, 100u, 28u, MALUM_MALI_SYNC_CLEAN_FOR_GPU) == 0 &&
              atomic_load(&g_syncs) == syncs);
        CHECK(!malum_bo_clean(g_malum_drm_conn, kh, 16000u, 1000u) &&
              !malum_bo_clean(g_malum_drm_conn, kh, 16384u, 0u));
        CHECK(malum_drm_bo_sync(kh, 0u, 0u, MALUM_MALI_SYNC_INV_FOR_CPU) == 0 &&
              atomic_load(&g_syncs) == syncs + 1u);
        CHECK(malum_bo_unmap(g_malum_drm_conn, kh, 0) == KERN_SUCCESS && !mock_is_mapped(kh));
        CHECK(malum_bo_unmap(g_malum_drm_conn, kh, 0) == kIOReturnBadArgument);
        CHECK(malum_drm_bo_sync(kh, 0u, 0u, MALUM_MALI_SYNC_CLEAN_FOR_GPU) == 0 &&
              atomic_load(&g_syncs) == syncs + 2u);
        /* Mapped by Mesa alone, an external buffer keeps nothing behind. */
        theirs = malum_drm_mmap(NULL, 16384u, PROT_READ, MAP_SHARED, fd, (long long)at.offset);
        CHECK(theirs != MAP_FAILED && malum_drm_munmap(theirs, 16384u) == 0 && !mock_is_mapped(kh));
        CHECK(drmCloseBufferHandle(fd, dh) == 0);
        malum_drm_forget_kernel_bo(kh);
        atomic_store(&g_syncs, 0u); /* counted from here on below */
    }

    /* 3. External Metal BO wrapping: Mesa single-handle deduplication & NEVER calls MALUM_MALI_BO_FREE. */
    const uint32_t ext_kh = MALUM_MALI_BO_HANDLE_BASE + 500u;
    int t1 = malum_drm_wrap_kernel_bo(ext_kh, 65536u, 1);
    int t2 = malum_drm_wrap_kernel_bo(ext_kh, 65536u, 1);
    CHECK(t1 > 0 && t1 == t2);
    uint32_t ext_dh = 0u;
    CHECK(drmPrimeFDToHandle(fd, t1, &ext_dh) == 0 && ext_dh != 0u);
    /* Drop-unimported must be a no-op once Mesa has imported the token. */
    malum_drm_drop_unimported_token(t2);
    struct drm_panthor_bo_query_info qi = {.handle = ext_dh};
    CHECK(drmIoctl(fd, DRM_IOCTL_PANTHOR_BO_QUERY_INFO, &qi) == 0);
    CHECK((qi.extra_flags & DRM_PANTHOR_BO_IS_IMPORTED) != 0u);
    /* Mesa calls drmCloseBufferHandle ONCE when pan_kmod_bo->refcnt hits 0; slot must not leak. */
    CHECK(drmCloseBufferHandle(fd, ext_dh) == 0);
    CHECK(drmCloseBufferHandle(fd, ext_dh) < 0 && errno == EINVAL);
    CHECK(drmIoctl(fd, DRM_IOCTL_PANTHOR_BO_QUERY_INFO, &qi) < 0 && errno == EINVAL);
    CHECK(atomic_load(&g_bo_frees) == 1u);
    /* No surface has the number 0, and the buffers that are no surface must not answer to it. */
    CHECK(drmPrimeFDToHandle(fd, 0, &ext_dh) < 0 && errno == EINVAL);
    /* Unimported token drop frees slot immediately when resource_from_handle fails before drmPrimeFDToHandle. */
    int t_unused = malum_drm_wrap_kernel_bo(ext_kh + 1u, 4096u, 1);
    CHECK(t_unused > 0);
    malum_drm_drop_unimported_token(t_unused);
    CHECK(drmPrimeFDToHandle(fd, t_unused, &ext_dh) < 0 && errno == EINVAL);
    malum_drm_forget_kernel_bo(ext_kh);

    /* The external owner can disappear before Mesa releases its last reference. */
    int held = malum_drm_wrap_kernel_bo(ext_kh, 4096u, 1);
    CHECK(held > 0 && drmPrimeFDToHandle(fd, held, &ext_dh) == 0);
    int grown = malum_drm_wrap_kernel_bo(ext_kh, 8192u, 1);
    CHECK(grown > 0 && grown != held);
    malum_drm_drop_unimported_token(grown);
    malum_drm_forget_kernel_bo(ext_kh);
    CHECK(drmPrimeFDToHandle(fd, held, &ext_dh) < 0 && errno == EINVAL);
    struct drm_panthor_vm_bind_op retired = vops[0];
    retired.bo_handle = ext_dh;
    retired.syncs.count = 0;
    struct drm_panthor_vm_bind stale = {
        .vm_id = 1, .ops = {.stride = sizeof(retired), .count = 1, .array = (uintptr_t)&retired}};
    CHECK(drmIoctl(fd, DRM_IOCTL_PANTHOR_VM_BIND, &stale) == -1 && errno == EINVAL);
    int replacement = malum_drm_wrap_kernel_bo(ext_kh, 4096u, 1);
    CHECK(replacement > 0 && replacement != held);
    CHECK(drmCloseBufferHandle(fd, ext_dh) == 0);
    CHECK(drmPrimeFDToHandle(fd, replacement, &ext_dh) == 0);
    CHECK(drmCloseBufferHandle(fd, ext_dh) == 0);

    /* 4. Tiler heap create (max_chunks clamp) + destroy. */
    struct drm_panthor_tiler_heap_create hc = {.vm_id = 1u,
                                               .initial_chunk_count = 4u,
                                               .chunk_size = 2u << 20,
                                               .max_chunks = 999u,
                                               .target_in_flight = 1u};
    CHECK(drmIoctl(fd, DRM_IOCTL_PANTHOR_TILER_HEAP_CREATE, &hc) == 0 && hc.handle != 0u);
    CHECK(atomic_load(&g_last_heap_max_chunks) == MALUM_MALI_HEAP_MAX_CHUNKS);
    CHECK(hc.first_heap_chunk_gpu_va == 0x100010000ULL && hc.tiler_heap_ctx_gpu_va == 0x100000000ULL);
    struct drm_panthor_tiler_heap_destroy hd = {.handle = hc.handle};
    CHECK(drmIoctl(fd, DRM_IOCTL_PANTHOR_TILER_HEAP_DESTROY, &hd) == 0);

    /* 5. Async GROUP_CREATE / GROUP_SUBMIT / timeline syncobj / sync_file / fatal fault. */
    struct drm_panthor_queue_create qc = {.priority = 1u, .ringbuf_size = 4096u};
    struct drm_panthor_group_create gc = {
        .queues = {.stride = sizeof(qc), .count = 1u, .array = (uintptr_t)&qc},
        .compute_core_mask = 15,
        .fragment_core_mask = 15,
        .tiler_core_mask = 1,
        .max_compute_cores = 4u,
        .max_fragment_cores = 4u,
        .max_tiler_cores = 1u,
        .priority = PANTHOR_GROUP_PRIORITY_MEDIUM,
        .vm_id = 1u,
    };
    CHECK(drmIoctl(fd, DRM_IOCTL_PANTHOR_GROUP_CREATE, &gc) == 0 && gc.group_handle != 0u);

    uint32_t tl_so = 0u, bin_so = 0u;
    CHECK(drmSyncobjCreate(fd, 0u, &tl_so) == 0);
    CHECK(drmSyncobjCreate(fd, 0u, &bin_so) == 0);
    struct drm_panthor_sync_op sops[2] = {
        {.flags = DRM_PANTHOR_SYNC_OP_SIGNAL | DRM_PANTHOR_SYNC_OP_HANDLE_TYPE_TIMELINE_SYNCOBJ,
         .handle = tl_so,
         .timeline_value = 42u},
        {.flags = DRM_PANTHOR_SYNC_OP_SIGNAL, .handle = bin_so},
    };
    struct drm_panthor_queue_submit qs = {
        .queue_index = 0u,
        .stream_size = 64u,
        .stream_addr = 0x3000000ULL,
        .syncs = {.stride = sizeof(sops[0]), .count = 2u, .array = (uintptr_t)sops},
    };
    struct drm_panthor_group_submit gs = {
        .group_handle = gc.group_handle,
        .queue_submits = {.stride = sizeof(qs), .count = 1u, .array = (uintptr_t)&qs},
    };
    qs.latest_flush = 57;
    CHECK(drmIoctl(fd, DRM_IOCTL_PANTHOR_GROUP_SUBMIT, &gs) == 0);

    /* Export sync_file while job is in flight, then wait on timeline point 42 via condvar. */
    int sf_fd = -1;
    CHECK(drmSyncobjExportSyncFile(fd, bin_so, &sf_fd) == 0 && sf_fd >= 0);
    uint64_t pt = 42u;
    CHECK(drmSyncobjTimelineWait(fd, &tl_so, &pt, 1u, INT64_MAX, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL, NULL) == 0);
    CHECK(submitted_flush == 57);
    uint32_t first = UINT32_MAX;
    CHECK(!drmSyncobjWait(fd, &bin_so, 1, 0, 0, &first) && first == 0);
    uint64_t qpt = 0u;
    CHECK(drmSyncobjQuery(fd, &tl_so, &qpt, 1u) == 0 && qpt == 42u);
    CHECK(drmSyncobjImportSyncFile(fd, bin_so, sf_fd) == 0);
    int ends[2];
    CHECK(!pipe(ends));
    close(sf_fd);
    CHECK(drmSyncobjImportSyncFile(fd, bin_so, sf_fd) == -EINVAL);
    CHECK(dup2(ends[0], sf_fd) == sf_fd);
    CHECK(drmSyncobjImportSyncFile(fd, bin_so, sf_fd) == -EINVAL);
    close(sf_fd);
    close(ends[0]);
    close(ends[1]);

    CHECK(malum_drm_check_submission(1) == 0);
    /* Fault injection: failed kernel submit must mark queue fatal in GROUP_GET_STATE. */
    atomic_store(&g_fail_next_submit, 1);
    sops[0].timeline_value = 43u;
    CHECK(drmIoctl(fd, DRM_IOCTL_PANTHOR_GROUP_SUBMIT, &gs) == 0);
    pt = 43u;
    CHECK(drmSyncobjTimelineWait(fd, &tl_so, &pt, 1u, INT64_MAX, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL, NULL) == 0);
    CHECK(malum_drm_syncobj_lost(bin_so));
    struct drm_panthor_group_get_state gstate = {.group_handle = gc.group_handle};
    CHECK(drmIoctl(fd, DRM_IOCTL_PANTHOR_GROUP_GET_STATE, &gstate) == 0);
    CHECK((gstate.state & DRM_PANTHOR_GROUP_STATE_FATAL_FAULT) != 0u && gstate.fatal_queues == 1u);

    CHECK(gstate.state & DRM_PANTHOR_GROUP_STATE_TIMEDOUT);
    CHECK(malum_drm_clear_loss() == -EIO); /* the lost group is still there */

    struct drm_panthor_group_destroy gd = {.group_handle = gc.group_handle};
    CHECK(drmIoctl(fd, DRM_IOCTL_PANTHOR_GROUP_DESTROY, &gd) == 0);
    CHECK(malum_drm_syncobj_lost(bin_so));
    CHECK(malum_drm_check_submission(1) == -EIO);
    CHECK(malum_drm_clear_loss() == -EIO); /* no group at all */
    CHECK(drmSyncobjDestroy(fd, tl_so) == 0 && drmSyncobjDestroy(fd, bin_so) == 0);

    /* Invalid signal must not let the worker run an untracked command. */
    struct drm_panthor_group_create rejected = gc;
    CHECK(drmIoctl(fd, DRM_IOCTL_PANTHOR_GROUP_CREATE, &rejected) == 0);
    gs.group_handle = rejected.group_handle;
    uint32_t submitted = atomic_load(&g_submits);
    CHECK(drmIoctl(fd, DRM_IOCTL_PANTHOR_GROUP_SUBMIT, &gs) < 0 && errno == EINVAL);
    gd.group_handle = rejected.group_handle;
    CHECK(drmIoctl(fd, DRM_IOCTL_PANTHOR_GROUP_DESTROY, &gd) == 0);
    CHECK(atomic_load(&g_submits) == submitted);

    /* A new group takes work again after a loss. */
    struct drm_panthor_group_create fresh = gc;
    CHECK(drmIoctl(fd, DRM_IOCTL_PANTHOR_GROUP_CREATE, &fresh) == 0);
    CHECK(malum_drm_check_submission(0) == -EIO); /* a failed fence retires every group */
    CHECK(malum_drm_clear_loss() == -EIO);
    gd.group_handle = fresh.group_handle;
    CHECK(drmIoctl(fd, DRM_IOCTL_PANTHOR_GROUP_DESTROY, &gd) == 0);
    CHECK(drmIoctl(fd, DRM_IOCTL_PANTHOR_GROUP_CREATE, &fresh) == 0);
    CHECK(malum_drm_clear_loss() == 0 && malum_drm_check_submission(1) == 0);
    gd.group_handle = fresh.group_handle;
    CHECK(drmIoctl(fd, DRM_IOCTL_PANTHOR_GROUP_DESTROY, &gd) == 0);

    /* 5a. One timeline through a loss, as Panfrost keeps its own: later work may depend on lost work. */
    {
        struct drm_panthor_group_create a = gc, b = gc;
        uint32_t tl = 0u, early = 0u;
        int early_file = -1;
        CHECK(drmSyncobjCreate(fd, 0u, &tl) == 0 && drmSyncobjCreate(fd, 0u, &early) == 0);
        CHECK(drmIoctl(fd, DRM_IOCTL_PANTHOR_GROUP_CREATE, &a) == 0);
        CHECK(submit_point(fd, a.group_handle, tl, 0u, 1u) == 0 && point_lost(fd, tl, 1u) == 0);
        atomic_store(&g_fail_next_submit, 1);
        CHECK(submit_point(fd, a.group_handle, tl, 1u, 2u) == 0);
        /* A fence taken while the stream still runs. */
        CHECK(drmSyncobjTransfer(fd, early, 0u, tl, 2u, 0u) == 0);
        CHECK(drmSyncobjExportSyncFile(fd, early, &early_file) == 0);
        CHECK(point_lost(fd, tl, 2u) == 1 && malum_drm_check_submission(1) == -EIO);
        /* Until the caller has recovered, dependent work is lost too. */
        CHECK(drmIoctl(fd, DRM_IOCTL_PANTHOR_GROUP_CREATE, &b) == 0);
        CHECK(submit_point(fd, b.group_handle, tl, 2u, 3u) == EIO);
        gd.group_handle = a.group_handle;
        CHECK(drmIoctl(fd, DRM_IOCTL_PANTHOR_GROUP_DESTROY, &gd) == 0);
        CHECK(malum_drm_clear_loss() == 0);

        for (uint64_t point = 3u; point < 6u; ++point) {
            CHECK(submit_point(fd, b.group_handle, tl, point - 1u, point) == 0);
            CHECK(point_lost(fd, tl, point) == 0 && malum_drm_check_submission(1) == 0);
        }
        CHECK(point_lost(fd, tl, 1u) == 0 && point_lost(fd, tl, 2u) == 1 && malum_drm_syncobj_lost(early));
        CHECK(drmSyncobjReset(fd, &early, 1u) == 0 && drmSyncobjImportSyncFile(fd, early, early_file) == 0);
        CHECK(drmSyncobjWait(fd, &early, 1u, 0, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL, NULL) == 0);
        CHECK(malum_drm_syncobj_lost(early));

        /* A second loss is reported like the first, and does not clear it. */
        atomic_store(&g_fail_next_submit, 1);
        CHECK(submit_point(fd, b.group_handle, tl, 5u, 6u) == 0 && point_lost(fd, tl, 6u) == 1);
        CHECK(malum_drm_check_submission(1) == -EIO && point_lost(fd, tl, 2u) == 1);
        CHECK(point_lost(fd, tl, 3u) == 0 && point_lost(fd, tl, 5u) == 0);
        close(early_file);
        gd.group_handle = b.group_handle;
        CHECK(drmIoctl(fd, DRM_IOCTL_PANTHOR_GROUP_DESTROY, &gd) == 0);
        CHECK(drmSyncobjDestroy(fd, tl) == 0 && drmSyncobjDestroy(fd, early) == 0);
    }

    /* An unmap waits for the stream that uses the memory on the group's worker, not in the caller, and also
     * runs when that stream is lost. */
    for (int lost = 0; lost < 2; ++lost) {
        struct drm_panthor_group_create g = gc;
        uint32_t tl = 0u;
        CHECK(drmSyncobjCreate(fd, 0u, &tl) == 0 && drmIoctl(fd, DRM_IOCTL_PANTHOR_GROUP_CREATE, &g) == 0);
        CHECK(malum_drm_clear_loss() == 0); /* of the block above */
        const uint32_t ran = atomic_load(&g_submits), unbound = atomic_load(&g_vm_unbinds);
        atomic_store(&g_fail_next_submit, lost);
        CHECK(submit_point(fd, g.group_handle, tl, 0u, 1u) == 0);
        const uint32_t timeline = DRM_PANTHOR_SYNC_OP_HANDLE_TYPE_TIMELINE_SYNCOBJ;
        struct drm_panthor_sync_op ops[2] = {
            {.flags = timeline, .handle = tl, .timeline_value = 1u},
            {.flags = timeline | DRM_PANTHOR_SYNC_OP_SIGNAL, .handle = tl, .timeline_value = 2u}};
        struct drm_panthor_vm_bind_op unmap = {
            .flags = DRM_PANTHOR_VM_BIND_OP_TYPE_UNMAP,
            .va = 0x2000000ULL,
            .size = 32768u,
            .syncs = {.stride = sizeof(ops[0]), .count = 2u, .array = (uintptr_t)ops}};
        struct drm_panthor_vm_bind bind = {
            .vm_id = 1u,
            .flags = DRM_PANTHOR_VM_BIND_ASYNC,
            .ops = {.stride = sizeof(unmap), .count = 1u, .array = (uintptr_t)&unmap}};
        CHECK(drmIoctl(fd, DRM_IOCTL_PANTHOR_VM_BIND, &bind) == 0);
        uint64_t two = 2u;
        CHECK(drmSyncobjTimelineWait(fd, &tl, &two, 1u, INT64_MAX, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL, NULL) ==
              0);
        CHECK(atomic_load(&g_vm_unbinds) == unbound + 1u && atomic_load(&g_submits_at_unbind) == ran + 1u);
        CHECK(malum_drm_idle() == 0 && malum_drm_submission_failed() == lost);
        gd.group_handle = g.group_handle;
        CHECK(drmIoctl(fd, DRM_IOCTL_PANTHOR_GROUP_DESTROY, &gd) == 0);
        CHECK(drmSyncobjDestroy(fd, tl) == 0);
    }

    /* 5b. The other calls wait while streams run: the kernel would refuse them. */
    {
        struct drm_panthor_group_create g = gc;
        struct map_args args = {.fd = fd};
        pthread_t mapper;
        CHECK(drmIoctl(fd, DRM_IOCTL_PANTHOR_GROUP_CREATE, &g) == 0);
        CHECK(malum_drm_clear_loss() == 0); /* of the block above */
        CHECK(pthread_create(&mapper, NULL, use_buffers, &args) == 0);
        struct tear_args submitter = {.fd = fd, .group_handle = g.group_handle};
        CHECK(submit_until_destroyed(&submitter) == NULL);
        CHECK(pthread_join(mapper, NULL) == 0 && args.done == 32u);
        CHECK(malum_drm_idle() == 0 && malum_drm_check_submission(1) == 0);
        gd.group_handle = g.group_handle;
        CHECK(drmIoctl(fd, DRM_IOCTL_PANTHOR_GROUP_DESTROY, &gd) == 0);
        /* The kernel refuses streams with this priority, so there is no group with it. */
        g.priority = PANTHOR_GROUP_PRIORITY_HIGH;
        CHECK(drmIoctl(fd, DRM_IOCTL_PANTHOR_GROUP_CREATE, &g) < 0 && errno == EACCES);
    }

    /* 5c. Concurrent group destroy while submissions are in flight + malformed NULL array checks. */
    struct drm_panthor_vm_bind bad_vb = {.vm_id = 1u, .ops = {.stride = 64u, .count = 1u, .array = 0u}};
    CHECK(drmIoctl(fd, DRM_IOCTL_PANTHOR_VM_BIND, &bad_vb) < 0 && errno == EINVAL);
    struct drm_panthor_group_create gc2 = gc;
    gc2.group_handle = 0u;
    CHECK(drmIoctl(fd, DRM_IOCTL_PANTHOR_GROUP_CREATE, &gc2) == 0 && gc2.group_handle != 0u);
    struct tear_args ta = {.fd = fd, .group_handle = gc2.group_handle};
    pthread_t th;
    CHECK(pthread_create(&th, NULL, submit_until_destroyed, &ta) == 0);
    usleep(5000);
    struct drm_panthor_group_destroy gd2 = {.group_handle = gc2.group_handle};
    CHECK(drmIoctl(fd, DRM_IOCTL_PANTHOR_GROUP_DESTROY, &gd2) == 0);
    CHECK(drmIoctl(fd, DRM_IOCTL_PANTHOR_GROUP_DESTROY, &gd2) < 0 && errno == EINVAL);
    pthread_join(th, NULL);

    /* 5d. Slow streams that wait together don't share the time limit: 40 of 0.3 s, and the kernel stops at 5 s. */
    {
        struct drm_panthor_group_create g = gc;
        uint32_t tl = 0u;
        CHECK(drmSyncobjCreate(fd, 0u, &tl) == 0 && drmIoctl(fd, DRM_IOCTL_PANTHOR_GROUP_CREATE, &g) == 0);
        CHECK(malum_drm_idle() == 0 && malum_drm_clear_loss() == 0);
        const uint32_t before = streams_run, calls = atomic_load(&g_submits);
        stream_ticks = ticks_per_s() * 3u / 10u;
        longest_us = 0u;
        for (uint64_t point = 1u; point <= 40u; ++point)
            CHECK(submit_point(fd, g.group_handle, tl, point - 1u, point) == 0);
        CHECK(point_lost(fd, tl, 40u) == 0 && malum_drm_check_submission(1) == 0);
        CHECK(streams_run - before == 40u && atomic_load(&g_submits) - calls < 40u);
        CHECK(longest_us > MALUM_DRM_CHAIN_START_US && longest_us < MALUM_DRM_CHAIN_START_US + 400000u);
        stream_ticks = 0u;
        gd.group_handle = g.group_handle;
        CHECK(drmIoctl(fd, DRM_IOCTL_PANTHOR_GROUP_DESTROY, &gd) == 0 && drmSyncobjDestroy(fd, tl) == 0);
    }

    /* 5e. An unmap with bad arguments is refused before it's queued, and the address space stays usable. */
    for (unsigned async = 0u; async < 2u; ++async) {
        const uint64_t bad[][2] = {{0u, 16384u},          {0x2000000u, 0u},     {0x2000001u, 16384u},
                                   {0x2000000u, 100u},    {1ull << 47, 16384u}, {(1ull << 47) - 4096u, 8192u},
                                   {0x2000000u, ~4095ull}};
        struct drm_panthor_group_create g = gc;
        uint32_t tl = 0u;
        CHECK(drmSyncobjCreate(fd, 0u, &tl) == 0 && drmIoctl(fd, DRM_IOCTL_PANTHOR_GROUP_CREATE, &g) == 0);
        CHECK(submit_point(fd, g.group_handle, tl, 0u, 1u) == 0);
        const uint32_t timeline = DRM_PANTHOR_SYNC_OP_HANDLE_TYPE_TIMELINE_SYNCOBJ;
        struct drm_panthor_sync_op ops[2] = {
            {.flags = timeline, .handle = tl, .timeline_value = 1u},
            {.flags = timeline | DRM_PANTHOR_SYNC_OP_SIGNAL, .handle = tl, .timeline_value = 2u}};
        const uint32_t unbound = atomic_load(&g_vm_unbinds);
        for (unsigned i = 0u; i < sizeof(bad) / sizeof(bad[0]); ++i) {
            struct drm_panthor_vm_bind_op unmap = {
                .flags = DRM_PANTHOR_VM_BIND_OP_TYPE_UNMAP, .va = bad[i][0], .size = bad[i][1]};
            if (async)
                unmap.syncs = (struct drm_panthor_obj_array){
                    .stride = sizeof(ops[0]), .count = 2u, .array = (uintptr_t)ops};
            struct drm_panthor_vm_bind bind = {
                .vm_id = 1u,
                .flags = async ? DRM_PANTHOR_VM_BIND_ASYNC : 0u,
                .ops = {.stride = sizeof(unmap), .count = 1u, .array = (uintptr_t)&unmap}};
            CHECK(drmIoctl(fd, DRM_IOCTL_PANTHOR_VM_BIND, &bind) < 0 && errno == EINVAL && !bind.ops.count);
        }
        struct drm_panthor_vm_get_state state = {.vm_id = 1u};
        CHECK(malum_drm_idle() == 0 && !malum_drm_submission_failed() &&
              atomic_load(&g_vm_unbinds) == unbound);
        CHECK(drmIoctl(fd, DRM_IOCTL_PANTHOR_VM_GET_STATE, &state) == 0 &&
              state.state == DRM_PANTHOR_VM_STATE_USABLE);
        gd.group_handle = g.group_handle;
        CHECK(drmIoctl(fd, DRM_IOCTL_PANTHOR_GROUP_DESTROY, &gd) == 0 && drmSyncobjDestroy(fd, tl) == 0);
    }

    /* 6. BO cache sync + cross-process IOSurface handoff ioctls. */
    CHECK(malum_drm_bo_sync(MALUM_MALI_BO_HANDLE_BASE, 0u, 4096u, MALUM_MALI_SYNC_CLEAN_FOR_GPU) == 0);
    CHECK(malum_drm_surface_writing(77u, 1) == 0);
    CHECK(malum_drm_surface_writing(77u, 0) == 0);
    const uint32_t sids[2] = {77u, 78u};
    CHECK(malum_drm_surfaces_wait(sids, 2u, 500000u) == 0);
    CHECK(atomic_load(&g_syncs) == 1u && atomic_load(&g_surf_writes) == 2u &&
          atomic_load(&g_surf_waits) == 1u);

    CHECK(wait_us == 500000 && sync_offset == 0);

    /* A buffer can be made while a stream runs. */
    {
        struct drm_panthor_queue_create queue = {.ringbuf_size = 65536u};
        struct drm_panthor_group_create g = {
            .vm_id = 1u, .queues = {.stride = sizeof(queue), .count = 1u, .array = (uintptr_t)&queue}};
        uint32_t tl = 0u;
        uint64_t point = 1u;
        CHECK(drmIoctl(fd, DRM_IOCTL_PANTHOR_GROUP_CREATE, &g) == 0 && drmSyncobjCreate(fd, 0, &tl) == 0);
        atomic_store(&g_held_at, atomic_load(&g_bo_allocs));
        atomic_store(&g_hold_stream, 1);
        CHECK(submit_point(fd, g.group_handle, tl, 0u, 1u) == 0);
        usleep(20000); /* the stream is in the kernel by now */
        struct drm_panthor_bo_create bo = {.size = 16384u};
        CHECK(drmIoctl(fd, DRM_IOCTL_PANTHOR_BO_CREATE, &bo) == 0);
        CHECK(drmSyncobjTimelineWait(fd, &tl, &point, 1u, INT64_MAX, 0u, NULL) == 0);
        CHECK(atomic_load(&g_hold_stream) == 0);
        struct drm_panthor_group_destroy destroy = {.group_handle = g.group_handle};
        CHECK(drmCloseBufferHandle(fd, bo.handle) == 0 && drmSyncobjDestroy(fd, tl) == 0 &&
              drmIoctl(fd, DRM_IOCTL_PANTHOR_GROUP_DESTROY, &destroy) == 0);
    }
    CHECK(atomic_load(&g_busy) == 0u);

    {
        struct drm_panthor_bo_create b = {.size = 16384};
        const uint32_t freed = g_bo_frees;
        short_alloc = 1;
        CHECK(drmIoctl(fd, DRM_IOCTL_PANTHOR_BO_CREATE, &b) == -1 && errno == EIO);
        CHECK(!b.handle && g_bo_frees == freed + 1);
    }
    const kern_return_t errors[] = {kIOReturnBusy, kIOReturnAborted, kIOReturnNoMemory, kIOReturnOffline};
    for (unsigned i = 0; i < sizeof(errors) / sizeof(errors[0]); ++i) {
        uint32_t timeline;
        CHECK(!drmSyncobjCreate(fd, 0, &timeline));
        CHECK(!drmIoctl(fd, DRM_IOCTL_PANTHOR_GROUP_CREATE, &gc) && !malum_drm_clear_loss());
        g_fail_next_submit = errors[i];
        CHECK(!submit_point(fd, gc.group_handle, timeline, 0, 1));
        CHECK(point_lost(fd, timeline, 1) == 1 && malum_drm_check_submission(1) == -EIO);
        gd.group_handle = gc.group_handle;
        CHECK(!drmIoctl(fd, DRM_IOCTL_PANTHOR_GROUP_DESTROY, &gd));
        CHECK(!drmSyncobjDestroy(fd, timeline));
    }
    struct drm_panthor_vm_destroy destroy = {.id = 1};
    CHECK(!drmIoctl(fd, DRM_IOCTL_PANTHOR_VM_DESTROY, &destroy));
    destroy.id = 2;
    CHECK(drmIoctl(fd, DRM_IOCTL_PANTHOR_VM_DESTROY, &destroy) == -1 && errno == EINVAL);
    {
        struct drm_panthor_bo_create hidden = {.size = 4096, .flags = DRM_PANTHOR_BO_NO_MMAP};
        CHECK(!drmIoctl(fd, DRM_IOCTL_PANTHOR_BO_CREATE, &hidden));
        mo.handle = hidden.handle;
        CHECK(drmIoctl(fd, DRM_IOCTL_PANTHOR_BO_MMAP_OFFSET, &mo) == -1 && errno == EINVAL);
        struct drm_panthor_bo_set_label label = {.handle = hidden.handle, .label = (uintptr_t) "render"};
        CHECK(!drmIoctl(fd, DRM_IOCTL_PANTHOR_BO_SET_LABEL, &label));
        CHECK(!drmCloseBufferHandle(fd, hidden.handle));
        CHECK(drmIoctl(fd, DRM_IOCTL_PANTHOR_BO_SET_LABEL, &label) == -1 && errno == EINVAL);
    }
    CHECK(malum_drm_open_conn(2) == -1 && errno == EBUSY);
    CHECK(drmIoctl(-1, DRM_IOCTL_PANTHOR_DEV_QUERY, &q) == -1 && errno == EBADF);
    CHECK(drmIoctl(fd, DRM_IOCTL_PANTHOR_DEV_QUERY, NULL) == -1 && errno == EINVAL);
    bc.flags = 0x80000000u;
    CHECK(drmIoctl(fd, DRM_IOCTL_PANTHOR_BO_CREATE, &bc) == -1 && errno == EINVAL);
    hc.initial_chunk_count = 5;
    hc.max_chunks = 4;
    CHECK(drmIoctl(fd, DRM_IOCTL_PANTHOR_TILER_HEAP_CREATE, &hc) == -1 && errno == EINVAL);
    {
        uint32_t h, again;
        const uint32_t before = g_bo_allocs;
        CHECK(!drmPrimeFDToHandle(fd, 77, &h) && !drmPrimeFDToHandle(fd, 77, &again));
        CHECK(h == again && g_bo_allocs == before + 1 && malum_drm_surface_size(h) == 16384);
        fail_free = 1;
        CHECK(drmCloseBufferHandle(fd, h) == -EBUSY && errno == EBUSY);
        CHECK(malum_drm_surface_size(h) && !drmCloseBufferHandle(fd, h));
        int old = malum_drm_wrap_kernel_bo(ext_kh, 4096, 1);
        malum_drm_drop_unimported_token(old);
        int next = malum_drm_wrap_kernel_bo(ext_kh + 1, 4096, 1);
        CHECK(drmPrimeFDToHandle(fd, old, &h) == -EINVAL);
        malum_drm_drop_unimported_token(old);
        CHECK(!drmPrimeFDToHandle(fd, next, &h) && !drmCloseBufferHandle(fd, h));
    }
    {
        struct drm_panthor_bo_create b = {.size = 16384};
        CHECK(!drmIoctl(fd, DRM_IOCTL_PANTHOR_BO_CREATE, &b));
        const uint32_t kh = g_next_kh - 1;
        mo.handle = b.handle;
        CHECK(!drmIoctl(fd, DRM_IOCTL_PANTHOR_BO_MMAP_OFFSET, &mo));
        void *p = malum_drm_mmap(NULL, 16384, PROT_READ, MAP_SHARED, fd, mo.offset);
        CHECK(p != MAP_FAILED && !drmCloseBufferHandle(fd, b.handle) && mock_is_mapped(kh));
        fail_unmap = 1;
        CHECK(malum_drm_munmap(p, 16384) == -1 && errno == EBUSY && mock_is_mapped(kh));
        CHECK(!malum_drm_munmap(p, 16384) && !mock_is_mapped(kh));
        CHECK(!drmIoctl(fd, DRM_IOCTL_PANTHOR_BO_CREATE, &b));
        CHECK(malum_drm_mmap(NULL, 16384, PROT_READ, MAP_SHARED, fd, mo.offset) == MAP_FAILED);
        CHECK(!drmCloseBufferHandle(fd, b.handle));
    }
    {
        uint32_t timeline;
        CHECK(!drmSyncobjCreate(fd, 0, &timeline));
        uint64_t high = 8, low = 3, value;
        CHECK(!drmSyncobjTimelineSignal(fd, &timeline, &high, 1));
        CHECK(!drmSyncobjTimelineSignal(fd, &timeline, &low, 1));
        CHECK(!drmSyncobjQuery(fd, &timeline, &value, 1) && value == high);
        CHECK(!drmSyncobjDestroy(fd, timeline));
    }
    {
        CHECK(!drmIoctl(fd, DRM_IOCTL_PANTHOR_GROUP_CREATE, &gc));
        CHECK(!malum_drm_clear_loss());
        gs.group_handle = gc.group_handle;
        qs.syncs.count = 0;
        qs.stream_size = MALUM_MALI_MAX_CALL_BYTES + 8;
        CHECK(drmIoctl(fd, DRM_IOCTL_PANTHOR_GROUP_SUBMIT, &gs) == -1 && errno == EINVAL);
        CHECK(!malum_drm_clear_loss());
        uint32_t tl;
        CHECK(!drmSyncobjCreate(fd, 0, &tl));
        uint32_t type = DRM_PANTHOR_SYNC_OP_HANDLE_TYPE_TIMELINE_SYNCOBJ;
        struct drm_panthor_sync_op ops[] = {
            {.flags = type, .handle = tl, .timeline_value = 1},
            {.flags = type | DRM_PANTHOR_SYNC_OP_SIGNAL, .handle = tl, .timeline_value = 2}};
        struct drm_panthor_vm_bind_op op = {
            .flags = DRM_PANTHOR_VM_BIND_OP_TYPE_UNMAP,
            .va = 0x2000000,
            .size = 16384,
            .syncs = {.stride = sizeof(*ops), .count = 2, .array = (uintptr_t)ops}};
        struct drm_panthor_vm_bind bind = {
            .vm_id = 1,
            .flags = DRM_PANTHOR_VM_BIND_ASYNC,
            .ops = {.stride = sizeof(op), .count = 1, .array = (uintptr_t)&op}};
        malum_drm_kernel_enter(); /* keep the dependency pending through enqueue */
        CHECK(!submit_point(fd, gc.group_handle, tl, 0, 1));
        fail_unbind = 1;
        CHECK(!drmIoctl(fd, DRM_IOCTL_PANTHOR_VM_BIND, &bind));
        malum_drm_kernel_leave();
        CHECK(point_lost(fd, tl, 2) == 1 && malum_drm_submission_failed());
        CHECK(malum_drm_idle() == -EIO);
        struct drm_panthor_vm_get_state state = {.vm_id = 1};
        CHECK(!drmIoctl(fd, DRM_IOCTL_PANTHOR_VM_GET_STATE, &state));
        CHECK(state.state == DRM_PANTHOR_VM_STATE_UNUSABLE);
        CHECK(submit_point(fd, gc.group_handle, tl, 0, 3) == EIO);
        gd.group_handle = gc.group_handle;
        CHECK(!drmIoctl(fd, DRM_IOCTL_PANTHOR_GROUP_DESTROY, &gd));
        CHECK(!drmSyncobjDestroy(fd, tl));
    }
    close(fd);
    printf("DRM SHIM PASS: allocs=%u frees=%u binds=%u unbinds=%u submits=%u\n", atomic_load(&g_bo_allocs),
           atomic_load(&g_bo_frees), atomic_load(&g_vm_binds), atomic_load(&g_vm_unbinds),
           atomic_load(&g_submits));
    return 0;
}
