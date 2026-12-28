/* Minimal xf86drm.h so Mesa's src/broadcom/common builds on Darwin.
 *
 * Mesa's v3d_util.h only needs drmIoctl() for the (optional) v3d_ioctl() helper. On macOS
 * there is no DRM device; the Malum driver talks to the kernel through an IOKit user client
 * through the shim
 * (drivers/v3d71/metal/v3d/mfv3d_device.c) that maps DRM_IOCTL_V3D_* onto IOConnectCallMethod selectors.
 */
#ifndef METAL_FULL_COMPAT_XF86DRM_H
#define METAL_FULL_COMPAT_XF86DRM_H

#include <errno.h>

#ifdef __cplusplus
extern "C" {
#endif

int malum_drm_ioctl(int fd, unsigned long request, void *arg);

static inline int drmIoctl(int fd, unsigned long request, void *arg) {
    return malum_drm_ioctl(fd, request, arg);
}

#ifdef __cplusplus
}
#endif

#endif
