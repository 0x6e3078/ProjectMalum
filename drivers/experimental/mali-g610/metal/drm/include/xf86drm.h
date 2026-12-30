/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Minimal libdrm header for building Mesa's Gallium Panfrost (Panthor kmod) natively on macOS.
 * Matches the subset of libdrm functions implemented by malum_drm_mali.c. */
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "drm-uapi/drm.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Open the RK3588 Mali GPU device and return a stand-in DRM file descriptor, or -1 with errno. */
int malum_drm_open(void);
/* The same on a connection that the caller has opened, so that both can use its buffers. The kernel takes one call at
 * a time per connection: from then on the caller leaves the calls to this layer. */
int malum_drm_open_conn(uint32_t conn);
/* Size in bytes of the buffer behind a DRM handle. */
uint64_t malum_drm_surface_size(uint32_t handle);
/* Register an existing Metal-owned kernel BO handle (MALUM_MALI_BO_ALLOC or _BO_IMPORT_IOSURFACE)
 * as a zero-copy PRIME token for Gallium screen->resource_from_handle(). Returns a PRIME token >= 0x40000000
 * or -1 on error. Releasing via drmCloseBufferHandle() drops only the DRM alias, never the kernel BO. */
int malum_drm_wrap_kernel_bo(uint32_t kernel_handle, uint64_t size_bytes, int cached);
/* Drop a cached kernel BO alias from the lookup table before Metal destroys the kernel BO. */
void malum_drm_forget_kernel_bo(uint32_t kernel_handle);
/* Release a PRIME token ONLY if Mesa never imported it via drmPrimeFDToHandle(). */
void malum_drm_drop_unimported_token(int prime_token);
/* Cache maintenance for cached kernel BOs (0 = CLEAN_FOR_GPU, 1 = INV_FOR_CPU, 2 = CLEAN_INV). */
int malum_drm_bo_sync(uint32_t kernel_handle, uint64_t offset, uint64_t length, uint32_t sync_op);
/* Cross-process IOSurface GPU-write tracking. */
int malum_drm_surface_writing(uint32_t surface, int step);
int malum_drm_surfaces_wait(const uint32_t *surfaces, unsigned count, unsigned timeout_us);
/* Check the singleton frontend's last flush. A failed flush cancels queued streams.
 * -ETIMEDOUT means a kernel submission is still outstanding. */
int malum_drm_check_submission(int fence_ok);
/* Accept new submissions after a loss. Call it once the lost group was replaced.
 * Returns -EIO if the VM is unusable, no group is left, or one is still lost or running. */
int malum_drm_clear_loss(void);
/* A submission was refused or lost, and malum_drm_clear_loss() has not run since. */
int malum_drm_submission_failed(void);
/* Waits for queued work including deferred unmaps. A failed unmap returns -EIO. */
int malum_drm_idle(void);
int malum_drm_syncobj_lost(uint32_t handle);
/* Mesa os_mmap / os_munmap hooks (mesa-patches/0001-panfrost-macos-build.patch). */
void *malum_drm_mmap(void *address, size_t length, int prot, int flags, int fd, long long offset);
int malum_drm_munmap(void *address, size_t length);

typedef struct _drmVersion {
    int version_major, version_minor, version_patchlevel;
    int name_len;
    char *name;
    int date_len;
    char *date;
    int desc_len;
    char *desc;
} drmVersion, *drmVersionPtr;

drmVersionPtr drmGetVersion(int fd);
void drmFreeVersion(drmVersionPtr version);
int drmGetCap(int fd, uint64_t capability, uint64_t *value);
int drmIoctl(int fd, unsigned long request, void *arg);
int drmCloseBufferHandle(int fd, uint32_t handle);
int drmPrimeHandleToFD(int fd, uint32_t handle, uint32_t flags, int *prime_fd);
int drmPrimeFDToHandle(int fd, int prime_fd, uint32_t *handle);

int drmSyncobjCreate(int fd, uint32_t flags, uint32_t *handle);
int drmSyncobjDestroy(int fd, uint32_t handle);
int drmSyncobjHandleToFD(int fd, uint32_t handle, int *obj_fd);
int drmSyncobjFDToHandle(int fd, int obj_fd, uint32_t *handle);
int drmSyncobjImportSyncFile(int fd, uint32_t handle, int sync_file_fd);
int drmSyncobjExportSyncFile(int fd, uint32_t handle, int *sync_file_fd);
int drmSyncobjWait(int fd, uint32_t *handles, unsigned num_handles, int64_t timeout_nsec, unsigned flags,
                   uint32_t *first_signaled);
int drmSyncobjReset(int fd, const uint32_t *handles, uint32_t handle_count);
int drmSyncobjSignal(int fd, const uint32_t *handles, uint32_t handle_count);
int drmSyncobjTimelineWait(int fd, uint32_t *handles, uint64_t *points, unsigned num_handles,
                           int64_t timeout_nsec, unsigned flags, uint32_t *first_signaled);
int drmSyncobjTimelineSignal(int fd, const uint32_t *handles, uint64_t *points, uint32_t handle_count);
int drmSyncobjQuery(int fd, uint32_t *handles, uint64_t *points, uint32_t handle_count);
int drmSyncobjQuery2(int fd, uint32_t *handles, uint64_t *points, uint32_t handle_count, uint32_t flags);
int drmSyncobjTransfer(int fd, uint32_t dst_handle, uint64_t dst_point, uint32_t src_handle,
                       uint64_t src_point, uint32_t flags);

#ifdef __cplusplus
}
#endif
