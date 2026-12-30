/* SPDX-License-Identifier: MIT */
/* In-process Panthor DRM device for the host tests of the Mali back end. Groups, fences and syncobjs are the
 * driver's own (malum_drm_sync.c): only the kernel calls under them are a mock. Include it in one file.
 */
#pragma once

#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include "drm-uapi/panthor_drm.h"
#include "mali_gallium_queue.h"
#include "rk3588_mali_uapi.h"
#include "xf86drm.h"

#include "rk3588_mali_mock_chain.h"
#include "rk3588_mali_test.h"

/* A stream that never drains would hold the test for 12 s, so only that answer is injected below. */
#define malum_drm_check_submission real_check_submission
#include "drm/malum_drm_call.c"
#include "drm/malum_drm_chain.c"
#include "drm/malum_drm_sync.c"
#undef malum_drm_check_submission

#define MOCK_MAX_BOS 2048u
#define MOCK_MAX_MAPS 4096u
#define MOCK_STAND_IN "/System/Library/CoreServices/SystemVersion.plist"
#define MOCK_PRIME_TOKEN 0x40000000

struct mock_bo {
    bool used;
    bool external;
    bool closed; /* its handle is gone, the GPU still has it mapped */
    uint32_t kernel_handle;
    uint64_t size;
    void *mem;
};

struct mock_vma {
    bool used;
    uint32_t bo_handle;
    uint64_t bo_offset;
    uint64_t va;
    uint64_t size;
};

static struct stat g_stand_in;
static bool g_drm_open = false;
/* The caller of the driver and the group's worker both look at the tables below. */
static pthread_mutex_t g_mock_lock = PTHREAD_RECURSIVE_MUTEX_INITIALIZER;
static struct mock_bo g_bos[MOCK_MAX_BOS];
static struct mock_vma g_vmas[MOCK_MAX_MAPS];
static uint32_t g_next_heap = 1u;
static _Atomic bool reject_wait, reject_clean, reject_end, never_drains;
static uint32_t groups_made, groups_gone;
static _Atomic uint32_t lose_stream, streams; /* lose the n-th stream from now, 0 = none */
static void (*_Atomic gpu_runs)(void);    /* what the GPU does while a stream runs, on the group's worker */
static _Atomic uint32_t unmapped_streams; /* ran after their memory was taken from the GPU */
static uint64_t *mock_va_to_host(uint64_t va, uint32_t size);

pthread_mutex_t g_malum_drm_lock = PTHREAD_MUTEX_INITIALIZER;
pthread_cond_t g_malum_drm_sync_cond = PTHREAD_COND_INITIALIZER;
_Atomic int g_submit_failed = 0;
_Atomic io_connect_t g_malum_drm_conn = 1u;
_Atomic bool g_vm_unusable = false;
int malum_drm_set_ret(int ret) {
    if (ret < 0) errno = -ret;
    return ret;
}
int malum_drm_check_submission(int fence_ok) {
    return never_drains ? -ETIMEDOUT : real_check_submission(fence_ok);
}

static _Atomic uint32_t submissions; /* kernel calls, each with one stream or a chain of them */
static bool mock_run_stream(uint64_t va, uint32_t size) {
    streams++;
    pthread_mutex_lock(&g_mock_lock);
    if (!mock_va_to_host(va, size)) unmapped_streams++;
    pthread_mutex_unlock(&g_mock_lock);
    void (*run)(void) = gpu_runs;
    if (run) run();
    return !(lose_stream && --lose_stream == 0u);
}

static uint64_t *chain_host(uint64_t va, uint32_t size) {
    pthread_mutex_lock(&g_mock_lock);
    uint64_t *at = mock_va_to_host(va, size);
    pthread_mutex_unlock(&g_mock_lock);
    return at;
}

static kern_return_t mock_submit(const MalumMaliStreamSubmit *job) {
    if (job->cs_gpu_va >= 0x2000000ull)
        return mock_run_stream(job->cs_gpu_va, job->cs_size) ? KERN_SUCCESS : kIOReturnTimeout;
    /* A chain: runs what it calls, and writes what it sets. */
    const uint64_t *insns = chain_host(job->cs_gpu_va, job->cs_size);
    if (!insns) return kIOReturnTimeout;
    return mock_run_chain(insns, job->cs_size / 8u, chain_host, mock_run_stream) ? KERN_SUCCESS
                                                                                 : kIOReturnTimeout;
}

