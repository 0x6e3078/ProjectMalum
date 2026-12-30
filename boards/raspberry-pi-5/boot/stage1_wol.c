/* SPDX-License-Identifier: MIT */
/* Wake on LAN (malum_wol=1): the Pi is off as far as macOS and its user are concerned, but listens for a magic packet.
 *
 * When macOS shuts down, the kext leaves a note with the Ethernet address in RAM and asks for a restart
 * (wake_on_lan_pi5.cpp). The firmware resets everything and loads our image as always. Stage 1 calls malum_wol()
 * first. Without a note it returns, and the start goes on. With one it doesn't start macOS: one core receives
 * frames until a magic packet for this Pi comes or the power button is pressed, and then restarts for real. The
 * note is erased before anything else, so every other way out of here is an ordinary start as well. If the button
 * or Ethernet can't be used, the Pi turns off as it does without malum_wol.
 *
 * The Ethernet block of RP1 has a detector of its own (RP1 peripherals, chapter 7: interrupt WOL). It isn't used:
 * a data sheet for this Cadence design says that it only takes packets sent to the Pi's own address (Microchip
 * GMAC, "Wake on LAN Support"), and most programs send to everybody.
 *
 * Everything here runs at EL2 with the MMU off, so all memory is uncached and accesses have to be aligned. There
 * are no variables outside the stack. What is known about the hardware comes from our own drivers:
 * eth_rp1_macb.cpp, malum_platform.hpp, pwrbtn_bcm2712.*, led_bcm2712.*, board_info.hpp and vc_mailbox.cpp. */
#include "wol_packet.h"

#ifdef WOL_TEST_BOARD /* tests/test_wol.py: QEMU's zcu102, which has the same Ethernet block */
#include WOL_TEST_BOARD
#else
#define WOL_RAM_PA 0x06100000ULL /* free until the kext runs, and nobody else runs before the restart */
#define WOL_DMA_OFFSET 0x1000000000ULL
#define GEM_OFFSET 0x100000ULL
#define PCIE2_PA 0x1000120000ULL
#define MAILBOX_PA 0x107c013880ULL
#define GIO_PA 0x107d508500ULL
#define PINCTRL_PA 0x107d504100ULL
#define GIO_AON_PA 0x107d517c00ULL
#define PINCTRL_AON_PA 0x107d510700ULL
#define WOL_PHYS 1, 0 /* 1 on the Pi 5 and 500, 0 on the CM5 */
#define WOL_RP1 1
static void uart_putc(uint64_t uart, char c) {
    while (*(volatile uint32_t *)(uart + 0x18u) & (1u << 5)) {
    }
    *(volatile uint32_t *)uart = (uint8_t)c;
}
#endif

#define PSCI_OFF 0x84000008ULL
#define PSCI_RESET 0x84000009ULL

/* Below the frames: one page of descriptors, one page for the rest. */
#define RING_PA WOL_RAM_PA
#define DUMMY_PA (WOL_RAM_PA + 0x1000u)
#define MAIL_PA (WOL_RAM_PA + 0x1040u)
#define FRAMES_PA (WOL_RAM_PA + 0x2000u)
#define RING_SIZE 256u
#define FRAME_BYTES 2048u
#define RAM_BYTES (0x2000u + RING_SIZE * FRAME_BYTES)

/* Registers and bits of the Ethernet block; the names are those of eth_rp1_macb.cpp. */
enum {
    NCR = 0x00,
    NCFGR = 0x04,
    NSR = 0x08,
    USRIO = 0x0c,
    DMACFG = 0x10,
    TSR = 0x14,
    RBQP = 0x18,
    RSR = 0x20,
    ISR = 0x24,
    IDR = 0x2c,
    MAN = 0x34,
    AMP = 0x54,
    HRB = 0x80,
    HRT = 0x84,
    SA1B = 0x88,
    SA1T = 0x8c,
    MID = 0xfc,
    DCFG6 = 0x294,
    RBQP_Q = 0x480,
    RBQPH = 0x4d4,
    IDR_Q = 0x620,
};
#define NCR_RE (1u << 2)
#define NCR_MPE (1u << 4)
#define NCR_CLRSTAT (1u << 5)
#define NCFGR_100 (1u << 0)
#define NCFGR_FULL (1u << 1)
#define NCFGR_1000 (1u << 10)
#define NCFGR_DROP_FCS (1u << 17)
#define NCFGR_MDC (6u << 18)
#define NCFGR_BUS128 (2u << 21)
#define NCFGR_DROP_PAUSE (1u << 23)
#define DMACFG_ADDR64 (1u << 30)
#define RSR_LOST ((1u << 0) | (1u << 2) | (1u << 3)) /* no free buffer, overrun, bus error */
#define RX_USED (1u << 0)
#define RX_WRAP (1u << 1)
#define RX_WHOLE (3u << 14) /* the frame begins and ends in this buffer */

