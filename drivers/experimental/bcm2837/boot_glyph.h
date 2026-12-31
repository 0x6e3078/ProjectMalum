// SPDX-License-Identifier: MIT
#pragma once
#include <stdint.h>

// Original Pi 3 console lettering. Each pair is a pen position (x 0..8, y 0..C).
// A space lifts the pen. The 2x2 pen leaves two pixels of spacing in a 12x16 cell.
static inline void boot_glyph(uint8_t ch, uint16_t rows[14]) {
    static const char strokes[64][40] = {
        "",                                      // space
        "4047 4B4C",                             // !
        "2023 6063",                             // "
        "30330C 80835C 0484 0888",               // #
        "8161210314256576886A0A 404C",           // $
        "0C80 00102122030200 686A7C8C8A7868",    // %
        "8C0240606253080A2C4C87",                // &
        "505230",                                // '
        "7025277C",                              // (
        "1065671C",                              // )
        "146A 641A 0686",                        // *
        "0686 424A",                             // +
        "4A4B2C",                                // ,
        "0686",                                  // -
        "4B4C",                                  // .
        "0C80",                                  // /
        "2060828A6C2C0A0220 0983",               // 0
        "13404C 1C7C",                           // 1
        "0220608284670C8C",                      // 2
        "00804666888A6C1C0B",                    // 3
        "606C 600888",                           // 4
        "80000565878A6C1C0B",                    // 5
        "7030040A2C6C8A886606",                  // 6
        "00802C",                                // 7
        "206082846626040220 2666888A6C2C0A0826", // 8
        "8666260402206082884C1C",                // 9
        "4344 494A",                             // :
        "4344 494B2C",                           // ;
        "81068B",                                // <
        "0484 0888",                             // =
        "01860B",                                // >
        "02206082844648 4B4C",                   // ?
        "6C2C0A02206082896963333969",            // @
        "0C0440848C 0787",                       // A
        "0C006082846606 66888A6C0C",             // B
        "826020020A2C6C8A",                      // C
        "0C005083895C0C",                        // D
        "80000C8C 0666",                         // E
        "80000C 0666",                           // F
        "826020020A2C6C8A8747",                  // G
        "000C 808C 0686",                        // H
        "1070 404C 1C7C",                        // I
        "20808A6C2C0A08",                        // J
        "000C 8007 358C",                        // K
        "000C8C",                                // L
        "0C0046808C",                            // M
        "0C008C80",                              // N
        "305083895C3C090330",                    // O
        "0C006082856707",                        // P
        "206082896C2C0A0220 488C",               // Q
        "0C006082846606 468C",                   // R
        "81602002042666888A6C2C0A",              // S
        "0080 404C",                             // T
        "000A2C6C8A80",                          // U
        "00064C8680",                            // V
        "00082C466C8880",                        // W
        "008C 800C",                             // X
        "004680 464C",                           // Y
        "00800C8C",                              // Z
        "70202C7C",                              // [
        "008C",                                  // backslash
        "10606C1C",                              // ]
        "044084",                                // ^
        "0C8C",                                  // _
    };
    if (ch >= 'a' && ch <= 'z') ch -= 'a' - 'A';
    if (ch < ' ' || ch > '_') ch = '?';
    for (unsigned i = 0; i < 14; ++i)
        rows[i] = 0;
    int x = 0, y = 0, lift = 1;
    for (const char *p = strokes[ch - ' ']; *p;) {
        if (*p == ' ') {
            ++p;
            lift = 1;
            continue;
        }
        int u = p[0] - '0', v = p[1] <= '9' ? p[1] - '0' : p[1] - 'A' + 10;
        p += 2;
        if (lift) {
            x = u;
            y = v;
            lift = 0;
        }
        int dx = u > x ? u - x : x - u, dy = v > y ? v - y : y - v;
        int steps = dx > dy ? dx : dy;
        int ex = steps / 2, ey = steps / 2;
        for (int i = 0; i <= steps; ++i) {
            rows[y] |= 3u << x;
            rows[y + 1] |= 3u << x;
            if (i == steps) break;
            ex += dx;
            ey += dy;
            if (ex >= steps) {
                x += u > x ? 1 : -1;
                ex -= steps;
            }
            if (ey >= steps) {
                y += v > y ? 1 : -1;
                ey -= steps;
            }
        }
    }
}