kern_return_t IOConnectCallMethod(mach_port_t c, uint32_t sel, const uint64_t *in, uint32_t in_n,
                                  const void *in_st, size_t in_st_sz, uint64_t *out, uint32_t *out_n,
                                  void *out_st, size_t *out_st_sz) {
    if (sel != MALUM_MALI_SUBMIT_STREAM) return kIOReturnUnsupported;
    submissions++;
    return mock_submit(in_st);
}

/* The buffer of a chain is the only one the driver asks the kernel for itself. */
#define MOCK_CHAIN_HANDLE 0x900000u
static uint32_t alloc_mock_bo(uint64_t size, bool external, uint32_t kh);
int drmCloseBufferHandle(int fd, uint32_t h);
kern_return_t IOConnectCallScalarMethod(mach_port_t c, uint32_t sel, const uint64_t *in, uint32_t in_n,
                                        uint64_t *out, uint32_t *out_n) {
    if (sel == MALUM_MALI_BO_FREE) return drmCloseBufferHandle(0, (uint32_t)in[0] - MOCK_CHAIN_HANDLE);
    if (sel != MALUM_MALI_BO_ALLOC) return kIOReturnUnsupported;
    const uint32_t h = alloc_mock_bo(in[0], false, 0u);
    out[0] = h ? MOCK_CHAIN_HANDLE + h : 0u;
    return h ? KERN_SUCCESS : kIOReturnNoMemory;
}
kern_return_t IOConnectCallStructMethod(mach_port_t c, uint32_t sel, const void *in, size_t in_sz, void *out,
                                        size_t *out_sz) {
    if (sel != MALUM_MALI_VM_BIND) return kIOReturnUnsupported;
    const MalumMaliVmBind *bind = in;
    kern_return_t kr = kIOReturnNoMemory;
    pthread_mutex_lock(&g_mock_lock);
    for (unsigned k = 0u; k < MOCK_MAX_MAPS && kr; ++k) {
        if (g_vmas[k].used) continue;
        g_vmas[k] = (struct mock_vma){.used = true,
                                      .va = bind->gpu_va,
                                      .size = bind->size_bytes,
                                      .bo_handle = bind->bo_handle - MOCK_CHAIN_HANDLE,
                                      .bo_offset = bind->bo_offset};
        kr = KERN_SUCCESS;
    }
    pthread_mutex_unlock(&g_mock_lock);
    return kr;
}
kern_return_t malum_bo_map(io_connect_t c, uint32_t handle, uint32_t options, mach_vm_address_t *at,
                           mach_vm_size_t *size) {
    *at = (uintptr_t)g_bos[handle - MOCK_CHAIN_HANDLE].mem;
    *size = g_bos[handle - MOCK_CHAIN_HANDLE].size;
    return KERN_SUCCESS;
}
kern_return_t malum_bo_unmap(io_connect_t c, uint32_t handle, int keep) {
    return KERN_SUCCESS;
}
static uint64_t g_heap_va = 0x0000100000000000ULL;

struct mock_stats {
    uint32_t tables, null_tables;
    uint32_t submits;
    uint32_t total_insns;
    uint32_t run_compute;
    uint32_t run_idvs;
    uint32_t run_fragment;
    uint32_t finish_tiling;
    uint32_t finish_fragment;
    uint32_t external_wraps;
    _Atomic uint32_t surf_write_begins;
    _Atomic uint32_t surf_write_ends;
    _Atomic uint32_t bo_syncs;
    uint32_t req_streams[16]; /* streams that ran a job, by the CS_*_RES mask they requested */
    uint32_t bad_requests;
};
static struct mock_stats g_st;

/* The bits of REQ_RESOURCE. */
enum { REQ_COMPUTE = 1u, REQ_FRAGMENT = 2u, REQ_TILER = 4u, REQ_IDVS = 8u };
#define REQ_RENDER (REQ_TILER | REQ_IDVS | REQ_FRAGMENT)
static struct {
    uint32_t count, mask, used;
    bool early;
} g_req; /* of the stream being scanned */

static void uses_resource(uint32_t mask) {
    g_req.used |= mask;
    if (mask & ~g_req.mask) g_req.early = true;
}

static bool is_mock_fd(int fd) {
    struct stat st;
    return g_drm_open && fd >= 0 && fstat(fd, &st) == 0 && st.st_dev == g_stand_in.st_dev &&
           st.st_ino == g_stand_in.st_ino;
}