struct wol {
    uint64_t uart, gem, hz;
    uint32_t revision, phy, link, tail, restarts, lost, quiet;
    uint64_t frames, seen; /* seen: at the last look */
    uint8_t mac[8];
};

static inline uint32_t rd(uint64_t pa) {
    return *(volatile uint32_t *)pa;
}
static inline void wr(uint64_t pa, uint32_t value) {
    *(volatile uint32_t *)pa = value;
}
static inline void change(uint64_t pa, uint32_t mask, uint32_t value) {
    wr(pa, (rd(pa) & ~mask) | value);
}
static inline void barrier(void) {
    __asm__ volatile("dsb sy" ::: "memory");
}
static inline uint64_t ticks(void) {
    uint64_t v;
    __asm__ volatile("isb\nmrs %0, cntpct_el0" : "=r"(v));
    return v;
}
static void wait_ms(const struct wol *w, uint32_t ms) {
    for (const uint64_t from = ticks(); ticks() - from < w->hz * ms / 1000u;)
        __asm__ volatile("yield");
}
static void say(const struct wol *w, const char *text) {
    while (*text)
        uart_putc(w->uart, *text++);
}
static void say_number(const struct wol *w, uint64_t value) {
    char digits[20];
    uint32_t n = 0;
    do {
        digits[n++] = (char)('0' + value % 10u);
        value /= 10u;
    } while (value);
    while (n)
        uart_putc(w->uart, digits[--n]);
}

__attribute__((noreturn)) static void leave(const struct wol *w, uint64_t call, const char *why) {
    if (w->gem) wr(w->gem + NCR, 0u);
    say(w, "[WOL] ");
    say(w, why);
    say(w, call == PSCI_RESET ? ": starting\r\n" : ": turning off\r\n");
    wait_ms(w, 20u);
    register uint64_t x0 __asm__("x0") = call; /* after the last function call */
    __asm__ volatile("smc #0"
                     : "+r"(x0)::"x1", "x2", "x3", "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12",
                       "x13", "x14", "x15", "x16", "x17", "memory");
    say(w, "[WOL] the firmware didn't do it\r\n");
    for (;;)
        __asm__ volatile("wfe");
}

#ifdef WOL_RP1
/* One mailbox tag; `words` values go in and out. MMU off: the buffer needs no cache maintenance after the first. */
static int mail(uint32_t tag, uint32_t *value, uint32_t words) {
    volatile uint32_t *m = (volatile uint32_t *)MAIL_PA;
    m[0] = (6u + words) * 4u;
    m[1] = 0u;
    m[2] = tag;
    m[3] = m[4] = words * 4u;
    for (uint32_t i = 0; i < words; ++i)
        m[5u + i] = value[i];
    m[5u + words] = 0u;
    barrier();
    for (uint32_t spin = 0; rd(MAILBOX_PA + 0x18u) >> 31; ++spin)
        if (spin == 1000000u) return 0;
    wr(MAILBOX_PA + 0x20u, (uint32_t)MAIL_PA | 8u);
    for (uint32_t spin = 0; spin < 4000000u; ++spin) {
        if (rd(MAILBOX_PA + 0x18u) & (1u << 30)) continue;
        if (rd(MAILBOX_PA) != ((uint32_t)MAIL_PA | 8u)) continue;
        if (m[1] != 0x80000000u || !(m[4] >> 31)) return 0;
        for (uint32_t i = 0; i < words; ++i)
            value[i] = m[5u + i];
        return 1;
    }
    return 0;
}

/* The slowest ARM clock that the firmware offers. The restart sets everything back. */
static void slow_down(const struct wol *w) {
    uint32_t v[3] = {3u, 0u, 0u}; /* clock 3 is the ARM cores' */
    if (!mail(0x00030007u, v, 2u) || !v[1]) return;
    v[0] = 3u;
    v[2] = 1u; /* don't raise anything else with it */
    if (!mail(0x00038002u, v, 3u)) return;
    say(w, "[WOL] ARM clock ");
    say_number(w, v[1] / 1000000u);
    say(w, " MHz\r\n");
}

