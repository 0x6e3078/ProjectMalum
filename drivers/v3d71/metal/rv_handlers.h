/* SPDX-License-Identifier: MIT */
/* rv_handlers.h - the scheduled, completed and committed handlers of a command buffer.
 *
 * None may be lost: QuartzCore releases the surfaces of a frame in completed handlers, one for each.
 * From Pectin (graphics/metal/device.m, e05c10d) by Devran Cosmo Uenal, MIT. */
#ifndef RV_HANDLERS_H
#define RV_HANDLERS_H

/* The includer declares NSObject, realloc, free and memset: the plug-in has no SDK headers. */
struct rv_handlers {
    id *list;
    int n, cap;
};
static inline void rv_handlers_add(struct rv_handlers *h, id block) {
    if (h->n == h->cap) {
        h->cap = h->cap ? 2 * h->cap : 32;
        h->list = realloc(h->list, (size_t)h->cap * sizeof(id));
        if (!h->list) __builtin_trap();
    }
    h->list[h->n++] = [block copy];
}
static inline struct rv_handlers rv_handlers_take(struct rv_handlers *h) {
    const struct rv_handlers taken = *h;
    memset(h, 0, sizeof(*h));
    return taken;
}
static inline void rv_handlers_free(struct rv_handlers h) {
    for (int i = 0; i < h.n; ++i)
        [h.list[i] release];
    free(h.list);
}
/* in the order they were added; frees the list */
static inline void rv_handlers_run(struct rv_handlers h, id cb, void (*invoke)(id block, id arg)) {
    for (int i = 0; i < h.n; ++i)
        invoke(h.list[i], cb);
    rv_handlers_free(h);
}

#endif
