/* Narrow input contract for the measured QuartzCore HDR quarter-weight capture. */
struct rv_hdr_backdrop {
    int lo[2], hi[2];           /* dispatch footprint written by this draw */
    int quad_lo[2], quad_hi[2]; /* half-open sampling rectangle */
    int source_origin[2], source_step[2];
    int zero_destination;
};

static int rv_hdr_backdrop_match(struct rv_hdr_backdrop *out, const uint8_t *u0, NSUInteger n0,
                                 const uint8_t *u9, NSUInteger n9, MTLSize grid, MTLSize group,
                                 NSUInteger width, NSUInteger height) {
    if (!u0 || !u9 || n0 < 84 || n9 < 52 || group.width != 32 || group.height != 32 || group.depth != 1 ||
        grid.depth != 1 || !grid.width || !grid.height || grid.width > 256 || grid.height > 256 || !width ||
        !height || width > 8192 || height > 8192)
        return 0;
    const float quarter_taps[12] = {-1, 1, 1, 1, -1, -1, 1, -1, .25f, .25f, .25f, .25f};
    uint32_t mode;
    memcpy(&mode, u9 + 48, 4);
    if (mode != 1 || memcmp(u9, quarter_taps, sizeof(quarter_taps))) return 0;

    int32_t offset[2];
    uint32_t quad_count, zero, edge, bounds[4], interior[4];
    float transform[4];
    memcpy(offset, u0, 8);
    memcpy(&quad_count, u0 + 8, 4);
    memcpy(&zero, u0 + 12, 4);
    memcpy(transform, u0 + 16, 16);
    memcpy(bounds, u0 + 48, 16);
    memcpy(interior, u0 + 64, 16);
    memcpy(&edge, u0 + 80, 4);
    if (quad_count != 1 || zero > 1 || edge || memcmp(bounds, interior, sizeof(bounds))) return 0;

    const int size[2] = {(int)width, (int)height};
    const int tiles[2] = {(int)grid.width, (int)grid.height};
    const int step[2] = {4, -4};
    out->zero_destination = zero;
    for (int axis = 0; axis < 2; ++axis) {
        if (offset[axis] < 0 || offset[axis] >= size[axis] || bounds[axis] >= bounds[axis + 2] ||
            bounds[axis + 2] > (uint32_t)size[axis])
            return 0;
        const int end = offset[axis] + tiles[axis] * 32;
        const int dispatch_hi = end < size[axis] ? end : size[axis];
        const int lo = offset[axis] > (int)bounds[axis] ? offset[axis] : (int)bounds[axis];
        const int hi = dispatch_hi < (int)bounds[axis + 2] ? dispatch_hi : (int)bounds[axis + 2];
        if (lo >= hi) return 0;
        out->lo[axis] = zero ? offset[axis] : lo;
        out->hi[axis] = zero ? dispatch_hi : hi;
        out->quad_lo[axis] = lo;
        out->quad_hi[axis] = hi;

        const double origin = transform[axis];
        const double stride = transform[axis + 2];
        if (!rv_isfinite(transform[axis]) || !rv_isfinite(transform[axis + 2]) ||
            __builtin_fabs(origin) > 32768.0)
            return 0;
        const int integer_origin = (int)__builtin_floor(origin + .5);
        const double origin_error = origin - integer_origin;
        const double step_error = stride - step[axis];
        /* Native capture keeps the integer phase at <= 1/1024 texel. Keep a
         * smaller interval for error in the original binary32 affine math. */
        if (__builtin_fabs(origin_error + step_error * lo) > 1.0 / 4096.0 ||
            __builtin_fabs(origin_error + step_error * (hi - 1)) > 1.0 / 4096.0)
            return 0;
        out->source_origin[axis] = integer_origin;
        out->source_step[axis] = step[axis];
    }
    return 1;
}