static uint32_t alloc_mock_bo_locked(uint64_t size, bool external, uint32_t kh) {
    uint64_t aligned = (size < 4096u) ? 4096u : ((size + 4095ULL) & ~4095ULL);
    for (uint32_t h = 1u; h < MOCK_MAX_BOS; ++h) {
        if (external && g_bos[h].used && g_bos[h].external && g_bos[h].kernel_handle == kh) {
            if (aligned <= g_bos[h].size) return h;
        }
    }
    for (uint32_t h = 1u; h < MOCK_MAX_BOS; ++h) {
        if (!g_bos[h].used) {
            void *mem = NULL;
            if (posix_memalign(&mem, 4096, (size_t)aligned) != 0) return 0u;
            memset(mem, 0, (size_t)aligned);
            g_bos[h] = (struct mock_bo){
                .used = true, .external = external, .kernel_handle = kh, .size = aligned, .mem = mem};
            return h;
        }
    }
    return 0u;
}

static uint32_t alloc_mock_bo(uint64_t size, bool external, uint32_t kh) {
    pthread_mutex_lock(&g_mock_lock);
    const uint32_t h = alloc_mock_bo_locked(size, external, kh);
    pthread_mutex_unlock(&g_mock_lock);
    return h;
}

/* As the kernel does: a buffer that is mapped for the GPU outlives its handle. */
static void free_mock_bo_locked(uint32_t h) {
    for (unsigned i = 0u; i < MOCK_MAX_MAPS; ++i) {
        if (!g_vmas[i].used || g_vmas[i].bo_handle != h) continue;
        g_bos[h].closed = true;
        return;
    }
    free(g_bos[h].mem);
    memset(&g_bos[h], 0, sizeof(g_bos[h]));
}

/* Whether the GPU can reach the memory of a buffer that the plug-in owns. */
static __attribute__((unused)) bool mock_mapped(uint32_t kernel_handle) {
    bool found = false;
    pthread_mutex_lock(&g_mock_lock);
    for (unsigned i = 0u; i < MOCK_MAX_MAPS; ++i)
        found |= g_vmas[i].used && g_bos[g_vmas[i].bo_handle].external &&
                 g_bos[g_vmas[i].bo_handle].kernel_handle == kernel_handle;
    pthread_mutex_unlock(&g_mock_lock);
    return found;
}

int malum_drm_unmap(uint64_t va, uint64_t size) {
    (void)size;
    pthread_mutex_lock(&g_mock_lock);
    for (unsigned k = 0u; k < MOCK_MAX_MAPS; ++k) {
        if (!g_vmas[k].used || g_vmas[k].va != va) continue;
        const uint32_t h = g_vmas[k].bo_handle;
        g_vmas[k].used = false;
        if (g_bos[h].closed) free_mock_bo_locked(h);
    }
    pthread_mutex_unlock(&g_mock_lock);
    return 0;
}

static uint64_t *mock_va_to_host(uint64_t va, uint32_t size) {
    for (unsigned i = 0u; i < MOCK_MAX_MAPS; ++i) {
        if (!g_vmas[i].used) continue;
        if (va >= g_vmas[i].va && va + size <= g_vmas[i].va + g_vmas[i].size) {
            uint32_t h = g_vmas[i].bo_handle;
            if (h > 0u && h < MOCK_MAX_BOS && g_bos[h].used && g_bos[h].mem) {
                uint64_t off = g_vmas[i].bo_offset + (va - g_vmas[i].va);
                if (off + size <= g_bos[h].size) return (uint64_t *)((uint8_t *)g_bos[h].mem + off);
            }
        }
    }
    return NULL;
}

/* A Valhall resource table pointer carries its entry count in the low bits; an entry is {address, size}.
 * Hardware reads the address of every entry with a size, so none of them may be null. */
static void check_resource_table(uint64_t ptr) {
    const uint32_t count = (uint32_t)(ptr & 63u);
    const uint64_t *entry = count ? mock_va_to_host(ptr & ~63ull, count * 16u) : NULL;
    for (uint32_t i = 0u; entry && i < count; ++i) {
        g_st.tables++;
        if ((uint32_t)entry[2u * i + 1u] && !(entry[2u * i] & 0x0000FFFFFFFFFFFFULL)) g_st.null_tables++;
    }
}

