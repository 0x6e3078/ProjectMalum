// SPDX-License-Identifier: MIT
#pragma once
#include <IOKit/IOKitLib.h>
#include "mali_gallium_present.h"

#include "rk3588_mali_uapi.h"

enum mali_fallback {
    SHOW_THREAD,
    WAIT_FAILED,
    UNKNOWN_SURFACE,
    SOURCE_FAILED,
    UNSUPPORTED,
    WRONG_CONTEXT,
    ACQUIRE_FAILED,
    BAD_PLANE,
    IMPORT_FAILED,
    LOST_JOB,
    FINISH_FAILED,
    CANCEL_FAILED
};
void mali_scanout_fallback(enum mali_fallback reason, kern_return_t status);

// The replay thread drains older fences before
// sampling the sequence so only the blit's streams can advance it.
void mali_queue_wait_submitted(void);
uint64_t malum_drm_stream_sequence(void);
