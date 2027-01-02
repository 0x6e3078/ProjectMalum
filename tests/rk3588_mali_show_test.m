// SPDX-License-Identifier: MIT
#include "mali_show.m"
#include <stdlib.h>

#define CHECK(expr)                                                                                          \
    do {                                                                                                     \
        if (!(expr)) {                                                                                       \
            fprintf(stderr, "line %d: %s\n", __LINE__, #expr);                                               \
            abort();                                                                                         \
        }                                                                                                    \
    } while (0)
static unsigned released, shown;
static uint64_t previous, surface, sequence;
static kern_return_t status;

@interface Owner : NSObject
@end
@implementation Owner
- (void)dealloc {
    ++released;
    [super dealloc];
}
@end

kern_return_t IOConnectCallScalarMethod(mach_port_t conn, uint32_t op, const uint64_t *in, uint32_t n,
                                        uint64_t *out, uint32_t *size) {
    CHECK(conn == 7 && op == MALUM_MALI_WAIT_SWAP && n == 2 && in[0] == previous && in[1] == 250000 &&
          *size == 2);
    out[0] = sequence;
    out[1] = surface;
    return status;
}
static void *replace(void *arg) {
    struct mali_picture p = *(const struct mali_picture *)arg;
    ++p.handle;
    p.clean = 1;
    mali_picture_commit(p, [Owner new]);
    return NULL;
}

void mali_picture_show(const struct mali_picture *p, uint64_t swap) {
    CHECK(p->sid == surface && swap == sequence);
    CHECK(p->handle == (shown < 2 ? 4097 : 4098) && p->clean == (shown == 2));
    if (shown == 1) {
        pthread_t thread;
        CHECK(!pthread_create(&thread, NULL, replace, (void *)p));
        CHECK(!pthread_join(thread, NULL));
        CHECK(released == 1 && p->handle == 4097);
    }
    ++shown;
}

int main(void) {
    connection = 7; // Drive the worker synchronously.
    struct mali_picture p = {.conn = 7, .sid = 3, .handle = 4096};
    mali_picture_commit(p, [Owner new]);
    ++p.handle;
    p.clean = 1;
    mali_picture_commit(p, [Owner new]);
    CHECK(released == 1);
    sequence = 1;
    surface = 3;
    status = kIOReturnTimeout;
    CHECK(show_next(&previous) && !previous && !shown);
    status = 0;
    surface = UINT64_MAX;
    CHECK(!show_next(&previous) && !previous && !shown);
    surface = 3;
    CHECK(show_next(&previous) && previous == 1 && shown == 1 && released == 1);
    ++sequence;
    CHECK(show_next(&previous) && shown == 2 && released == 2);
    ++sequence;
    CHECK(show_next(&previous) && shown == 3 && released == 2);
    ++sequence;
    CHECK(show_next(&previous) && shown == 4 && released == 2);

    mali_picture_commit((struct mali_picture){.conn = 7, .sid = 3}, NULL);
    mali_picture_commit(p, [Owner new]);
    ++sequence;
    CHECK(show_next(&previous) && shown == 4 && released == 4 && !count);
    p.conn = 8;
    mali_picture_commit(p, [Owner new]);
    CHECK(released == 5 && !count);
    p.conn = 7;
    for (unsigned i = 1; i <= 5; ++i) {
        p.sid = i;
        mali_picture_commit(p, [Owner new]);
    }
    CHECK(released == 6 && count == 4);
    surface = 1;
    ++sequence;
    CHECK(show_next(&previous) && shown == 4);
    for (surface = 2; surface <= 5; ++surface) {
        ++sequence;
        p.sid = surface;
        p.handle = 0;
        mali_picture_commit(p, NULL);
        CHECK(show_next(&previous) && shown == 4);
    }
    CHECK(!count && released == 10);
    puts("PASS repeat swaps, concurrent replacement, invalidation, eviction and release");
}
