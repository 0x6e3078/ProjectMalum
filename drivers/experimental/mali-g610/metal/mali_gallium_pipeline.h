/* SPDX-License-Identifier: MIT */
/* Internal shared declarations between mali_gallium_pipeline.c and mali_gallium_render.c. */
#pragma once

#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "mali_gallium_ctx.h"

/* The compiled shaders of all pipelines made from the same AIR: they differ only in blending and formats,
 * which are not part of the shader. */
struct mali_program {
    struct mali_program *next;
    uint32_t refs; /* under the lock of the table */
    unsigned char key[64];
    struct mf_air_info vs_info, fs_info;
    struct mali_air_binding_map vs_map, fs_map;
    void *vs_cso, *fs_cso;
};

struct mfrp_pipeline {
    _Atomic uint32_t refs;
    pthread_mutex_t lock;
    _Atomic int state; /* 0 = pending, 1 = translated (NIR ready), 2 = CSOs compiled, -1 = failed */
    bool bg_queued;    /* true while enqueued or running on background compile pool */
    char err[256];

    struct mfrp_pipeline_desc desc;
    char *vs_name, *fs_name;          /* owned, and never NULL */
    uint8_t *vs_bc_copy, *fs_bc_copy; /* owned copies for defer_translation background compile */
    struct mfcs_constants vs_consts, fs_consts;
    bool has_vs_consts, has_fs_consts;
    struct mfrp_linked_function *vs_linked, *fs_linked;
    unsigned vs_linked_count, fs_linked_count;

    struct mf_air_info vs_info, fs_info;
    struct mali_air_binding_map vs_map, fs_map;
    struct nir_shader *vs_nir, *fs_nir;
    unsigned char program_key[64];
    struct mali_program *program; /* owns the CSOs below */
    void *vs_cso, *fs_cso;
    struct pipe_blend_state blend;
};

void mali_pipeline_retain(struct mfrp_pipeline *p);
void mali_pipeline_release(struct mfrp_pipeline *p);
void mali_pipeline_translate_nir(struct mfrp_pipeline *p);
bool mali_pipeline_ensure_csos_locked(struct mali_ctx *ctx, struct mfrp_pipeline *p, char *err,
                                      size_t err_size);
