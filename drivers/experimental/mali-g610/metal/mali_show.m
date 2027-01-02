// SPDX-License-Identifier: MIT
#include "mali_scanout_internal.h"
#include <objc/NSObject.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

void mali_scanout_fallback(enum mali_fallback reason, kern_return_t status) {
    static const char *const why[] = {"show thread unavailable",
                                      "WAIT_SWAP refused or malformed",
                                      "no matching commit",
                                      "failed or unimportable source",
                                      "unsupported picture",
                                      "wrong or unavailable GPU context",
                                      "ACQUIRE_SCANOUT refused",
                                      "invalid scanout layout",
                                      "cannot wrap source or destination",
                                      "blit lost or no new stream",
                                      "FINISH_SCANOUT failed",
                                      "ticket cancellation failed"};
    static unsigned reported;
    unsigned bit = 1u << reason;
    if (!(__atomic_fetch_or(&reported, bit, __ATOMIC_RELAXED) & bit))
        fprintf(stderr, "Mali scanout: %s (0x%x), leaving presentation to IOMFB\n", why[reason], status);
}

// One WindowServer device. It may show a surface again without drawing in it, so the
// last pictures stay. Release outside the lock.
struct frame {
    struct mali_picture picture;
    id owner;
    bool shown;
};
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static struct frame frames[4];
static unsigned count;
static uint32_t connection;

static struct frame remove_frame(unsigned i) {
    struct frame f = frames[i];
    memmove(frames + i, frames + i + 1, (--count - i) * sizeof(f));
    return f;
}

static bool show_next(uint64_t *previous) {
    const uint64_t in[] = {*previous, 250000};
    uint64_t out[2] = {0};
    uint32_t n = 2;
    // MALUM_MALI_WAIT_SWAP may overlap submission. Never take the DRM kernel lock here.
    kern_return_t kr = IOConnectCallScalarMethod(connection, MALUM_MALI_WAIT_SWAP, in, 2, out, &n);
    if (kr == kIOReturnTimeout) return true;
    if (kr || n != 2 || !out[0] || *previous == out[0] || !out[1] || out[1] > UINT32_MAX) {
        mali_scanout_fallback(WAIT_FAILED, kr);
        return false;
    }
    *previous = out[0];
    struct frame f = {0};
    pthread_mutex_lock(&lock);
    for (unsigned i = 0; i < count; ++i) {
        if (frames[i].picture.sid != out[1]) continue;
        if (!frames[i].owner) {
            f = remove_frame(i); // The failed picture ends at this swap.
            break;
        }
        // A commit can replace the cache entry while the replay thread uses this copy.
        f = frames[i];
        [f.owner retain];
        frames[i].shown = true;
        frames[i].picture.clean = 0; // the CPU may write to it before the next swap
        break;
    }
    pthread_mutex_unlock(&lock);
    @autoreleasepool {
        if (f.owner)
            mali_picture_show(&f.picture, *previous);
        else
            mali_scanout_fallback(f.picture.sid ? SOURCE_FAILED : UNKNOWN_SURFACE, 0);
        [f.owner release];
    }
    return true;
}

static void *show(void *unused) {
    (void)unused;
    uint64_t previous = 0;
    for (;;) {
        if (!show_next(&previous)) nanosleep(&(struct timespec){0, 250000000}, NULL);
    }
}

void mali_picture_commit(struct mali_picture p, void *owner) {
    pthread_mutex_lock(&lock);
    if (!connection) {
        pthread_t thread;
        connection = p.conn;
        int error = pthread_create(&thread, NULL, show, NULL);
        if (error) {
            connection = 0;
            pthread_mutex_unlock(&lock);
            mali_scanout_fallback(SHOW_THREAD, error);
            [(id)owner release];
            return;
        }
        pthread_detach(thread);
    }
    if (connection != p.conn) {
        pthread_mutex_unlock(&lock);
        mali_scanout_fallback(WRONG_CONTEXT, 0);
        [(id)owner release];
        return;
    }
    unsigned i = 0;
    while (i < count && frames[i].picture.sid != p.sid)
        ++i;
    struct frame old = {0};
    if (i < count) {
        old = remove_frame(i);
        // A later pass cannot repair a failed earlier part of this picture.
        if (!old.shown) {
            if (!old.owner) p.handle = 0;
            p.clean &= old.picture.clean;
        }
    } else if (count == 4) {
        old = remove_frame(0);
    }
    frames[count++] = (struct frame){p, p.handle ? (id)owner : nil, false};
    pthread_mutex_unlock(&lock);
    [old.owner release];
    if (!p.handle) [(id)owner release];
}
