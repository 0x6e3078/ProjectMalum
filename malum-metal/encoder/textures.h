#pragma once

// Private state of the manually reference-counted Metal render encoder.
// Each bound slot owns one reference. Indirect resources are a separate
// ordered set used by the compositor when resolving an argument buffer.
enum {
    MALUM_VERTEX_TEXTURES = 16,
    MALUM_FRAGMENT_TEXTURES = 32,
    MALUM_INDIRECT_TEXTURES = 32,
};

typedef struct {
    MalumV3DTexture *fragment[MALUM_FRAGMENT_TEXTURES];
    MalumV3DTexture *vertex[MALUM_VERTEX_TEXTURES];
    MalumV3DTexture *indirect[MALUM_INDIRECT_TEXTURES];
    uint32_t indirect_count, fragment_mask;
} MalumEncoderTextures;

static inline MalumV3DTexture *malum_as_texture(id object) {
    const char *name = object ? object_getClassName(object) : NULL;
    if (!name || strcmp(name, "MalumV3DTexture")) return nil;
    return (MalumV3DTexture *)object;
}

typedef enum { MALUM_BIND_VERTEX, MALUM_BIND_FRAGMENT } MalumTextureStage;

static void malum_set_textures(MalumEncoderTextures *set, MalumTextureStage stage, NSUInteger first,
                               NSUInteger count, const id *textures) {
    const bool fragment = stage == MALUM_BIND_FRAGMENT;
    const unsigned limit = fragment ? MALUM_FRAGMENT_TEXTURES : MALUM_VERTEX_TEXTURES;
    if (first >= limit) return;
    if (count > limit - first) count = limit - first;
    MalumV3DTexture **slots = fragment ? set->fragment : set->vertex;
    for (unsigned i = 0; i < count; ++i) {
        const unsigned slot = (unsigned)first + i;
        MalumV3DTexture *next = textures ? malum_as_texture(textures[i]) : nil;
        MalumV3DTexture *old = slots[slot];
        if (next == old) continue;
        slots[slot] = [next retain];
        if (fragment) {
            const uint32_t bit = 1u << slot;
            if (next)
                set->fragment_mask |= bit;
            else
                set->fragment_mask &= ~bit;
        }
        [old release];
    }
}

// Metal callers are responsible for resource lifetime. Our compositor
// additionally keeps the first distinct textures alive until encoder teardown.
static void malum_use_textures(MalumEncoderTextures *set, const id *resources, NSUInteger count) {
    if (!resources) return;
    for (NSUInteger i = 0; i < count && set->indirect_count < MALUM_INDIRECT_TEXTURES; ++i) {
        MalumV3DTexture *candidate = malum_as_texture(resources[i]);
        if (!candidate) continue;
        unsigned position = 0;
        while (position < set->indirect_count && set->indirect[position] != candidate)
            ++position;
        if (position == set->indirect_count) set->indirect[set->indirect_count++] = [candidate retain];
    }
}

static void malum_release_textures(MalumEncoderTextures *set) {
    for (unsigned i = 0; i < MALUM_VERTEX_TEXTURES; ++i)
        [set->vertex[i] release];
    for (unsigned i = 0; i < MALUM_FRAGMENT_TEXTURES; ++i)
        [set->fragment[i] release];
    for (unsigned i = 0; i < set->indirect_count; ++i)
        [set->indirect[i] release];
}
