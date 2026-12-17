/* mfv3d_offline.c - offline backend for tests on the development Mac.
 *
 * BOs are host allocations placed at fake, page-aligned GPU addresses in a
 * 32-bit space (like the V3D MMU's). Submissions are copied into a log so a
 * test can decode/validate them. GET_PARAM answers with the identity of the
 * Raspberry Pi 5 V3D as the Malum kernel reports it (V3D 7.1.7, 1 core,
 * 4 slices x 4 QPUs). */
#include "mfv3d_offline.h"

#include <stdlib.h>
#include <string.h>

#include "drm-uapi/v3d_drm.h"

static bool off_bo_alloc_ex(void *ctx, uint32_t size, const char *name, bool need_map, struct mf_bo *out) {
    struct mf_offline *o = ctx;
    (void)name;
    if (o->bo_count >= MF_OFFLINE_MAX_BOS) return false;
    void *mem = NULL;
    if (need_map) {
        if (posix_memalign(&mem, 4096, size) != 0) return false;
        memset(mem, 0, size);
    }
    out->handle = o->bo_count + 1;
    out->offset = o->next_va;
    out->size = size;
    out->map = mem;
    out->no_sync = !need_map;
    /* leave a guard page between BOs so overruns show up as lookup failures */
    o->next_va += size + 4096;
    o->bos[o->bo_count++] = out;
    return true;
}

static bool off_bo_alloc(void *ctx, uint32_t size, const char *name, struct mf_bo *out) {
    return off_bo_alloc_ex(ctx, size, name, true, out);
}

static void off_bo_free(void *ctx, struct mf_bo *bo) {
    struct mf_offline *o = ctx;
    for (uint32_t i = 0; i < o->bo_count; i++) {
        if (o->bos[i] == bo) {
            o->bos[i] = o->bos[--o->bo_count];
            break;
        }
    }
    free(bo->map);
    bo->map = NULL;
}

static bool off_submit_cl(void *ctx, const struct mf_submit_cl *submit) {
    struct mf_offline *o = ctx;
    if (o->cl_count >= MF_OFFLINE_MAX_SUBMITS) return false;
    o->cl[o->cl_count++] = *submit;
    return true;
}

static bool off_submit_tfu(void *ctx, const struct mf_submit_tfu *submit) {
    struct mf_offline *o = ctx;
    if (o->tfu_count >= MF_OFFLINE_MAX_SUBMITS) return false;
    o->tfu[o->tfu_count++] = *submit;
    return true;
}

static bool off_submit_csd(void *ctx, const struct mf_submit_csd *submit) {
    struct mf_offline *o = ctx;
    if (o->csd_count >= MF_OFFLINE_MAX_SUBMITS) return false;
    o->csd[o->csd_count++] = *submit;
    return true;
}

static bool off_wait_idle(void *ctx) {
    (void)ctx;
    return true;
}

static bool off_get_param(void *ctx, uint32_t param, uint64_t *value) {
    struct mf_offline *o = ctx;
    switch (param) {
    case DRM_V3D_PARAM_V3D_CORE0_IDENT0:
        *value = o->core_ident0;
        return true;
    case DRM_V3D_PARAM_V3D_CORE0_IDENT1:
        *value = o->core_ident1;
        return true;
    case DRM_V3D_PARAM_V3D_HUB_IDENT3:
        *value = o->hub_ident3;
        return true;
    case DRM_V3D_PARAM_SUPPORTS_TFU:
    case DRM_V3D_PARAM_SUPPORTS_CSD:
    case DRM_V3D_PARAM_SUPPORTS_CACHE_FLUSH:
        *value = 1;
        return true;
    default:
        return false;
    }
}

const struct mf_backend_ops mf_offline_ops = {
    .bo_alloc = off_bo_alloc,
    .bo_alloc_ex = off_bo_alloc_ex,
    .bo_free = off_bo_free,
    .submit_cl = off_submit_cl,
    .submit_tfu = off_submit_tfu,
    .submit_csd = off_submit_csd,
    .wait_idle = off_wait_idle,
    .get_param = off_get_param,
};

void mf_offline_init(struct mf_offline *o) {
    memset(o, 0, sizeof(*o));
    o->next_va = 0x00100000u;
    /* CORE0_IDENT0: 'V3D' tech id + major version in [31:24] */
    o->core_ident0 = (7u << 24) | 0x443356u;
    /* CORE0_IDENT1: minor [3:0], NSLC [7:4], QUPS [11:8], VPM size/8K [31:28] */
    o->core_ident1 = (2u << 28) | (4u << 8) | (4u << 4) | 1u;
    /* HUB_IDENT3: IPREV (revision) [15:8], compat rev [23:16] */
    o->hub_ident3 = (7u << 8);
}
