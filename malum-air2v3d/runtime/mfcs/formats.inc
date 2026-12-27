/* Metal pixel formats and how each is read and written.
 * Part of mfcs.c, which is compiled as a whole. */
/* ---- formats -------------------------------------------------------------- */

enum fmt_id {
    F_NONE = 0,
    F_RGBA8,
    F_BGRA8,
    F_R8,
    F_A8,
    F_RG8,
    F_RGBA16F,
    F_RG16F,
    F_R16F,
    F_RGBA32F,
    F_RG32F,
    F_R32F,
    F_RGBA16UN,
    F_RG16UN,
    F_R16UN,
    F_RGB10A2,
    F_GBGR422,   /* MTLPixelFormatGBGR422 (240): bytes Y'0 Cb Y'1 Cr ('yuvs'); read-only */
    F_BGRG422,   /* MTLPixelFormatBGRG422 (241): bytes Cb Y'0 Cr Y'1 ('2vuy'); read-only */
    /* Adopted from Pectin MIT commit e4f069e2 (Cosmo/pectin). */
    F_X420,      /* MTLPixelFormatRGB10_420_2P (543): raw 'x420' values, Cb Cr plane bound as level 1; read-only */
    F_R32UI,     /* MTLPixelFormatR32Uint (53): written (VideoToolbox packs 4 Y' or 2 CbCr per texel) */
    F_D32F,      /* MTLPixelFormatDepth32Float (252): read and sampled as (d, d, d, 1); not written */
    F_D16,       /* MTLPixelFormatDepth16Unorm (250) */
    F_RG16UI,    /* RG16Uint jump-flood coordinates */
    F_INT,       /* every other integer format: fmt_desc.nc channels of .bits bits, .sgn signed */
    F_ASTC_8X8,  /* 16 bytes per block, TMU only */
    F_RG11B10F,  /* MTLPixelFormatRG11B10Float */
    F_RGB9E5,    /* MTLPixelFormatRGB9E5Float; read-only */
    F_SNORM,     /* fmt_desc.nc signed normalised channels of .bits bits */
    F_RGB10A2UI, /* MTLPixelFormatRGB10A2Uint */
    F_STENCIL,   /* a UIF S8 plane (mfcs_bind_stencil_plane); its row pitch is tex_row()'s; read-only */
    F_COUNT
};

struct fmt_desc {
    uint32_t mtl;
    uint8_t id, bpp, srgb, has_alpha;
    uint8_t nc, bits, sgn; /* F_INT, F_SNORM */
};

static const struct fmt_desc k_formats[] = {
    {1, F_A8, 1, 0, 1},
    {10, F_R8, 1, 0, 0},
    {11, F_R8, 1, 1, 0},
    {20, F_R16UN, 2, 0, 0},
    {25, F_R16F, 2, 0, 0},
    {30, F_RG8, 2, 0, 0},
    {31, F_RG8, 2, 1, 0},
    {55, F_R32F, 4, 0, 0},
    {60, F_RG16UN, 4, 0, 0},
    {63, F_RG16UI, 4, 0, 0},
    {194, F_ASTC_8X8, 16, 1, 1},
    {212, F_ASTC_8X8, 16, 0, 1},
    {65, F_RG16F, 4, 0, 0},
    {70, F_RGBA8, 4, 0, 1},
    {71, F_RGBA8, 4, 1, 1},
    {80, F_BGRA8, 4, 0, 1},
    {81, F_BGRA8, 4, 1, 1},
    {90, F_RGB10A2, 4, 0, 1},
    {105, F_RG32F, 8, 0, 0},
    {110, F_RGBA16UN, 8, 0, 1},
    {115, F_RGBA16F, 8, 0, 1},
    {125, F_RGBA32F, 16, 0, 1},
    {240, F_GBGR422, 2, 0, 0},
    {241, F_BGRG422, 2, 0, 0},
    {53, F_R32UI, 4, 0, 0},
    {252, F_D32F, 4, 0, 0},
    {250, F_D16, 2, 0, 0},
    /* (at the end: variant keys hold the index) Geekbench's Path Tracer samples an RGBA8Uint sky */
    {13, F_INT, 1, 0, 0, 1, 8, 0},
    {14, F_INT, 1, 0, 0, 1, 8, 1},
    {23, F_INT, 2, 0, 0, 1, 16, 0},
    {24, F_INT, 2, 0, 0, 1, 16, 1},
    {33, F_INT, 2, 0, 0, 2, 8, 0},
    {34, F_INT, 2, 0, 0, 2, 8, 1},
    {54, F_INT, 4, 0, 0, 1, 32, 1},
    {64, F_INT, 4, 0, 0, 2, 16, 1},
    {73, F_INT, 4, 0, 1, 4, 8, 0},
    {74, F_INT, 4, 0, 1, 4, 8, 1},
    {103, F_INT, 8, 0, 0, 2, 32, 0},
    {104, F_INT, 8, 0, 0, 2, 32, 1},
    {113, F_INT, 8, 0, 1, 4, 16, 0},
    {114, F_INT, 8, 0, 1, 4, 16, 1},
    {123, F_INT, 16, 0, 1, 4, 32, 0},
    {124, F_INT, 16, 0, 1, 4, 32, 1},
    {94, F_RGB10A2, 4, 0, 1},
    {92, F_RG11B10F, 4, 0, 0},
    {93, F_RGB9E5, 4, 0, 0},
    {91, F_RGB10A2UI, 4, 0, 1},
    {261, F_STENCIL, 1, 0, 0},
    {12, F_SNORM, 1, 0, 0, 1, 8, 1},
    {32, F_SNORM, 2, 0, 0, 2, 8, 1},
    {72, F_SNORM, 4, 0, 1, 4, 8, 1},
    {22, F_SNORM, 2, 0, 0, 1, 16, 1},
    {62, F_SNORM, 4, 0, 0, 2, 16, 1},
    {112, F_SNORM, 8, 0, 1, 4, 16, 1},
    {543, F_X420, 2, 0, 0},
};

static bool fmt_is_subsampled(const struct fmt_desc *f) {
    return f && (f->id == F_GBGR422 || f->id == F_BGRG422 || f->id == F_X420);
}

static bool fmt_is_int(const struct fmt_desc *f) {
    return f && (f->id == F_INT || f->id == F_RG16UI || f->id == F_R32UI || f->id == F_RGB10A2UI ||
                 f->id == F_STENCIL);
}

static const struct fmt_desc *fmt_lookup(uint32_t mtl) {
    for (unsigned i = 0; i < sizeof(k_formats) / sizeof(k_formats[0]); i++)
        if (k_formats[i].mtl == mtl) return &k_formats[i];
    return NULL;
}