static void scan_cs(uint64_t va, uint32_t size, unsigned depth) {
    if (!va || !size || (size & 7u) || depth > 8u) return;
    const uint64_t *insns = mock_va_to_host(va, size);
    if (!insns) return;
    const uint32_t n = size / 8u;
    uint64_t regs[96] = {0};
    for (uint32_t i = 0u; i < n; ++i) {
        uint64_t insn = insns[i];
        uint32_t op = (uint32_t)((insn >> 56) & 0xFFu);
        g_st.total_insns++;
        switch (op) {
        case 1u: {
            uint32_t dst = (uint32_t)((insn >> 48) & 0x7Fu);
            uint64_t imm = insn & 0x0000FFFFFFFFFFFFULL;
            if (dst + 1u < 96u) {
                regs[dst] = imm & 0xFFFFFFFFULL;
                regs[dst + 1u] = imm >> 32;
            }
            break;
        }
        case 2u: {
            uint32_t dst = (uint32_t)((insn >> 48) & 0x7Fu);
            if (dst < 96u) regs[dst] = insn & 0xFFFFFFFFULL;
            break;
        }
        case 4u:
            g_st.run_compute++;
            uses_resource(REQ_COMPUTE);
            break;
        case 6u:
            g_st.run_idvs++;
            uses_resource(REQ_IDVS);
            check_resource_table(regs[0] | (regs[1] << 32)); /* vertex */
            check_resource_table(regs[4] | (regs[5] << 32)); /* fragment */
            break;
        case 7u:
            g_st.run_fragment++;
            uses_resource(REQ_FRAGMENT);
            break;
        case 8u:
            uses_resource(REQ_TILER);
            break; /* RUN_FULLSCREEN */
        case 9u:
            g_st.finish_tiling++;
            uses_resource(REQ_TILER);
            break;
        case 11u:
            g_st.finish_fragment++;
            break;
        case 34u:
            g_req.count++, g_req.mask = (uint32_t)insn & 15u;
            break;
        case 32u:   /* CALL */
        case 33u: { /* JUMP, to the next chunk of a long stream */
            uint32_t ar = (uint32_t)((insn >> 40) & 0x7Fu);
            uint32_t lr = (uint32_t)((insn >> 32) & 0x7Fu);
            if (ar + 1u < 96u && lr < 96u)
                scan_cs(regs[ar] | (regs[ar + 1u] << 32), (uint32_t)regs[lr], depth + 1u);
            break;
        }
        default:
            break;
        }
    }
}

/* One request must cover all the stream runs: a second one would wait while the first is held. */
static void scan_stream(uint64_t va, uint32_t size) {
    memset(&g_req, 0, sizeof(g_req));
    pthread_mutex_lock(&g_mock_lock);
    scan_cs(va, size, 0u);
    pthread_mutex_unlock(&g_mock_lock);
    if (!g_req.used) return;
    g_st.req_streams[g_req.mask]++;
    if (g_req.count != 1u || g_req.early || ((g_req.mask & ~g_req.used) & REQ_COMPUTE)) g_st.bad_requests++;
}

int is_drm_fd(int fd) {
    struct stat st, own;
    return fd >= 0 && !fstat(fd, &st) && !stat(MOCK_STAND_IN, &own) && st.st_dev == own.st_dev &&
           st.st_ino == own.st_ino;
}

int malum_drm_open(void) {
    if (stat(MOCK_STAND_IN, &g_stand_in) != 0) return -1;
    g_drm_open = true;
    return open(MOCK_STAND_IN, O_RDONLY | O_CLOEXEC);
}
int malum_drm_open_conn(uint32_t conn) {
    (void)conn;
    return malum_drm_open();
}
int malum_drm_wrap_kernel_bo(uint32_t kh, uint64_t sz, int cached) {
    (void)cached;
    uint32_t h = alloc_mock_bo(sz, true, kh);
    if (!h) return -1;
    g_st.external_wraps++;
    return MOCK_PRIME_TOKEN | (int)h;
}
void malum_drm_forget_kernel_bo(uint32_t kh) {
    (void)kh;
}
void malum_drm_drop_unimported_token(int prime_tok) {
    (void)prime_tok;
}
/* Tells a test what the driver asks of the kernel around a job: cache maintenance of a buffer ('C' clean, 'I'
 * invalidate), a surface that is written from now on ('B') or not any more ('E'), and one it asks about ('?')
 * or waits for ('W'). */
