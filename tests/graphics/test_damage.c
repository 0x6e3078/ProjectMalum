#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <pthread.h>
#define os_unfair_lock pthread_mutex_t
#define OS_UNFAIR_LOCK_INIT PTHREAD_MUTEX_INITIALIZER
#define os_unfair_lock_lock pthread_mutex_lock
#define os_unfair_lock_unlock pthread_mutex_unlock
#include "../../drivers/v3d71/metal/compositor/stage_damage.inc"

/* Buffer age: three buffers A, B, C take turns, as the display's mailbox hands them out. */
static void test_ages(void) {
    int boxes[RV_SD_MAX_RECTS][4];
    const unsigned w = 1920, h = 1080;
    uint32_t a, b, c, t;
    assert(rv_sd_take(7, w, h, 1, 0, RV_SD_AGES, boxes, &a) == -1); /* A: full, holds take a */
    rv_sd_region(7, w, h, 0, 0, 128, 64);                           /* cell (0, 0) */
    assert(rv_sd_take(7, w, h, 1, 0, RV_SD_AGES, boxes, &b) == -1); /* B holds nothing: full */
    rv_sd_region(7, w, h, 256, 64, 384, 128);                       /* cell (2, 1) */
    assert(rv_sd_take(7, w, h, 1, 0, RV_SD_AGES, boxes, &c) == -1); /* C holds nothing: full */
    rv_sd_region(7, w, h, 512, 128, 640, 192);                      /* cell (4, 2) */
    /* A holds take a: everything after it, the three cells */
    assert(rv_sd_take(7, w, h, 1, a, RV_SD_AGES, boxes, &a) == 3);
    assert(boxes[0][0] == 0 && boxes[0][1] == 0 && boxes[0][2] == 128 && boxes[0][3] == 64);
    assert(boxes[1][0] == 256 && boxes[1][1] == 64 && boxes[1][2] == 384 && boxes[1][3] == 128);
    assert(boxes[2][0] == 512 && boxes[2][1] == 128 && boxes[2][2] == 640 && boxes[2][3] == 192);
    /* only the last take may be patched: B is two takes old */
    assert(rv_sd_take(7, w, h, 1, b, 1, boxes, &b) == -1);
    /* A, now one take behind the newest (the refused B): what came after A's take */
    rv_sd_region(7, w, h, 1792, 1024, 1920, 1080); /* edge cell, clipped to the surface */
    assert(rv_sd_take(7, w, h, 1, a, RV_SD_AGES, boxes, &t) == 1);
    assert(boxes[0][0] == 1792 && boxes[0][1] == 1024 && boxes[0][2] == 1920 && boxes[0][3] == 1080);
    /* older than the record keeps: full */
    uint32_t old = t;
    for (int i = 0; i < RV_SD_AGES; ++i)
        assert(rv_sd_take(7, w, h, 1, t, RV_SD_AGES, boxes, &t) == 0);
    assert(rv_sd_take(7, w, h, 1, old, RV_SD_AGES, boxes, &t) == -1);
    /* a break: buffers holding takes from before it are converted in full, later ones are patched */
    uint32_t before = t;
    rv_sd_break(7);
    assert(rv_sd_take(7, w, h, 1, t, RV_SD_AGES, boxes, &t) == -1);
    uint32_t after = t;
    assert(rv_sd_take(7, w, h, 1, after, RV_SD_AGES, boxes, &t) == 0);
    assert(rv_sd_take(7, w, h, 1, before, RV_SD_AGES, boxes, &t) == -1);
    /* a new seed (someone else wrote the surface) breaks the record the same way */
    uint32_t s1 = t;
    assert(rv_sd_take(7, w, h, 2, s1, RV_SD_AGES, boxes, &t) == -1);
    assert(rv_sd_take(7, w, h, 2, s1, RV_SD_AGES, boxes, &t) == -1);
    /* a take that is not in this surface's record (another surface's number) */
    uint32_t other;
    assert(rv_sd_take(8, w, h, 1, 0, RV_SD_AGES, boxes, &other) == -1);
    assert(rv_sd_take(7, w, h, 2, other, RV_SD_AGES, boxes, &t) == -1);
    /* bad sizes take nothing */
    assert(rv_sd_take(7, 0, h, 2, t, RV_SD_AGES, boxes, &t) == -1 && t == 0);
}

int main(void) {
    int boxes[RV_SD_MAX_RECTS][4];
    const unsigned w = 4096, h = 2160;
    uint32_t t = 0;
    assert(rv_sd_take(1, w, h, 5, t, 1, boxes, &t) == -1);
    assert(t != 0);
    assert(rv_sd_take(1, w, h, 5, t, 1, boxes, &t) == 0);
    rv_sd_region(1, w, h, 4095, 2159, w, h);
    rv_sd_region(1, w, h, 0, 0, w, 64);
    assert(rv_sd_take(1, w, h, 5, t, 1, boxes, &t) == 2);
    assert(boxes[0][0] == 0 && boxes[0][2] == w && boxes[0][3] == 64);
    assert(boxes[1][0] == 3968 && boxes[1][1] == 2112 && boxes[1][2] == w && boxes[1][3] == h);

    const float tri[] = {4,4, 28,4, 4,28};
    rv_sd_draw(1, w, h, tri, 2, NULL, 3, 0, 0, 0, w, h);
    for (int pass = 0; pass < 2; ++pass) {
        // A conversion may consume damage between submission and completion.
        rv_sd_region(1, w, h, 128, 0, 256, 64);
        assert(rv_sd_take(1, w, h, 5, t, 1, boxes, &t) == 1);
        assert(boxes[0][0] == pass * 128 && boxes[0][2] == 256);
    }
    rv_sd_region(1, w, h, 0, 0, w+1, 1);
    assert(rv_sd_take(1, w, h, 5, t, 1, boxes, &t) == -1);
    rv_sd_region(1, w, h, 0, 0, 0, 0);
    assert(rv_sd_take(1, w, h, 5, t, 1, boxes, &t) == -1);
    rv_sd_region(1, w-1, h, 0, 0, 1, 1);
    assert(rv_sd_take(1, w, h, 5, t, 1, boxes, &t) == -1);
    rv_sd_break(1);
    assert(rv_sd_take(1, w, h, 5, t, 1, boxes, &t) == -1);
    assert(rv_sd_take(1, w, h, 6, t, 1, boxes, &t) == -1);
    assert(rv_sd_take(1, w, h, 6, 0, 1, boxes, &t) == -1);
    assert(rv_sd_take(1, w / 2, h, 6, t, 1, boxes, &t) == -1);
    test_ages();
    puts("PASS scanout damage");
}
