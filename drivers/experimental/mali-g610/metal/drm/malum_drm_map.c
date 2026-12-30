/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* CPU mappings of kernel buffers, shared by Mesa's shim and the Metal plug-in.
 *
 * IOKit gives a process one mapping per buffer: a second map returns the first address, and one
 * unmap ends it for everybody. So the users are counted here. Mesa also unmaps every buffer that
 * it puts back in its cache, at least one kernel call per frame. Its own buffers therefore stay
 * mapped until they are freed.
 *
 * Every pass maps, unmaps and cleans several buffers, and WindowServer has many hundreds, so both lookups are hashed.
 */
#include <stdbool.h>
#include <stdlib.h>

#include "malum_drm_internal.h"

#define BUCKETS 1024u
#define CACHE_LINE 64u
/* A longer clean goes to the kernel: it would keep the lock, and there the call no longer counts. */
#define USER_CLEAN_MAX (128u * 1024u)

struct bo_map {
    struct bo_map *next_handle, *next_at;
    mach_vm_address_t at;
    mach_vm_size_t size;
    io_connect_t conn;
    uint32_t handle, users;
    bool external; /* the plug-in frees it, so an unused mapping can't wait for drmCloseBufferHandle */
};

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER; /* also held over the IOKit calls */
static struct bo_map *g_by_handle[BUCKETS], *g_by_at[BUCKETS];

static struct bo_map **handle_bucket(uint32_t handle) {
    return &g_by_handle[handle % BUCKETS];
}
static struct bo_map **at_bucket(mach_vm_address_t at) {
    return &g_by_at[(at >> 14) % BUCKETS];
}

static struct bo_map *find_locked(io_connect_t conn, uint32_t handle) {
    struct bo_map *m = *handle_bucket(handle);
    while (m && (m->handle != handle || m->conn != conn))
        m = m->next_handle;
    return m;
}

static kern_return_t end_locked(struct bo_map *m) {
    malum_drm_kernel_enter();
    const kern_return_t kr = IOConnectUnmapMemory64(m->conn, m->handle, mach_task_self(), m->at);
    malum_drm_kernel_leave();
    if (kr != KERN_SUCCESS) return kr;
    struct bo_map **link = handle_bucket(m->handle);
    while (*link != m)
        link = &(*link)->next_handle;
    *link = m->next_handle;
    for (link = at_bucket(m->at); *link != m;)
        link = &(*link)->next_at;
    *link = m->next_at;
    free(m);
    return kr;
}

kern_return_t malum_bo_map(io_connect_t conn, uint32_t handle, uint32_t options, mach_vm_address_t *at,
                           mach_vm_size_t *size) {
    kern_return_t kr = KERN_SUCCESS;
    pthread_mutex_lock(&g_lock);
    struct bo_map *m = find_locked(conn, handle);
    if (!m) {
        m = calloc(1u, sizeof(*m));
        kr = kIOReturnNoMemory;
        if (m) {
            malum_drm_kernel_enter();
            kr = IOConnectMapMemory64(conn, handle, mach_task_self(), &m->at, &m->size, options);
            malum_drm_kernel_leave();
        }
        if (kr == KERN_SUCCESS) {
            m->conn = conn;
            m->handle = handle;
            m->next_handle = *handle_bucket(handle);
            *handle_bucket(handle) = m;
            m->next_at = *at_bucket(m->at);
            *at_bucket(m->at) = m;
        } else {
            free(m);
        }
    }
    if (kr == KERN_SUCCESS) {
        m->users++;
        *at = m->at;
        *size = m->size;
    }
    pthread_mutex_unlock(&g_lock);
    return kr;
}

static kern_return_t unmap_locked(struct bo_map *m, bool keep) {
    if (!m || !m->users) return kIOReturnBadArgument;
    if (m->users == 1u && !keep) return end_locked(m);
    --m->users;
    return KERN_SUCCESS;
}

kern_return_t malum_bo_unmap(io_connect_t conn, uint32_t handle, int keep) {
    pthread_mutex_lock(&g_lock);
    const kern_return_t kr = unmap_locked(find_locked(conn, handle), keep);
    pthread_mutex_unlock(&g_lock);
    return kr;
}

void malum_bo_mark_external(io_connect_t conn, uint32_t handle) {
    pthread_mutex_lock(&g_lock);
    struct bo_map *m = find_locked(conn, handle);
    if (m) m->external = true;
    pthread_mutex_unlock(&g_lock);
}

int malum_bo_unmap_at(io_connect_t conn, const void *address, kern_return_t *kr) {
    const mach_vm_address_t at = (mach_vm_address_t)(uintptr_t)address;
    pthread_mutex_lock(&g_lock);
    struct bo_map *m = *at_bucket(at);
    while (m && (m->at != at || m->conn != conn))
        m = m->next_at;
    const int found = m && m->users;
    if (found) *kr = unmap_locked(m, !m->external);
    pthread_mutex_unlock(&g_lock);
    return found;
}

/* EL0 may clean lines that it can read (SCTLR_EL1.UCI). That works on the physical address, so it also covers what other
 * mappings and other cores wrote, as the kernel's clean does, and costs 0.2 us instead of 4.5. */
int malum_bo_clean(io_connect_t conn, uint32_t handle, uint64_t offset, uint64_t length) {
    int done = 0;
    pthread_mutex_lock(&g_lock);
    const struct bo_map *m = find_locked(conn, handle);
    if (m && offset < m->size) {
        const uint64_t bytes = length ? length : m->size - offset;
        if (bytes <= m->size - offset && bytes <= USER_CLEAN_MAX) {
            const uintptr_t end = (uintptr_t)m->at + offset + bytes;
            for (uintptr_t p = ((uintptr_t)m->at + offset) & ~(uintptr_t)(CACHE_LINE - 1u); p < end;
                 p += CACHE_LINE)
                __asm__ volatile("dc cvac, %0" ::"r"(p) : "memory");
            __asm__ volatile("dsb sy" ::: "memory");
            done = 1;
        }
    }
    pthread_mutex_unlock(&g_lock);
    return done;
}

kern_return_t malum_bo_unmap_unused(io_connect_t conn, uint32_t handle) {
    pthread_mutex_lock(&g_lock);
    struct bo_map *m = find_locked(conn, handle);
    /* A live mapping must go away on its final munmap, even after BO_FREE. */
    if (m) m->external = true;
    const kern_return_t kr = m && !m->users ? end_locked(m) : KERN_SUCCESS;
    pthread_mutex_unlock(&g_lock);
    return kr;
}