/* RP1's address if its PCIe link is up, with the DMA window that eth_rp1_macb.cpp uses. */
static uint64_t find_rp1(void) {
    if ((rd(PCIE2_PA + 0x4068u) & 0x30u) != 0x30u) return 0;
    const uint32_t limits = rd(PCIE2_PA + 0x4070u);
    const uint64_t base = (uint64_t)((rd(PCIE2_PA + 0x4080u) & 0xffu) << 12 | ((limits >> 4) & 0xfffu)) << 20;
    const uint64_t last = (uint64_t)((rd(PCIE2_PA + 0x4084u) & 0xffu) << 12 | (limits >> 20)) << 20;
    if (!base || last < base + 0x300000u) return 0;
    change(PCIE2_PA + 0x0004u, 0u, 0x6u); /* memory and bus master */
    uint32_t control = rd(PCIE2_PA + 0x4008u) | (1u << 12);
    if (control >> 27 < 19u) control = (control & ~(31u << 27)) | (19u << 27);
    wr(PCIE2_PA + 0x4008u, control);
    wr(PCIE2_PA + 0x40d4u, 0x15u); /* 64 GiB at 0x10_0000_0000 are RAM from 0 up */
    wr(PCIE2_PA + 0x40d8u, 0x10u);
    wr(PCIE2_PA + 0x4110u, 0u);
    wr(PCIE2_PA + 0x410cu, 1u);
    barrier();
    return base;
}

static void reset_phy(const struct wol *w, uint64_t rp1) {
    wr(rp1 + 0xd4024u, 5u); /* GPIO32 is a plain pin */
    wr(rp1 + 0xf4014u, 1u << 6);
    wr(rp1 + 0xe6004u, 1u << 4); /* output */
    wr(rp1 + 0xe7000u, 1u << 4); /* low */
    wait_ms(w, 5u);
    wr(rp1 + 0xe6000u, 1u << 4); /* high */
    wait_ms(w, 150u);
}

/* As in board_info.hpp. The D0 chip has fewer pin registers, and touching the missing ones is an error. */
static int is_d0(uint32_t revision) {
    const uint32_t type = (revision >> 4) & 255u;
    return type == 0x17u ? (revision & 15u) != 0u : type >= 0x18u && type <= 0x1au;
}
static int is_known(uint32_t revision) {
    const uint32_t type = (revision >> 4) & 255u;
    return (revision & (1u << 23)) && ((revision >> 12) & 15u) == 4u && type >= 0x17u && type <= 0x1au;
}

/* The button's pin: a plain input with its pull-up. */
static void setup_button(const struct wol *w) {
    const int d0 = is_d0(w->revision);
    change(PINCTRL_PA + (d0 ? 4u : 8u), 15u << 16, 0u);
    change(PINCTRL_PA + (d0 ? 20u : 32u), 3u << (d0 ? 4u : 24u), 2u << (d0 ? 4u : 24u));
    change(GIO_PA + 8u, 0u, 1u << 20);
}
static int button_down(void) {
    return !(rd(GIO_PA + 4u) & (1u << 20));
}

/* The green light, only on the Pi 5 and only if the firmware left the pin as an output. Its level now is lit. */
static int find_light(const struct wol *w, uint32_t *lit) {
    if (((w->revision >> 4) & 255u) != 0x17u) return 0;
    if ((rd(PINCTRL_AON_PA + 16u) >> (is_d0(w->revision) ? 0u : 4u)) & 15u) return 0;
    if (rd(GIO_AON_PA + 8u) & (1u << 9)) return 0;
    *lit = rd(GIO_AON_PA + 4u) & (1u << 9);
    return 1;
}
static void set_light(uint32_t lit, int on) {
    change(GIO_AON_PA + 4u, 1u << 9, on ? lit : lit ^ (1u << 9));
}

