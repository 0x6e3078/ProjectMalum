#pragma once
#include <stddef.h>

/* What a QuartzCore texture stage reads ("_I<name>"). */
enum {
    RV_IN_NONE = 0,
    RV_IN_SRC,  /* the texture as it is */
    RV_IN_XRG,  /* (.rgb, 1) */
    RV_IN_SAR,  /* .grab: A R G B bytes in a BGRA8 texture */
    RV_IN_SXR,  /* (.gra, 1): X R G B bytes in a BGRA8 texture */
    RV_IN_ARA,  /* .abgr: A B G R bytes in an RGBA8 texture */
    RV_IN_ARX,  /* (.abg, 1): X B G R bytes in an RGBA8 texture */
    RV_IN_RED,  /* .rrrr */
    RV_IN_GRN,  /* .gggg */
    RV_IN_BLU,  /* .bbbb */
    RV_IN_ALP,  /* .aaaa */
    RV_IN_INV,  /* 1 - texture */
    RV_IN_AAA1, /* (.aaa, 1) */
    RV_IN_RRR1, /* (.rrr, 1) */
    RV_IN_RRRG, /* .rrrg */
    RV_IN_DFR,  /* sdf_rgba_image: (A.x r + A.y, A.z g + A.w, A.z b + A.w, 1) */
    RV_IN_DFA,  /* sdf_a_image: (A.x a + A.y, g, b, 1) */
    RV_IN_LAST_TEXTURED = RV_IN_DFA,
    RV_IN_BLK,  /* (0, 0, 0, 1) */
    RV_IN_WHT,  /* (1, 1, 1, 1) */
    RV_IN_ZERO, /* (0, 0, 0, 0) */
    RV_IN_SQR,  /* coverage of a square */
    RV_IN_CIR,  /* coverage of a circle */
    RV_IN_RRG,  /* rr_gaussian_image: shadow of a rounded rectangle */
    RV_IN_REF,  /* rect_field_image: max(|x|, |y|) - 1 */
    RV_IN_RSD,  /* rect_sdf_image: (distance, normal.xy, 1) */
    RV_IN_DST,  /* the current destination pixel */
};
#define RV_IN_TEXTURED(x) ((x) >= RV_IN_SRC && (x) <= RV_IN_LAST_TEXTURED)
/* inputs with parameters in the shader's image_arg */
#define RV_IN_HAS_ARG(x) ((x) == RV_IN_RRG || (x) == RV_IN_RSD || (x) == RV_IN_DFR || (x) == RV_IN_DFA)

/* CA::OGL::ImageFunction. The generic shader selects an input by number, a specialized one by name. */
static const struct {
    unsigned char function;
    char name[4];
    unsigned char input;
} kImageInputs[] = {
    {0, "src", RV_IN_SRC},   {1, "xrg", RV_IN_XRG},   {2, "sar", RV_IN_SAR},   {3, "sxr", RV_IN_SXR},
    {6, "ara", RV_IN_ARA},   {7, "arx", RV_IN_ARX},   {8, "blk", RV_IN_BLK},   {9, "sqr", RV_IN_SQR},
    {10, "cir", RV_IN_CIR},  {14, "rrg", RV_IN_RRG},  {19, "ref", RV_IN_REF},  {20, "rsd", RV_IN_RSD},
    {23, "clr", RV_IN_ZERO}, {24, "red", RV_IN_RED},  {25, "alp", RV_IN_ALP},  {32, "inv", RV_IN_INV},
    {33, "sa1", RV_IN_AAA1}, {34, "sr1", RV_IN_RRR1}, {35, "srg", RV_IN_RRRG}, {37, "wht", RV_IN_WHT},
    {38, "grn", RV_IN_GRN},  {39, "blu", RV_IN_BLU},  {42, "dst", RV_IN_DST},  {46, "dfr", RV_IN_DFR},
    {47, "dfa", RV_IN_DFA},
};

/* RV_IN_NONE: an input the built-in renderer does not know */
static inline int rv_input_for_function(unsigned function) {
    for (size_t i = 0; i < sizeof(kImageInputs) / sizeof(kImageInputs[0]); ++i)
        if (kImageInputs[i].function == function) return kImageInputs[i].input;
    return RV_IN_NONE;
}

static inline int rv_input_for_name(const char *name) {
    for (size_t i = 0; i < sizeof(kImageInputs) / sizeof(kImageInputs[0]); ++i) {
        const char *k = kImageInputs[i].name;
        if (name[0] == k[0] && name[1] == k[1] && name[2] == k[2]) return kImageInputs[i].input;
    }
    return RV_IN_NONE;
}
