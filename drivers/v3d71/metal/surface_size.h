/* surface_size.h - the size of a texture over an IOSurface, and one log line per pair of sizes. */
#ifndef SURFACE_SIZE_H
#define SURFACE_SIZE_H
#include <stdbool.h>
#include <stdint.h>

struct malum_size_pair {
    uint32_t asked_w, asked_h, surface_w, surface_h;
    uint32_t used; /* the texture got the asked size */
};
#define MALUM_SIZE_PAIRS 256

/* The descriptor asks for a part of the surface: its first asked_w pixels of the first asked_h rows. Rows stay
 * as far apart as in the surface. */
static inline bool malum_size_smaller(const struct malum_size_pair *p) {
    return p->asked_w && p->asked_h && p->asked_w <= p->surface_w && p->asked_h <= p->surface_h &&
           (p->asked_w != p->surface_w || p->asked_h != p->surface_h);
}

/* true the first time a pair is seen; false once MALUM_SIZE_PAIRS different ones were */
static inline bool malum_size_first(struct malum_size_pair *seen, unsigned *count,
                                    const struct malum_size_pair *p) {
    for (unsigned i = 0; i < *count; i++)
        if (seen[i].asked_w == p->asked_w && seen[i].asked_h == p->asked_h &&
            seen[i].surface_w == p->surface_w && seen[i].surface_h == p->surface_h && seen[i].used == p->used)
            return false;
    if (*count >= MALUM_SIZE_PAIRS) return false;
    seen[(*count)++] = *p;
    return true;
}
#endif