static void (*_Atomic on_kernel_sync)(char what, uint32_t id);
static void tell(char what, uint32_t id) {
    void (*fn)(char, uint32_t) = on_kernel_sync;
    if (fn) fn(what, id);
}
static _Atomic uint64_t last_clean_off, last_clean_len;
int malum_drm_bo_sync(uint32_t kh, uint64_t off, uint64_t len, uint32_t op) {
    last_clean_off = off;
    last_clean_len = len;
    if (reject_clean || !g_drm_open) return -1;
    g_st.bo_syncs++;
    tell(op == MALUM_MALI_SYNC_CLEAN_FOR_GPU ? 'C' : 'I', kh);
    return 0;
}
int malum_drm_surface_writing(uint32_t s, int step) {
    tell(step ? 'B' : 'E', s);
    if (!step && reject_end) return -1;
    if (step)
        g_st.surf_write_begins++;
    else
        g_st.surf_write_ends++;
    return 0;
}
static _Atomic int surfaces_busy; /* how many more times the kernel says that another process draws */
int malum_drm_surfaces_wait(const uint32_t *s, unsigned n, unsigned to) {
    if (n > MALUM_MALI_MAX_WAIT_SURFACES) return -1;
    for (unsigned i = 0u; i < n; ++i)
        tell(to > 1u ? 'W' : '?', s[i]);
    if (surfaces_busy > 0) return surfaces_busy--, -1;
    return reject_wait ? -1 : 0;
}
uint64_t malum_drm_surface_size(uint32_t h) {
    return (h > 0u && h < MOCK_MAX_BOS && g_bos[h].used) ? g_bos[h].size : 0u;
}

void *malum_drm_mmap(void *addr, size_t length, int prot, int flags, int fd, long long offset) {
    if (!is_mock_fd(fd)) return mmap(addr, length, prot, flags, fd, (off_t)offset);
    if ((uint64_t)offset >= DRM_PANTHOR_USER_MMIO_OFFSET)
        return mmap(NULL, length, PROT_READ, MAP_PRIVATE | MAP_ANON, -1, 0);
    uint32_t h = (uint32_t)((uint64_t)offset >> 12);
    if (h == 0u || h >= MOCK_MAX_BOS || !g_bos[h].used || length > g_bos[h].size) {
        errno = EINVAL;
        return MAP_FAILED;
    }
    return g_bos[h].mem;
}

int malum_drm_munmap(void *addr, size_t length) {
    bool ours = false;
    pthread_mutex_lock(&g_mock_lock);
    for (unsigned i = 1u; i < MOCK_MAX_BOS; ++i)
        ours |= g_bos[i].used && g_bos[i].mem == addr;
    pthread_mutex_unlock(&g_mock_lock);
    return ours ? 0 : munmap(addr, length);
}

