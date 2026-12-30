/* SPDX-License-Identifier: MIT */
/* Wake on LAN: the note that macOS leaves for the next start, and the search for a magic packet. Plain functions,
 * shared by the kext (wake_on_lan_pi5.cpp), the listener (stage1_wol.c) and the host tests. */
#ifndef MALUM_WOL_PACKET_H
#define MALUM_WOL_PACKET_H
#include <stdint.h>

/* The note is in RAM twice, because a lost one would turn "Shut Down" into a restart. Both places are in the
 * first GiB, which every board has, below the RAM that macOS gets (0x42f04000) and above everything that our image
 * uses. A Pi 5 with 8 GB kept both over a restart; panic_restart.h says what was tried. The first is behind the
 * panic counter's three words, in a cache line of its own. A staged ramdisk can cover the second. */
#ifndef WOL_NOTE_PA
#define WOL_NOTE_PA 0x20000040ULL
#define WOL_NOTE_COPY_PA 0x0b000040ULL
#endif
#define WOL_NOTE_WORDS 5u
#define WOL_NOTE_MAGIC 0x4d574f4cu
#define WOL_MAC_BYTES 6u
#define WOL_PACKET_BYTES (WOL_MAC_BYTES + 16u * WOL_MAC_BYTES) /* six times ff, then the address 16 times */

/* CRC-32 (IEEE 802.3), bit by bit: it runs over ten bytes twice per shutdown. */
static inline uint32_t wol_crc(const uint8_t *bytes, uint32_t length) {
    uint32_t crc = 0xffffffffu;
    for (uint32_t i = 0; i < length; ++i) {
        crc ^= bytes[i];
        for (uint32_t bit = 0; bit < 8u; ++bit)
            crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}

/* An address of one device: neither a group's nor empty. */
static inline int wol_mac_ok(const uint8_t *mac) {
    return (mac[0] & 1u) == 0u && (mac[0] | mac[1] | mac[2] | mac[3] | mac[4] | mac[5]) != 0u;
}

static inline uint32_t wol_note_check(const uint8_t *mac) {
    uint8_t bytes[4u + WOL_MAC_BYTES] = {'M', 'W', 'O', 'L', 0, 0, 0, 0, 0, 0};
    for (uint32_t i = 0; i < WOL_MAC_BYTES; ++i)
        bytes[4u + i] = mac[i];
    return wol_crc(bytes, sizeof bytes);
}

static inline void wol_note_erase(volatile uint32_t *note) {
    for (uint32_t i = 0; i < WOL_NOTE_WORDS; ++i)
        note[i] = 0u;
}

static inline void wol_note_write(volatile uint32_t *note, const uint8_t *mac) {
    const uint32_t check = wol_note_check(mac);
    note[0] = 0u; /* never a whole note with half an address */
    note[1] = mac[0] | (uint32_t)mac[1] << 8 | (uint32_t)mac[2] << 16 | (uint32_t)mac[3] << 24;
    note[2] = mac[4] | (uint32_t)mac[5] << 8;
    note[3] = check;
    note[4] = ~check;
    note[0] = WOL_NOTE_MAGIC;
}

/* 1 and the address if there is a whole note. What RAM holds after a power cut fails one of the checks. */
static inline int wol_note_read(const volatile uint32_t *note, uint8_t *mac) {
    if (note[0] != WOL_NOTE_MAGIC) return 0;
    const uint32_t low = note[1], high = note[2], check = note[3];
    if (high >> 16 || note[4] != ~check) return 0;
    for (uint32_t i = 0; i < 4u; ++i)
        mac[i] = (uint8_t)(low >> (8u * i));
    mac[4] = (uint8_t)high;
    mac[5] = (uint8_t)(high >> 8);
    return wol_mac_ok(mac) && wol_note_check(mac) == check;
}

/* Is there a whole magic packet at `at`? */
static inline int wol_packet_at(const volatile uint8_t *frame, uint32_t length, uint32_t at,
                                const uint8_t *mac) {
    if (length < WOL_PACKET_BYTES || at > length - WOL_PACKET_BYTES) return 0;
    for (uint32_t i = 0; i < WOL_MAC_BYTES; ++i)
        if (frame[at + i] != 0xffu) return 0;
    for (uint32_t i = 0; i < 16u * WOL_MAC_BYTES; ++i)
        if (frame[at + WOL_MAC_BYTES + i] != mac[i % WOL_MAC_BYTES]) return 0;
    return 1;
}

/* A magic packet for `mac` anywhere behind the Ethernet header, so the port, the protocol and VLAN tags don't
 * matter. The listener reads the frame uncached and has to keep up with a flood, so it looks at 8 aligned bytes in
 * every 88: the 96 bytes of addresses always hold one such group, and it is a piece of the repeated address. Only
 * where that fits are the bytes around it compared. `frame` is aligned to 8 bytes. */
static inline int wol_find(const volatile uint8_t *frame, uint32_t length, const uint8_t *mac) {
    const uint32_t header = 14u, sync = WOL_MAC_BYTES, addresses = 16u * WOL_MAC_BYTES;
    if (length < header + WOL_PACKET_BYTES) return 0;
    for (uint32_t probe = 16u; probe + 8u <= length; probe += 88u) {
        const uint64_t word = *(const volatile uint64_t *)(frame + probe);
        for (uint32_t turn = 0; turn < WOL_MAC_BYTES; ++turn) {
            uint32_t same = 0;
            while (same < 8u && (uint8_t)(word >> (8u * same)) == mac[(turn + same) % WOL_MAC_BYTES])
                ++same;
            if (same < 8u) continue;
            /* The addresses begin `turn` bytes before the probe, or whole addresses earlier. */
            for (uint32_t back = turn; back + 8u <= addresses; back += WOL_MAC_BYTES)
                if (probe >= header + sync + back && wol_packet_at(frame, length, probe - back - sync, mac))
                    return 1;
        }
    }
    return 0;
}
#endif