/* What the PMIC measures on its own rails, for the serial log. It doesn't see what hangs on 5 V directly. */
static void say_rails(const struct wol *w) {
    static const char command[] = "pmic_read_adc";
    volatile uint32_t *m = (volatile uint32_t *)MAIL_PA;
    volatile char *text = (volatile char *)&m[6];
    /* The buffer of this tag has to hold 1024 characters; the mailbox page behind MAIL_PA does. */
    m[0] = (7u + 256u) * 4u;
    m[1] = 0u;
    m[2] = 0x00030080u;
    m[3] = 1028u;
    m[4] = 0u;
    for (uint32_t i = 0; i < 257u; ++i)
        m[5u + i] = 0u;
    for (uint32_t i = 0; i < sizeof command; ++i)
        text[i] = command[i];
    m[262] = 0u;
    barrier();
    wr(MAILBOX_PA + 0x20u, (uint32_t)MAIL_PA | 8u);
    for (const uint64_t from = ticks(); ticks() - from < w->hz;) {
        if (rd(MAILBOX_PA + 0x18u) & (1u << 30)) continue;
        if (rd(MAILBOX_PA) != ((uint32_t)MAIL_PA | 8u)) continue;
        if (m[1] != 0x80000000u || m[5]) return;
        for (uint32_t i = 0; i < 1023u && text[i]; ++i) {
            if (text[i] == '\n') uart_putc(w->uart, '\r');
            uart_putc(w->uart, text[i]);
        }
        say(w, "\r\n");
        return;
    }
}
#endif

static int mdio(const struct wol *w, uint32_t phy, uint32_t reg, int value) { /* value < 0: read */
    const uint32_t op = value < 0 ? 2u : 1u;
    wr(w->gem + MAN,
       1u << 30 | op << 28 | phy << 23 | reg << 18 | 2u << 16 | (value < 0 ? 0u : (uint32_t)value));
    for (const uint64_t from = ticks(); !(rd(w->gem + NSR) & 4u);)
        if (ticks() - from > w->hz / 100u) return -1;
    return (int)(rd(w->gem + MAN) & 0xffffu);
}

static int find_phy(struct wol *w) {
    static const uint8_t places[] = {WOL_PHYS};
    for (uint32_t i = 0; i < sizeof places; ++i) {
        w->phy = places[i];
        const int id = mdio(w, w->phy, 2u, -1);
        if (id > 0 && id != 0xffff) return 1;
    }
    return 0;
}

/* Follows the cable. The speed is in Mbit/s, 0 without a link. */
static void check_link(struct wol *w) {
    static const uint16_t speeds[8] = {1000, 10, 10, 100, 1000, 100, 1000, 1000};
    (void)mdio(w, w->phy, 1u, -1); /* a lost link stays there until it has been read */
    const int status = mdio(w, w->phy, 1u, -1);
    uint32_t link = 0, full = 1;
    if (status >= 0 && status != 0xffff && (status & 4)) {
        const int summary = mdio(w, w->phy, 0x19u, -1);
        const uint32_t found = summary < 0 ? 0u : ((uint32_t)summary >> 8) & 7u;
        link = speeds[found];
        full = found != 1u && found != 3u && found != 6u;
    }
    if (link == w->link) return;
    w->link = link;
    if (link)
        change(w->gem + NCFGR, NCFGR_100 | NCFGR_FULL | NCFGR_1000,
               (link == 1000u  ? NCFGR_1000
                : link == 100u ? NCFGR_100
                               : 0u) |
                   (full ? NCFGR_FULL : 0u));
    say(w, "[WOL] link ");
    say_number(w, link);
    say(w, "\r\n");
}

static volatile uint32_t *descriptor(uint32_t i) {
    return (volatile uint32_t *)(RING_PA + 16u * i);
}
static void give_back(uint32_t i) {
    volatile uint32_t *d = descriptor(i);
    d[1] = 0u;
    barrier();
    d[0] = (uint32_t)(FRAMES_PA + i * FRAME_BYTES) | (i == RING_SIZE - 1u ? RX_WRAP : 0u);
}

/* From an empty ring. Also the way out if the receiver stopped after a flood. */
static void start_receiver(struct wol *w) {
    wr(w->gem + NCR, NCR_MPE);
    (void)rd(w->gem + NCR);
    wait_ms(w, 1u); /* a frame that is being written */
    for (uint32_t i = 0; i < RING_SIZE; ++i) {
        descriptor(i)[2] = (uint32_t)((FRAMES_PA + WOL_DMA_OFFSET) >> 32);
        descriptor(i)[3] = 0u;
        give_back(i);
    }
    barrier();
    w->tail = 0u;
    wr(w->gem + RSR, 0xffffffffu);
    wr(w->gem + RBQP, (uint32_t)RING_PA);
    wr(w->gem + RBQPH, (uint32_t)((RING_PA + WOL_DMA_OFFSET) >> 32));
    wr(w->gem + NCR, NCR_MPE | NCR_RE);
}

