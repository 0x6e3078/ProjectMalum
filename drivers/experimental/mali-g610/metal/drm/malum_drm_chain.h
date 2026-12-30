/* SPDX-License-Identifier: MIT */
/* Several command streams in one kernel submission: a stream that calls the others one after another, and notes
 * each one that has finished. The kernel gives a submission MALUM_MALI_MAX_TIMEOUT_US as a whole, so the first
 * stream always runs, and none starts later than MALUM_DRM_CHAIN_START_US. The rest is for another submission. */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include <IOKit/IOKitLib.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MALUM_DRM_CHAIN_MAX 64u
#define MALUM_DRM_CHAIN_START_US 1000000u

struct malum_drm_stream {
    uint64_t va;
    uint32_t size;
};

/* One group's memory for it, in use by one submission at a time. */
struct malum_drm_chain {
    uint32_t handle; /* of the kernel, 0 = none */
    uint64_t va;
    uint64_t *cpu;
};

/* `slot` picks the GPU address, below MALUM_DRM_MAX_GROUPS. */
bool malum_drm_chain_open(struct malum_drm_chain *chain, io_connect_t conn, unsigned slot);
void malum_drm_chain_close(struct malum_drm_chain *chain, io_connect_t conn);
/* Returns the stream to submit, for 2 to MALUM_DRM_CHAIN_MAX streams. */
struct malum_drm_stream malum_drm_chain_write(struct malum_drm_chain *chain,
                                              const struct malum_drm_stream *streams, unsigned count);
/* How many of the first streams finished without an error, once the kernel is done with the submission. */
unsigned malum_drm_chain_finished(const struct malum_drm_chain *chain, unsigned count);

#ifdef __cplusplus
}
#endif
