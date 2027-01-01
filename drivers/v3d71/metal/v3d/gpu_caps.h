#pragma once
#include <stdint.h>

// Capabilities of the V3D 7.1 back end and hardware. Each constant lets the compiler drop
// paths that a GPU without that feature cannot reach, leaving the V3D object code unchanged.
enum {
    MALUM_GPU_HAS_TFU = 1,
    MALUM_GPU_HAS_COMPOSITOR = 1,
    MALUM_GPU_HAS_PASS_MERGE = 1,
    MALUM_GPU_HAS_PASS_SPLIT = 1,
    MALUM_GPU_HAS_TILE_OPT = 1,
    MALUM_GPU_NEEDS_EXACT_SAMPLING = 1,
    MALUM_GPU_HAS_UIF_SHADOWS = 1,
    MALUM_GPU_HAS_IOKIT_DIAG = 1,
    MALUM_GPU_HAS_COMBINED_DS_TEXTURE = 1,
    MALUM_GPU_MAX_SAMPLE_COUNT = 4u,
    // Fixed max threads per threadgroup; 0 queries mfcs_pipeline_max_threads(NULL) at run time.
    MALUM_GPU_MAX_COMPUTE_THREADS = 1024u,
};
