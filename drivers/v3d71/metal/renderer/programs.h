#pragma once

#include <stdint.h>
#include "../shaders/bindings.h"

// All program offsets are relative to one resident allocation. No pointers
// to the build host or per-device metadata are needed in this table.
typedef struct {
    uint16_t byte_offset, first_uniform, uniform_count;
    uint8_t threads, single_seg;
    uint8_t vpm_in, vpm_out, As, Ve;
    uint8_t num_inputs, writes_z, disable_ez, uses_center_w, lock_sb, impl_pl;
    uint8_t vattr_sizes[4];
} MalumProgram;

typedef struct {
    MalumProgram coordinate, vertex, fragment;
} MalumPipeline;

typedef struct {
    uint32_t kind, value;
} MalumUniform;
typedef struct {
    uint16_t first_word, count;
} MalumUpload;

#include <malum_programs.h>
