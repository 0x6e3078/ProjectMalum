/* SPDX-License-Identifier: MIT */
/* How long the EL2 stub waits between a kernel panic and the restart.
 *
 * The wait leaves the report on the serial line, and whatever the screen shows, long enough to be seen. A Mac
 * that panics while it starts would restart forever. Here the first two such panics in a row wait 20 seconds
 * each, every one after them 5 minutes. A start that lasts 10 minutes, a restart or a power-off by macOS, and
 * a power cut all begin the count again.
 *
 * The count is in RAM, and EL2 runs with its MMU off, so the words go straight there. Not every address is still
 * right after a restart. On a Pi 5 with 8 GB some of the RAM above 0x40000000 has the same pattern at every start,
 * written before our first instruction, probably by the boot loader. 0x40010000, 0x400f0000, 0x40800000 and
 * 0x41800000 were lost that way. 0x42c00000, 0x0b000000, 0x20000000 and one near the end of the RAM were kept, after
 * a panic and after an ordinary restart.
 *
 * 0x20000000 is in the first GiB, which every board has and where it was kept twice, and far from everything else:
 *   - macOS gets no RAM below 0x42f04000, and nothing that Malum has below 0x40000000 reaches this far: the image
 *     and the mailbox and GPU pages end below 0x06800000, a staged ramdisk before this address (malum_pack.py
 *     checks that).
 *   - the firmware has its device tree at 0x2efec400 and the screen's buffer at 0x3f400000.
 * If something does overwrite it, the check in panic_note_read() fails and the panic counts as the first. */
#ifndef MALUM_PANIC_RESTART_H
#define MALUM_PANIC_RESTART_H
#include <stdint.h>

#ifndef PANIC_NOTE_PA /* QEMU's virt machine has no RAM there */
#define PANIC_NOTE_PA 0x20000000ULL
#endif
#define PANIC_NOTE_MAGIC 0x4d504e43u
#define PANIC_IN_A_ROW 3u /* from this one on, the long wait */
#define PANIC_WAIT_S 20u
#define PANIC_LONG_WAIT_S 300u
#define PANIC_GOOD_START_S 600u

/* Panics in a row so far; 0 if RAM holds no note. */
static inline uint32_t panic_note_read(const volatile uint32_t *note) {
    const uint32_t count = note[1];
    return note[0] == PANIC_NOTE_MAGIC && note[2] == ~count ? count : 0u;
}

static inline void panic_note_write(volatile uint32_t *note, uint32_t count) {
    note[0] = 0u; /* never a valid note with half a count */
    note[1] = count;
    note[2] = ~count;
    note[0] = PANIC_NOTE_MAGIC;
}

/* A panic `uptime_s` after the start: counts it and returns the seconds to wait. */
static inline uint32_t panic_note_add(volatile uint32_t *note, uint64_t uptime_s) {
    uint32_t count = uptime_s < PANIC_GOOD_START_S ? panic_note_read(note) : 0u;
    if (count != UINT32_MAX) ++count;
    panic_note_write(note, count);
    return count < PANIC_IN_A_ROW ? PANIC_WAIT_S : PANIC_LONG_WAIT_S;
}

/* XNU asks for the restart after a panic with interrupts masked (SPSR_EL2.I). reboot(2) and a power-off come
 * with interrupts on. */
static inline int panic_masked(uint64_t spsr) {
    return (spsr & 0x80u) != 0u;
}
#endif