static int setup_ethernet(struct wol *w) {
    const uint64_t g = w->gem;
    const uint32_t id = (rd(g + MID) >> 16) & 0xfffu;
    if (id != 7u && id != 2u) return 0;
    wr(g + NCR, NCR_MPE | NCR_CLRSTAT);
    wr(g + IDR, 0xffffffffu);
    (void)rd(g + ISR);
    wr(g + TSR, 0xffffffffu);
    wr(g + USRIO, 1u); /* RGMII */
    /* Only our own address and everybody's. Frames above 1518 bytes and broken ones never reach the ring. */
    wr(g + NCFGR, NCFGR_MDC | NCFGR_BUS128 | NCFGR_DROP_FCS | NCFGR_DROP_PAUSE | NCFGR_1000 | NCFGR_FULL);
    if (!find_phy(w)) return 0;
    (void)mdio(w, w->phy, 4u, 0x01e1);
    (void)mdio(w, w->phy, 9u, 0x0300);
    (void)mdio(w, w->phy, 0u, 0x1200); /* negotiate the link again */
    const uint32_t queues = rd(g + DCFG6);
    if (!(queues & (1u << 23))) return 0; /* the ring has the long descriptors */
    wr(g + AMP, 0x00010808u);
    wr(g + DMACFG, DMACFG_ADDR64 | (FRAME_BYTES / 64u) << 16 | 3u << 8 | 16u);
    volatile uint32_t *dummy = (volatile uint32_t *)DUMMY_PA;
    dummy[0] = RX_USED | RX_WRAP;
    dummy[1] = dummy[2] = dummy[3] = 0u;
    barrier();
    for (uint32_t q = 1; q < 8u; ++q) {
        if (!(queues & (1u << q))) continue;
        wr(g + RBQP_Q + (q - 1u) * 4u, (uint32_t)DUMMY_PA);
        wr(g + IDR_Q + (q - 1u) * 4u, 0xffffffffu);
    }
    wr(g + HRB, 0u);
    wr(g + HRT, 0u);
    wr(g + SA1B,
       w->mac[0] | (uint32_t)w->mac[1] << 8 | (uint32_t)w->mac[2] << 16 | (uint32_t)w->mac[3] << 24);
    wr(g + SA1T, w->mac[4] | (uint32_t)w->mac[5] << 8);
    start_receiver(w);
    return 1;
}

/* Everything that has arrived. At most a ring full at a time, so that a flood can't keep us from the button. */
static uint32_t read_frames(struct wol *w, int *ours) {
    uint32_t n = 0;
    for (; n < RING_SIZE && !*ours; ++n) {
        volatile uint32_t *d = descriptor(w->tail);
        if (!(d[0] & RX_USED)) break;
        __asm__ volatile("dmb sy" ::: "memory");
        const uint32_t status = d[1], length = status & 0x1fffu;
        if ((status & RX_WHOLE) == RX_WHOLE && length <= FRAME_BYTES)
            *ours = wol_find((const volatile uint8_t *)(FRAMES_PA + w->tail * FRAME_BYTES), length, w->mac);
        give_back(w->tail);
        w->tail = (w->tail + 1u) % RING_SIZE;
    }
    w->frames += n;
    return n;
}

/* Every 10 ms. After a loss the receiver may bring nothing any more. A loss is remembered until frames have been
 * missing for 200 ms, however many were still in the ring; then the ring starts again. */
static void check_receiver(struct wol *w) {
    const uint32_t status = rd(w->gem + RSR);
    if (status & RSR_LOST) {
        wr(w->gem + RSR, status);
        w->lost = 1u;
    }
    w->quiet = w->frames == w->seen ? w->quiet + 1u : 0u;
    w->seen = w->frames;
    if (!w->lost || w->quiet < 20u) return;
    w->lost = w->quiet = 0u;
    ++w->restarts;
    start_receiver(w);
}

