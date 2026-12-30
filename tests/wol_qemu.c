/* Starts stage1_wol.c the way stage 1 does, on QEMU's xlnx-zcu102. NOTE: 0 none, 1 whole, 2 only the copy, 3 one bit
 * wrong in both. HELD: the power button is down from the start. */
#include "wol_packet.h"

#ifdef WOL_AT /* the listener as malum_pack.py builds it for the Pi */
#define malum_wol ((void (*)(uint64_t))WOL_AT)
#else
void malum_wol(uint64_t uart);
#endif

__asm__(".section .text.boot, \"ax\"\n.global _start\n_start:\n"
        "ldr x0, =0x08000000\nmov sp, x0\nbl test_main\n1: wfe\nb 1b\n.text\n");

static void put(const char *text) {
    for (; *text; ++text) {
        while (*(volatile uint32_t *)0xff00002cULL & (1u << 4)) {
        }
        *(volatile uint32_t *)0xff000030ULL = (uint8_t)*text;
    }
}

__attribute__((used)) void test_main(void) {
    static const uint8_t mac[6] = {0x02, 0x4d, 0x61, 0x6c, 0x75, 0x6d};
    volatile uint32_t *note = (volatile uint32_t *)WOL_NOTE_PA, *copy = (volatile uint32_t *)WOL_NOTE_COPY_PA;
    volatile uint32_t *panics = (volatile uint32_t *)0x20000000ULL;
    *(volatile uint32_t *)0xff000000ULL = 0x14u; /* serial port: both directions on */
    *(volatile uint32_t *)0x30000000ULL = HELD;
    for (uint32_t i = 0; i < 3u; ++i)
        panics[i] = 0x1111u * (i + 1u);
    if (NOTE == 1 || NOTE == 3) wol_note_write(note, mac);
    if (NOTE != 0) wol_note_write(copy, mac);
    if (NOTE == 3) {
        note[1] ^= 1u << 20;
        copy[2] ^= 1u << 3;
    }
    malum_wol(0xff000000ULL);
    put(panics[0] == 0x1111u && panics[1] == 0x2222u && panics[2] == 0x3333u ? "NORMAL START\r\n"
                                                                             : "PANIC NOTE LOST\r\n");
    register uint64_t x0 __asm__("x0") = 0x84000008ULL;
    __asm__ volatile("smc #0" : "+r"(x0)::"x1", "x2", "x3", "memory");
}
