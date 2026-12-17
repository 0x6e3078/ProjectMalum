#pragma once
#include <stddef.h>
#include <stdint.h>

// Fixed vertex and uniform layouts consumed by the shader recipes.
// The compact mesh form stops at the UV pair.
typedef struct {
    float x, y, u, v;
    float r, g, b, a;
} MalumQuadVertex;

typedef struct {
    float px, py, pz, nx, ny, nz;
    float r, g, b, a, u, v;
} MalumMeshVertex;

typedef struct {
    float mvp[16], model[16];
    float lightDir[4], camPos[4];
    uint32_t texW, texH, texPitchU32, texFlags;
} MalumMeshUniforms;

typedef struct {
    uint32_t w, h, pitchU32;
    uint32_t flags, pitch1Bytes;
} MalumQuadUniforms;

_Static_assert(sizeof(MalumQuadVertex) == 32, "quad vertex stride");
_Static_assert(sizeof(MalumMeshVertex) == 48 && offsetof(MalumMeshVertex, u) == 40, "mesh UV layout");
_Static_assert(sizeof(MalumMeshUniforms) == 176 && offsetof(MalumMeshUniforms, texW) == 160, "mesh uniforms");
_Static_assert(sizeof(MalumQuadUniforms) == 20 && offsetof(MalumQuadUniforms, pitch1Bytes) == 16,
               "quad uniforms");
