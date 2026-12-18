/* Metallib header retag for the iOS Simulator's Metal host (pure functions on bytes).
 *
 * CoreSimulator's SimMetalHost replays a simulated device's Metal calls on the host GPU. The
 * simulated CoreAnimation hands it its shader libraries through -newLibraryWithData:, built for
 * the iOS Simulator, and Metal's library loader refuses them on this device ("library format is
 * not supported on this platform"). Our compiler takes AIR from any platform, so the host retags
 * a copy of the header as macOS before Metal reads it; with that, the libraries load and the
 * simulator's backboardd and SpringBoard run (Pi 5, Xcode 27.3, iOS 27.3 runtime).
 *
 * Header fields used here (all observed on the libraries the simulator sends):
 *   0..3   "MTLB"
 *   4..5   platform word, u16 little-endian; macOS libraries have bit 15 set (0x8001), the
 *          simulator's have it clear (0x0001)
 *   11     target OS: low 7 bits 1 = macOS, 7 = iOS Simulator; bit 7 is kept as it is
 *   12..15 target OS version, u16 major and u16 minor
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

#define MALUM_MTLB_HEADER_MIN 16u
#define MALUM_MTLB_OS_MACOS 0x01u
#define MALUM_MTLB_OS_IOS_SIMULATOR 0x07u

/* 1 when b holds a metallib header that Metal on macOS would refuse as another platform's:
 * the platform word lacks the macOS bit, or the target OS is the iOS Simulator. */
static inline int malum_mtlb_needs_macos_retag(const uint8_t *b, size_t len) {
    if (!b || len < MALUM_MTLB_HEADER_MIN) return 0;
    if (b[0] != 'M' || b[1] != 'T' || b[2] != 'L' || b[3] != 'B') return 0;
    return !(b[5] & 0x80u) || (b[11] & 0x7fu) == MALUM_MTLB_OS_IOS_SIMULATOR;
}

/* Retags the header in b (a copy: never the caller's buffer) as a macOS library. An iOS
 * Simulator target becomes macOS with the minor OS version cleared (the simulator SDK's minor
 * version can be newer than the host's macOS). Returns 1 when b was changed. */
static inline int malum_mtlb_retag_macos(uint8_t *b, size_t len) {
    if (!malum_mtlb_needs_macos_retag(b, len)) return 0;
    b[5] = (uint8_t)(b[5] | 0x80u);
    if ((b[11] & 0x7fu) == MALUM_MTLB_OS_IOS_SIMULATOR) {
        b[11] = (uint8_t)((b[11] & 0x80u) | MALUM_MTLB_OS_MACOS);
        b[14] = 0;
        b[15] = 0;
    }
    return 1;
}
