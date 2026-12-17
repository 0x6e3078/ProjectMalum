#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <pthread.h>
#define os_unfair_lock pthread_mutex_t
#define OS_UNFAIR_LOCK_INIT PTHREAD_MUTEX_INITIALIZER
#define os_unfair_lock_lock pthread_mutex_lock
#define os_unfair_lock_unlock pthread_mutex_unlock
#include "../../malum-metal/compositor/stage_damage.inc"

int main(void) {
    int boxes[RV_SD_MAX_RECTS][4];
    const unsigned w = 4096, h = 2160;
    assert(rv_sd_take(1, w, h, 5, 0, boxes) == -1);
    assert(rv_sd_take(1, w, h, 5, 0, boxes) == 0);
    rv_sd_region(1, w, h, 4095, 2159, w, h);
    rv_sd_region(1, w, h, 0, 0, w, 64);
    assert(rv_sd_take(1, w, h, 5, 0, boxes) == 2);
    assert(boxes[0][0] == 0 && boxes[0][2] == w && boxes[0][3] == 64);
    assert(boxes[1][0] == 3968 && boxes[1][1] == 2112 && boxes[1][2] == w && boxes[1][3] == h);

    const float tri[] = {4,4, 28,4, 4,28};
    rv_sd_draw(1, w, h, tri, 2, NULL, 3, 0, 0, 0, w, h);
    for (int pass = 0; pass < 2; ++pass) {
        // A conversion may consume damage between submission and completion.
        rv_sd_region(1, w, h, 128, 0, 256, 64);
        assert(rv_sd_take(1, w, h, 5, 0, boxes) == 1);
        assert(boxes[0][0] == pass * 128 && boxes[0][2] == 256);
    }
    rv_sd_region(1, w, h, 0, 0, w+1, 1);
    assert(rv_sd_take(1, w, h, 5, 0, boxes) == -1);
    rv_sd_region(1, w, h, 0, 0, 0, 0);
    assert(rv_sd_take(1, w, h, 5, 0, boxes) == -1);
    rv_sd_region(1, w-1, h, 0, 0, 1, 1);
    assert(rv_sd_take(1, w, h, 5, 0, boxes) == -1);
    rv_sd_break(1);
    assert(rv_sd_take(1, w, h, 5, 0, boxes) == -1);
    assert(rv_sd_take(1, w, h, 6, 0, boxes) == -1);
    assert(rv_sd_take(1, w, h, 6, 1, boxes) == -1);
    assert(rv_sd_take(1, w/2, h, 6, 0, boxes) == -1);
    puts("PASS scanout damage");
}
