#pragma once
/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9 / 93394501) by Cosmo; MIT license. */
#include <stdint.h>

namespace malum::bt {

// Bluetooth Core, Vol 4, Parts A and E §5.4. Payloads are opaque, even
// when they contain bytes identical to a command or completion header.
struct H4Data {
    uint16_t remaining;
    uint8_t header, low, type;

    bool idle() const { return !remaining && !header; }

    bool consume(uint8_t b) {
        if (remaining) {
            --remaining;
        } else if (header) {
            if (--header == 0) {
                if (type == 3)
                    remaining = b; // synchronous
                else
                    remaining = low | ((type == 5 ? b & 0x3f : b) << 8);
            } else if (header == 1) {
                low = b;
            }
        } else {
            if (b != 2 && b != 3 && b != 5) return false;
            type = b;
            header = b == 3 ? 3 : 4;
        }
        return true;
    }
};

// Observe only commands actually sent to the chip. BlueTool's local
// firmware probe never goes over this wire.
struct H4Commands {
    H4Data data;
    uint8_t header, remaining;
    uint16_t opcode;
    uint8_t first; // the first parameter byte, 0 without parameters
    bool fresh;

    // True when this byte completes a command; `opcode` names it.
    bool completes(uint8_t b) {
        if (remaining) {
            if (fresh) first = b;
            fresh = false;
            return --remaining == 0;
        }
        if (!header) {
            if (!data.consume(b) && b == 1) header = 3;
        } else if (--header == 2) {
            opcode = b;
        } else if (header == 1) {
            opcode |= uint16_t(b) << 8;
        } else {
            remaining = b;
            first = 0;
            fresh = b != 0;
            return !remaining;
        }
        return false;
    }

    bool chipQuery(uint8_t b) { return completes(b) && opcode == 0xfc79; }

    // Between two packets, so the driver may put one of its own on the wire.
    bool between() const { return !remaining && !header && data.idle(); }
    bool idle() const { return between(); }
};

struct ChipReports {
    uint32_t queries, replies, substituted;
    uint32_t bad_type; // bytes that cannot start a packet: the stream has lost its framing
    uint8_t status, chip, length;
};

// Command Complete events wait for their full return parameters, and so do the
// short events the driver keeps a record of. `inspect` sees each of those whole
// and returns whether to pass it on. Everything else is forwarded as it arrives.
// The serial worker reserves room for one complete event before reading.
struct H4Receive {
    H4Data data;
    uint8_t packet[3 + 255];
    uint16_t used;
    uint8_t passthrough;

    // The next byte starts a packet.
    bool idle() const { return !used && !passthrough && data.idle(); }

    static bool whole(uint8_t event, unsigned length) {
        return event == 0x0e ||
               (length <= 4 && (event == 0x05 || event == 0x0f || event == 0x10 || event == 0x1a));
    }

    template <class Write> void receive(uint8_t b, ChipReports &report, Write write) {
        receive(b, report, write, [](const uint8_t *, unsigned) { return true; });
    }

    template <class Write, class Inspect>
    void receive(uint8_t b, ChipReports &report, Write write, Inspect inspect) {
        if (passthrough) {
            --passthrough;
            write(&b, 1);
            return;
        }
        if (!used) {
            const bool payload = data.consume(b);
            if (payload || b != 4) {
                if (!payload) ++report.bad_type;
                write(&b, 1);
                return;
            }
        }
        packet[used++] = b;
        if (used < 3) return;
        const unsigned length = packet[2];
        if (!whole(packet[1], length)) {
            passthrough = length;
        } else if (used < 3 + length) {
            return;
        } else if (packet[1] == 0x0e && length >= 4 && packet[4] == 0x79 && packet[5] == 0xfc) {
            ++report.replies;
            report.status = packet[6];
            report.length = length;
            report.chip = length >= 5 ? packet[7] : 0;
            // Keep the existing macOS controller mapping and compatibility
            // response for a failed or incomplete version query.
            if (report.status || length < 5) {
                ++report.substituted;
                static constexpr uint8_t response[] = {4, 0x0e, 10, 1, 0x79, 0xfc, 0, 0x5c, 0, 0, 0, 0, 0};
                write(response, sizeof(response));
                used = 0;
                return;
            }
            packet[7] = 0x5c;
        }
        if (passthrough || inspect(packet, used)) write(packet, used);
        used = 0;
    }
};

} // namespace malum::bt
