#ifndef MFV3D_OFFLINE_H
#define MFV3D_OFFLINE_H

#include "mfv3d.h"

#ifdef __cplusplus
extern "C" {
#endif

#define MF_OFFLINE_MAX_BOS 1024
#define MF_OFFLINE_MAX_SUBMITS                                                                               \
    2048 /* jobs recorded per run (test_mfcs: one per mip level of 36 2D and 48 3D textures, ...) */

struct mf_offline {
    uint32_t next_va;
    struct mf_bo *bos[MF_OFFLINE_MAX_BOS];
    uint32_t bo_count;
    struct mf_submit_cl cl[MF_OFFLINE_MAX_SUBMITS];
    uint32_t cl_count;
    struct mf_submit_tfu tfu[MF_OFFLINE_MAX_SUBMITS];
    uint32_t tfu_count;
    struct mf_submit_csd csd[MF_OFFLINE_MAX_SUBMITS];
    uint32_t csd_count;
    uint32_t core_ident0, core_ident1, hub_ident3;
};

extern const struct mf_backend_ops mf_offline_ops;
void mf_offline_init(struct mf_offline *o);

#ifdef __cplusplus
}
#endif

#endif