drmVersionPtr drmGetVersion(int fd) {
    if (!is_mock_fd(fd)) return NULL;
    drmVersionPtr v = calloc(1, sizeof(*v));
    v->version_major = 1;
    v->version_minor = 7;
    v->name = strdup("panthor");
    v->name_len = (int)strlen(v->name);
    v->date = strdup("2026");
    v->date_len = 4;
    v->desc = strdup("MockPanthor");
    v->desc_len = 11;
    return v;
}
void drmFreeVersion(drmVersionPtr v) {
    if (!v) return;
    free(v->name);
    free(v->date);
    free(v->desc);
    free(v);
}
int drmGetCap(int fd, uint64_t cap, uint64_t *val) {
    (void)fd;
    *val = (cap == DRM_CAP_SYNCOBJ || cap == DRM_CAP_SYNCOBJ_TIMELINE) ? 1u : 0u;
    return 0;
}
int drmPrimeFDToHandle(int fd, int pfd, uint32_t *h) {
    (void)fd;
    if (!h || pfd < MOCK_PRIME_TOKEN) return errno = EINVAL, -1;
    uint32_t bh = (uint32_t)pfd & ~(uint32_t)MOCK_PRIME_TOKEN;
    if (!bh || bh >= MOCK_MAX_BOS || !g_bos[bh].used) return errno = EINVAL, -1;
    *h = bh;
    return 0;
}
int drmPrimeHandleToFD(int fd, uint32_t h, uint32_t fl, int *pfd) {
    (void)fd, (void)h, (void)fl, (void)pfd;
    return errno = ENOSYS, -1;
}
int drmCloseBufferHandle(int fd, uint32_t h) {
    (void)fd;
    pthread_mutex_lock(&g_mock_lock);
    if (h > 0u && h < MOCK_MAX_BOS && g_bos[h].used && !g_bos[h].external) free_mock_bo_locked(h);
    pthread_mutex_unlock(&g_mock_lock);
    return 0;
}
int drmIoctl(int fd, unsigned long req, void *arg) {
    (void)fd;
    switch (req) {
    case DRM_IOCTL_PANTHOR_DEV_QUERY: {
        struct drm_panthor_dev_query *q = arg;
        if (q->type == DRM_PANTHOR_DEV_QUERY_GPU_INFO) {
            struct drm_panthor_gpu_info gi = {0};
            gi.gpu_id = 0xa8670005u;
            gi.csf_id = 0x10100100u;
            gi.l2_features = 0x07130206u;
            gi.tiler_features = 0x00000809u;
            gi.mem_features = 0x00000001u;
            gi.mmu_features = 0x00002830u;
            gi.thread_features = 0x04010000u; /* these four read from an RK3588S */
            gi.max_threads = 2048u;
            gi.thread_max_workgroup_size = 1024u;
            gi.thread_max_barrier_size = 1024u;
            gi.texture_features[0] = 0xFFFFFFFFu;
            gi.texture_features[1] = 0xFFFFFFFFu;
            gi.as_present = 0xFFu;
            gi.shader_present = 0x0Fu;
            gi.l2_present = 0x01u;
            gi.tiler_present = 0x01u;
            if (q->pointer && q->size)
                memcpy((void *)(uintptr_t)q->pointer, &gi, q->size < sizeof(gi) ? q->size : sizeof(gi));
            q->size = sizeof(gi);
            return 0;
        }
        if (q->type == DRM_PANTHOR_DEV_QUERY_CSIF_INFO) {
            struct drm_panthor_csif_info ci = {.csg_slot_count = 8u,
                                               .cs_slot_count = 8u,
                                               .cs_reg_count = 96u,
                                               .scoreboard_slot_count = 8u,
                                               .unpreserved_cs_reg_count = 4u};
            if (q->pointer && q->size)
                memcpy((void *)(uintptr_t)q->pointer, &ci, q->size < sizeof(ci) ? q->size : sizeof(ci));
            q->size = sizeof(ci);
            return 0;
        }
        if (q->type == DRM_PANTHOR_DEV_QUERY_TIMESTAMP_INFO) {
            struct drm_panthor_timestamp_info ti = {.timestamp_frequency = 24000000ULL,
                                                    .current_timestamp = 1ULL};
            if (q->pointer && q->size)
                memcpy((void *)(uintptr_t)q->pointer, &ti, q->size < sizeof(ti) ? q->size : sizeof(ti));
            q->size = sizeof(ti);
            return 0;
        }
        if (q->type == DRM_PANTHOR_DEV_QUERY_GROUP_PRIORITIES_INFO) {
            struct drm_panthor_group_priorities_info pi = {.allowed_mask = 3u};
            if (q->pointer && q->size)
                memcpy((void *)(uintptr_t)q->pointer, &pi, q->size < sizeof(pi) ? q->size : sizeof(pi));
            q->size = sizeof(pi);
            return 0;
        }
        return errno = EINVAL, -1;
    }
    case DRM_IOCTL_PANTHOR_VM_CREATE: {
        struct drm_panthor_vm_create *a = arg;
        a->id = 1u;
        if (!a->user_va_range || a->user_va_range > (1ULL << 47)) a->user_va_range = (1ULL << 47);
        return 0;
    }
    case DRM_IOCTL_PANTHOR_VM_DESTROY:
    case DRM_IOCTL_PANTHOR_BO_SET_LABEL:
    case DRM_IOCTL_PANTHOR_SET_USER_MMIO_OFFSET:
        return 0;
    case DRM_IOCTL_PANTHOR_VM_GET_STATE:
        ((struct drm_panthor_vm_get_state *)arg)->state = DRM_PANTHOR_VM_STATE_USABLE;
        return 0;
    case DRM_IOCTL_PANTHOR_BO_CREATE: {
        struct drm_panthor_bo_create *a = arg;
        uint32_t h = alloc_mock_bo(a->size, false, 0u);
        if (!h) return errno = ENOMEM, -1;
        a->handle = h;
        a->size = g_bos[h].size;
        return 0;
    }
    case DRM_IOCTL_PANTHOR_BO_MMAP_OFFSET: {
        struct drm_panthor_bo_mmap_offset *a = arg;
        if (!a->handle || a->handle >= MOCK_MAX_BOS || !g_bos[a->handle].used) return errno = EINVAL, -1;
        a->offset = (uint64_t)a->handle << 12;
        return 0;
    }
    case DRM_IOCTL_PANTHOR_BO_QUERY_INFO: {
        struct drm_panthor_bo_query_info *a = arg;
        a->extra_flags =
            (a->handle < MOCK_MAX_BOS && g_bos[a->handle].external) ? DRM_PANTHOR_BO_IS_IMPORTED : 0u;
        return 0;
    }
    case DRM_IOCTL_PANTHOR_VM_BIND: {
        struct drm_panthor_vm_bind *b = arg;
        for (uint32_t i = 0u; i < b->ops.count; ++i) {
            struct drm_panthor_vm_bind_op op;
            memcpy(&op, (const char *)(uintptr_t)b->ops.array + (size_t)i * b->ops.stride, sizeof(op));
            const struct malum_drm_fence done = {0};
            uint32_t ty = op.flags & DRM_PANTHOR_VM_BIND_OP_TYPE_MASK;
            int ret = ty == DRM_PANTHOR_VM_BIND_OP_TYPE_UNMAP ? malum_drm_unmap_later(&op) : 0;
            if (ret == 1) continue;
            if (!ret) ret = malum_drm_do_sync_waits(&op.syncs, NULL);
            if (!ret) ret = malum_drm_do_sync_signals(&op.syncs, &done);
            if (ret) return malum_drm_set_ret(ret);
            if (ty == DRM_PANTHOR_VM_BIND_OP_TYPE_MAP) {
                pthread_mutex_lock(&g_mock_lock);
                for (unsigned k = 0u; k < MOCK_MAX_MAPS; ++k) {
                    if (!g_vmas[k].used) {
                        g_vmas[k] = (struct mock_vma){true, op.bo_handle, op.bo_offset, op.va, op.size};
                        break;
                    }
                }
                pthread_mutex_unlock(&g_mock_lock);
            } else if (ty == DRM_PANTHOR_VM_BIND_OP_TYPE_UNMAP) {
                (void)malum_drm_unmap(op.va, op.size);
            }
        }
        return 0;
    }
    case DRM_IOCTL_PANTHOR_TILER_HEAP_CREATE: {
        struct drm_panthor_tiler_heap_create *a = arg;
        a->handle = g_next_heap++;
        a->tiler_heap_ctx_gpu_va = g_heap_va;
        a->first_heap_chunk_gpu_va = g_heap_va + 0x10000ULL;
        g_heap_va += 0x400000ULL;
        return 0;
    }
    case DRM_IOCTL_PANTHOR_TILER_HEAP_DESTROY:
        return 0;
    case DRM_IOCTL_PANTHOR_GROUP_CREATE:
        groups_made++;
        return malum_drm_set_ret(malum_drm_handle_group_create(arg));
    case DRM_IOCTL_PANTHOR_GROUP_DESTROY:
        groups_gone++;
        return malum_drm_set_ret(
            malum_drm_handle_group_destroy(((struct drm_panthor_group_destroy *)arg)->group_handle));
    case DRM_IOCTL_PANTHOR_GROUP_GET_STATE:
        return malum_drm_set_ret(malum_drm_handle_group_get_state(arg));
    case DRM_IOCTL_PANTHOR_GROUP_SUBMIT: {
        struct drm_panthor_group_submit *gs = arg;
        for (uint32_t i = 0u; i < gs->queue_submits.count; ++i) {
            struct drm_panthor_queue_submit qs;
            memcpy(&qs,
                   (const char *)(uintptr_t)gs->queue_submits.array + (size_t)i * gs->queue_submits.stride,
                   sizeof(qs));
            g_st.submits++;
            if (qs.stream_size) scan_stream(qs.stream_addr, qs.stream_size);
        }
        const int ret = malum_drm_handle_group_submit(gs);
        if (ret) atomic_store(&g_submit_failed, 1); /* as ioctl_panthor() */
        return malum_drm_set_ret(ret);
    }
    default:
        return errno = ENOTTY, -1;
    }
}
