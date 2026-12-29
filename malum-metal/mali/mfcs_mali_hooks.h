#pragma once
/* Compile-time backend hooks routing mfcs.c to ARM Mali-G610 MP4 (Valhall Gen 10)
 * when built with -DMALUM_MALI_COMPUTE=1 for RK3588. Leaves Pi 5 V3D builds untouched.
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include "mfv3d.h"

#ifdef __cplusplus
extern "C" {
#endif

struct mf_backend_ops;
struct nir_shader;
struct nir_shader_compiler_options;

int mfcs_mali_init(uint32_t conn);
bool mf_mali_device_init(struct mf_device *dev, const struct mf_backend_ops *ops, void *backend);
bool mf_mali_compute_compile(struct mf_device *dev, struct nir_shader *cs, uint32_t tex_32bit_mask,
                             struct mf_compute_pipeline *out, FILE *log);
bool mf_mali_compute_run(struct mf_device *dev, const struct mf_compute_dispatch *disp);
void mf_mali_compute_destroy(struct mf_device *dev, struct mf_compute_pipeline *p);
uint64_t mf_mali_last_job_us(void);
uint64_t mf_mali_last_render_us(void);

/* Mali-G610 3D Render Pipeline hooks (mfrp_mali_compile.cpp / mfrp_mali.cpp). */
bool mf_mali_render_compile(struct mf_device *dev, struct nir_shader *vs, struct nir_shader *fs, uint32_t nattrs,
                            const uint8_t *attr_loc, const uint8_t *attr_type, const uint8_t *attr_comps,
                            const enum mf_format *rt_fmt, uint32_t nrt, const struct mf_fs_ms *ms,
                            struct mf_render_pipeline *out, FILE *log);
void mf_mali_render_destroy(struct mf_device *dev, struct mf_render_pipeline *p);
bool mf_mali_job_begin_targets_layers(struct mf_device *dev, struct mf_job *job, struct mf_job_pool *pool,
                                      const struct mf_rt_target *rts, uint32_t nrt, uint32_t width, uint32_t height,
                                      uint32_t samples, uint32_t layers);
void mf_mali_job_set_zs_targets(struct mf_job *job, const struct mf_zs_target targets[2],
                                enum mf_format depth_format, float clear_depth, uint8_t clear_stencil);
bool mf_mali_job_draw(struct mf_job *job, const struct mf_draw *draw);
uint32_t mf_mali_job_draw_new_bos(const struct mf_job *job, const struct mf_draw *draw);
bool mf_mali_job_has_room(const struct mf_job *job, uint32_t bcl_bytes, uint32_t indirect_bytes);
bool mf_mali_job_end(struct mf_job *job, struct mf_submit_cl *submit);
bool mf_mali_submit_cl(void *ctx, const struct mf_submit_cl *submit);
void mf_mali_job_destroy(struct mf_job *job);
void mf_mali_job_pool_finish(struct mf_device *dev, struct mf_job_pool *pool);
bool mali_3d_blend_can_ff(enum mf_format fmt, uint8_t mode, uint8_t src_f, uint8_t dst_f, bool is_alpha);

static inline void mf_mali_job_noop_cover(struct mf_job *job, const struct mf_rect *touch, uint32_t ntouch,
                                          const struct mf_rect *full, uint32_t nfull) {
    (void)job;
    (void)touch;
    (void)ntouch;
    (void)full;
    (void)nfull;
}
static inline void mf_mali_job_noop_count(struct mf_job *job, struct mf_bo *bo, uint32_t offset) {
    (void)job;
    (void)bo;
    (void)offset;
}
static inline void mf_mali_job_noop_part(struct mf_job *job) { (void)job; }
static inline bool mf_mali_job_noop_copy_rt0(struct mf_job *job, const struct mf_surface *dst) {
    (void)job;
    (void)dst;
    return false;
}
static inline struct mf_rect mf_mali_job_touched(const struct mf_job *job) {
    struct mf_rect r = {0, 0, job ? (int)job->width : 0, job ? (int)job->height : 0};
    return r;
}
static inline uint64_t mf_mali_job_render_px(const struct mf_job *job) {
    return job ? (uint64_t)job->width * (uint64_t)job->height : 0ULL;
}
static inline void *mf_mali_air_cache_read(struct mf_device *dev, const uint8_t digest[32], size_t *n) {
    (void)dev;
    (void)digest;
    if (n) *n = 0;
    return NULL;
}
static inline void mf_mali_air_cache_write(struct mf_device *dev, const uint8_t digest[32], const void *data,
                                           size_t n) {
    (void)dev;
    (void)digest;
    (void)data;
    (void)n;
}
static inline bool mf_mali_set_shader_cache_dir(struct mf_device *dev, const char *dir) {
    (void)dev;
    (void)dir;
    return false;
}

/* Also exposed for host compiler regression tests. */
bool mf_mali_lower_and_compile_nir(struct nir_shader *cs, uint32_t *out_code_qwords, uint16_t *out_preload,
                                   uint16_t *out_work_regs, uint32_t *out_tls_size, uint32_t *out_wls_size,
                                   uint32_t *out_fau_slots, uint8_t *out_reg_alloc, uint64_t **out_code,
                                   FILE *log);

#ifdef MALUM_MALI_COMPUTE
#define mf_device_init               mf_mali_device_init
#define mf_compute_compile           mf_mali_compute_compile
#define mf_compute_run               mf_mali_compute_run
#define mf_compute_destroy           mf_mali_compute_destroy
#define mf_pipeline_destroy          mf_mali_render_destroy
#define mf_job_begin_targets_layers  mf_mali_job_begin_targets_layers
#define mf_job_set_zs_targets        mf_mali_job_set_zs_targets
#define mf_job_draw                  mf_mali_job_draw
#define mf_job_draw_new_bos          mf_mali_job_draw_new_bos
#define mf_job_has_room              mf_mali_job_has_room
#define mf_job_end                   mf_mali_job_end
#define mf_job_destroy               mf_mali_job_destroy
#define mf_job_pool_finish           mf_mali_job_pool_finish
#define mf_job_cover                 mf_mali_job_noop_cover
#define mf_job_count_samples         mf_mali_job_noop_count
#define mf_job_new_part              mf_mali_job_noop_part
#define mf_job_copy_rt0              mf_mali_job_noop_copy_rt0
#define mf_job_touched               mf_mali_job_touched
#define mf_job_render_px             mf_mali_job_render_px
#define mf_air_cache_read            mf_mali_air_cache_read
#define mf_air_cache_write           mf_mali_air_cache_write
#define mf_device_set_shader_cache_dir mf_mali_set_shader_cache_dir
#endif

#ifdef __cplusplus
}
#endif
