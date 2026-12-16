#pragma once
/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission.
 *
 * USB-IF Mass Storage Class Bulk-Only Transport 1.0 (sections 5 and 6) wire framing
 * and SCSI-10 / SCSI-16 command builders.
 */

#include "usb_storage_rp1.hpp"

// The wrappers are little endian. Fields within the SCSI CDB are big endian.
// No native structs or pointers travel on the wire.
namespace ravyn::usb_stor::bot {

constexpr uint32_t little32(const uint8_t *p) noexcept {
    uint32_t value = 0;
    for (unsigned i = 4; i; --i)
        value = (value << 8) | p[i - 1];
    return value;
}

constexpr void store32(uint8_t *p, uint32_t value) noexcept {
    for (unsigned i = 0; i < 4; ++i)
        p[i] = static_cast<uint8_t>(value >> (i * 8));
}

struct Command {
    uint8_t length;
    uint8_t bytes[16];

    constexpr void big_endian(unsigned offset, unsigned width, uint64_t value) noexcept {
        while (width) {
            bytes[offset + --width] = static_cast<uint8_t>(value);
            value >>= 8;
        }
    }
};

inline constexpr Command inquiry{6, {0x12, 0, 0, 0, 36}};
inline constexpr Command sense{6, {0x03, 0, 0, 0, 18}};
inline constexpr Command ready{6, {0}};
inline constexpr Command flush{10, {0x35}};
inline constexpr Command capacity{10, {0x25}};
inline constexpr Command capacity16{16, {0x9e, 0x10, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 32}};

constexpr Command blocks(bool writing, bool wide, uint64_t lba, uint32_t count) noexcept {
    Command c{};
    if (wide || lba > UINT32_MAX) {
        c.length = 16;
        c.bytes[0] = writing ? 0x8a : 0x88;
        c.big_endian(2, 8, lba);
        c.big_endian(10, 4, count);
    } else {
        c.length = 10;
        c.bytes[0] = writing ? 0x2a : 0x28;
        c.big_endian(2, 4, lba);
        c.big_endian(7, 2, count);
    }
    return c;
}

// Numeric values are also used by the block driver's failure diagnostics.
enum class Failure : uint8_t {
    none = 0,
    command = 1,
    data = 2,
    short_data = 3,
    status = 4,
    invalid_status = 5,
    device = 6,
    residue = 7
};

struct Result {
    Failure failure;
    uint8_t status;
    uint32_t expected_tag;
    uint32_t transferred;
    uint32_t status_size;
    uint32_t signature;
    uint32_t tag;
    uint32_t residue;

    bool ok() const noexcept { return failure == Failure::none; }
};

class Transport {
    const BulkDeviceConfig &port;

    bool transfer(bool input, void *bytes, uint32_t size, uint32_t &actual) const noexcept {
        actual = 0;
        return port.bulk_xfer(port, input, bytes, size, &actual);
    }

    void clear_halt(bool input) const noexcept {
        if (port.recover_stall) port.recover_stall(port, input);
    }

    bool send(const Command &cmd, uint32_t tag, uint32_t size, bool input) const noexcept {
        if (!port.bulk_xfer || !cmd.length || cmd.length > sizeof(cmd.bytes)) return false;
        uint8_t wrapper[31] = {'U', 'S', 'B', 'C'};
        store32(wrapper + 4, tag);
        store32(wrapper + 8, size);
        wrapper[12] = input ? 0x80 : 0;
        wrapper[14] = cmd.length; // LUN 0, reserved bits and padding stay zero
        for (unsigned i = 0; i < cmd.length; ++i)
            wrapper[15 + i] = cmd.bytes[i];
        uint32_t actual = 0;
        if (transfer(false, wrapper, sizeof(wrapper), actual)) return true;
        clear_halt(false);
        return false;
    }

    Failure receive(Result &r) const noexcept {
        uint8_t bytes[13]{};
        if (!transfer(true, bytes, sizeof(bytes), r.status_size)) {
            clear_halt(true);
            if (!transfer(true, bytes, sizeof(bytes), r.status_size)) return Failure::status;
        }
        r.signature = little32(bytes);
        r.tag = little32(bytes + 4);
        r.residue = little32(bytes + 8);
        r.status = bytes[12];
        if (r.status_size != sizeof(bytes) || r.signature != 0x53425355u || r.tag != r.expected_tag)
            return Failure::invalid_status;
        return Failure::none;
    }

  public:
    explicit Transport(const BulkDeviceConfig &config) noexcept : port(config) {}

    Result execute(uint32_t tag, const Command &cmd, bool input, void *buffer, uint32_t size) const noexcept {
        Result r{};
        r.expected_tag = tag;
        if ((size && !buffer) || !send(cmd, tag, size, input)) {
            r.failure = Failure::command;
            return r;
        }

        // Inquiry and request sense may return less than the allocation length.
        const bool variable = cmd.bytes[0] == inquiry.bytes[0] || cmd.bytes[0] == sense.bytes[0];
        if (size) {
            if (!transfer(input, buffer, size, r.transferred)) {
                clear_halt(input);
                r.failure = Failure::data;
            } else if (!variable && r.transferred != size) {
                r.failure = Failure::short_data;
            }
        }

        // Always drain status after the data phase, including a stalled endpoint.
        const auto status_error = receive(r);
        if (status_error != Failure::none)
            r.failure = status_error;
        else if (r.ok() && r.status)
            r.failure = Failure::device;
        else if (r.ok() && !variable && r.residue)
            r.failure = Failure::residue;
        return r;
    }
};

} // namespace ravyn::usb_stor::bot
