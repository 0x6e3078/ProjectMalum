#pragma once
/* Compile-time backend hooks routing mfcs.c to ARM Mali-G610 MP4 (Valhall Gen 10)
 * when built with -DMALUM_MALI_COMPUTE=1 for RK3588. Leaves Pi 5 V3D builds untouched.
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

struct mf_device;
struct mf_backend_ops;
struct mf_compute_pipeline;
struct mf_compute_dispatch;
struct nir_shader;
struct nir_shader_compiler_options;

int mfcs_mali_init(uint32_t conn);
bool mf_mali_device_init(struct mf_device *dev, const struct mf_backend_ops *ops, void *backend);
bool mf_mali_compute_compile(struct mf_device *dev, struct nir_shader *cs, uint32_t tex_32bit_mask,
                             struct mf_compute_pipeline *out, FILE *log);
bool mf_mali_compute_run(struct mf_device *dev, const struct mf_compute_dispatch *disp);
void mf_mali_compute_destroy(struct mf_device *dev, struct mf_compute_pipeline *p);
uint64_t mf_mali_last_job_us(void);

/* Also exposed for host compiler regression tests. */
bool mf_mali_lower_and_compile_nir(struct nir_shader *cs, uint32_t *out_code_qwords, uint16_t *out_preload,
                                   uint16_t *out_work_regs, uint32_t *out_tls_size, uint32_t *out_wls_size,
                                   uint32_t *out_fau_slots, uint8_t *out_reg_alloc, uint64_t **out_code,
                                   FILE *log);

#ifdef MALUM_MALI_COMPUTE
#define mf_device_init      mf_mali_device_init
#define mf_compute_compile  mf_mali_compute_compile
#define mf_compute_run      mf_mali_compute_run
#define mf_compute_destroy  mf_mali_compute_destroy
#endif

#ifdef __cplusplus
}
#endif