void malum_wol(uint64_t uart);
__attribute__((section(".text.boot"))) void malum_wol(uint64_t uart) {
    struct wol w;
    volatile uint32_t *notes[2] = {(volatile uint32_t *)WOL_NOTE_PA, (volatile uint32_t *)WOL_NOTE_COPY_PA};
    int asked = wol_note_read(notes[0], w.mac);
    if (!asked) asked = wol_note_read(notes[1], w.mac);
    if (!asked) return;
    wol_note_erase(notes[0]);
    wol_note_erase(notes[1]);
    barrier();

    w.uart = uart;
    w.gem = w.frames = w.seen = 0u;
    w.revision = w.phy = w.tail = w.restarts = w.lost = w.quiet = 0u;
    w.link = 1u; /* no speed, so the first look says something */
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(w.hz));
    say(&w, "[WOL] macOS has shut down. Listening instead of starting it\r\n");
    for (uint64_t pa = WOL_RAM_PA; pa < WOL_RAM_PA + RAM_BYTES; pa += 64u)
        __asm__ volatile("dc civac, %0" ::"r"(pa)); /* nothing of the firmware's may land on it later */
    barrier();

    uint32_t lit = 0;
    int light = 0;
#ifdef WOL_RP1
    uint32_t value = 0;
    if (!mail(0x00010002u, &value, 1u) || !is_known(value)) leave(&w, PSCI_OFF, "unknown board");
    w.revision = value;
    setup_button(&w);
    light = find_light(&w, &lit);
    value = 1u;
    (void)mail(0x00040002u, &value, 1u); /* screen off */
    slow_down(&w);
    const uint64_t rp1 = find_rp1();
    if (!rp1) leave(&w, PSCI_OFF, "no RP1");
    reset_phy(&w, rp1);
    w.gem = rp1 + GEM_OFFSET;
#else
    w.gem = WOL_TEST_GEM;
    setup_button(&w);
#endif
    if (!setup_ethernet(&w)) leave(&w, PSCI_OFF, "no Ethernet");

    /* The counter wakes WFE about every 2.7 ms: an event each time its bit 15 turns to 1. */
    __asm__ volatile("msr cnthctl_el2, %0\nisb" ::"r"(3ULL | 1ULL << 2 | 15ULL << 4));

    const uint64_t begin = ticks();
    uint64_t next_link = begin, next_word = begin, next_look = begin, down_since = begin;
    uint32_t words = 0, light_on = 2u;
    int was_down = 1, ready = 0; /* the button counts once it has been up: it may still be held from before */
    for (;;) {
        int ours = 0;
        const uint32_t got = read_frames(&w, &ours);
        if (ours) leave(&w, PSCI_RESET, "magic packet for this Pi");
        const uint64_t now = ticks();
        if (now >= next_look) {
            next_look = now + w.hz / 100u;
            check_receiver(&w);
            /* Start on letting go. A long press is the PMIC's: it cuts the power by itself. */
            const int down = button_down();
            if (down && !was_down) down_since = now;
            if (!down && was_down && ready && now - down_since > w.hz / 50u)
                leave(&w, PSCI_RESET, "power button");
            if (!down) ready = 1;
            if (!ready && now - begin > w.hz * 30u) leave(&w, PSCI_OFF, "the power button can't be read");
            was_down = down;
            /* A short blink every 3 seconds: off, but listening. */
            const uint32_t on = (now - begin) % (w.hz * 3u) < w.hz / 16u;
#ifdef WOL_RP1
            if (light && on != light_on) set_light(lit, (int)on);
#endif
            light_on = on;
        }
        if (now >= next_link) {
            next_link = now + w.hz / 2u;
            check_link(&w);
        }
        if (now >= next_word) {
            next_word = now + w.hz * 10u;
            say(&w, "[WOL] listening ");
            say_number(&w, (now - begin) / w.hz);
            say(&w, " s, link ");
            say_number(&w, w.link);
            say(&w, ", frames ");
            say_number(&w, w.frames);
            say(&w, ", receiver restarts ");
            say_number(&w, w.restarts);
#ifdef WOL_RP1
            uint32_t heat[2] = {0u, 0u};
            if (mail(0x00030006u, heat, 2u)) {
                say(&w, ", C ");
                say_number(&w, heat[1] / 1000u);
            }
#endif
            say(&w, "\r\n");
#ifdef WOL_RP1
            if (words == 3u) say_rails(&w);
#endif
            ++words;
        }
        if (!got) __asm__ volatile("wfe");
    }
    (void)light;
    (void)lit;
    (void)light_on;
    (void)words;
}
