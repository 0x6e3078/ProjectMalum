// SPDX-License-Identifier: MIT
#pragma once
#include "mali_gallium_present.h"

static inline bool malum_scanout_mapped(void) {
    return false;
}

static inline void malum_scanout_publish(mach_port_t connection, MalumV3DTexture *t, bool failed) {
    if (!connection || !t->_iosurface || getenv("MALUM_CPU_ONLY")) return;
    const uint32_t sid = IOSurfaceGetID(t->_iosurface);
    if (!sid) return;
    struct mali_picture p = {.conn = connection, .sid = sid};
    // Only whole, linear, single-plane IOSurfaces. A view can have a different origin.
    if (!failed && t->_conn == connection && !t->_viewOf && !t->_parentBuf && !t->_ioPlane &&
        t->_rvKind == MFCS_TEX_2D && t->_width <= UINT32_MAX && t->_height <= UINT32_MAX &&
        t->_pitch <= UINT32_MAX && t->_pixelFormat <= UINT32_MAX && t->_contents &&
        t->_width == IOSurfaceGetWidth(t->_iosurface) && t->_height == IOSurfaceGetHeight(t->_iosurface) &&
        t->_pitch * t->_height <= IOSurfaceGetAllocSize(t->_iosurface) &&
        IOSurfaceGetPlaneCount(t->_iosurface) <= 1 &&
        t->_contents == IOSurfaceGetBaseAddress(t->_iosurface)) {
        if (!t->_boHandle) (void)malum_tex_ensure_gpu_va(t);
        p.handle = t->_boHandle;
        p.width = t->_width;
        p.height = t->_height;
        p.pitch = t->_pitch;
        p.format = t->_pixelFormat;
        p.clean = rv_tex_is_gpu_clean(t);
    }
    mali_picture_commit(p, p.handle ? [t retain] : nil);
}
