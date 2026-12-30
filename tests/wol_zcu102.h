/* stage1_wol.c on QEMU's xlnx-zcu102: the same Ethernet block, another serial port, and a power button that the test
 * presses over that port ('d' down, 'u' up). */
#define WOL_RAM_PA 0x06100000ULL
#define WOL_DMA_OFFSET 0ULL
#define WOL_TEST_GEM 0xff0b0000ULL
#define WOL_PHYS 23
#define TEST_UART_PA 0xff000000ULL

static void uart_putc(uint64_t uart, char c) {
    while (*(volatile uint32_t *)(uart + 0x2cu) & (1u << 4)) {
    }
    *(volatile uint32_t *)(uart + 0x30u) = (uint8_t)c;
}

struct wol;
static void setup_button(const struct wol *w) {
    (void)w;
}
static int button_down(void) {
    volatile uint32_t *state = (volatile uint32_t *)0x30000000ULL;
    if (!(*(volatile uint32_t *)(TEST_UART_PA + 0x2cu) & (1u << 1))) {
        const char c = (char)*(volatile uint32_t *)(TEST_UART_PA + 0x30u);
        if (c == 'd' || c == 'u') *state = c == 'd';
    }
    return *state != 0u;
}
