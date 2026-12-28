#pragma once
/* What the driver itself knows about HCI: the read-only capability queries it publishes, a record of what the
 * controller refuses or reports, the voice (SCO) route, and the loopback self-test. Bluetooth Core Vol 4 Part E.
 * No kernel calls, so tests/bluetooth_uart_driver.cpp covers it on the host. */

#include <stdint.h>

namespace malum::bt {

namespace hci {
inline constexpr uint16_t kReset = 0x0c03u;
inline constexpr uint16_t kReadBufferSize = 0x1005u;
inline constexpr uint16_t kWriteLoopbackMode = 0x1802u;
inline constexpr uint16_t kLeSetRandomAddress = 0x2005u;
inline constexpr uint16_t kLeSetAdvertisingEnable = 0x200au;
inline constexpr uint16_t kLeSetScanEnable = 0x200cu;
/* Broadcom offloads that this chip lacks. The first parameter byte names the function. */
inline constexpr uint16_t kLeMeta = 0xfce9u;
inline constexpr uint16_t kLeExtendedAdvertising = 0xfd4eu;
/* Broadcom: the five bytes of voice routing, the first being 0 for the PCM pins and 1 for HCI. */
inline constexpr uint16_t kWriteScoRoute = 0xfc1cu;
inline constexpr uint16_t kReadScoRoute = 0xfc1du;

inline constexpr uint8_t kEventDisconnected = 0x05u;
inline constexpr uint8_t kEventComplete = 0x0eu;
inline constexpr uint8_t kEventStatus = 0x0fu;
inline constexpr uint8_t kEventHardwareError = 0x10u;
inline constexpr uint8_t kEventOverflow = 0x1au;
} // namespace hci

/* Queries that change nothing in the controller. Each answer is published as it came, status first. */
struct CapabilityQuery {
    uint16_t opcode;
    uint8_t parameters, parameter; /* 0 or 1 parameter bytes */
    const char *key;
};
inline constexpr CapabilityQuery kCapabilityQueries[] = {
    {0x1001u, 0u, 0u, "MalumHciVersion"},       {0x1002u, 0u, 0u, "MalumHciCommands"},
    {0x1003u, 0u, 0u, "MalumHciFeatures"},      {0x1004u, 1u, 1u, "MalumHciFeaturesPage1"},
    {0x1004u, 1u, 2u, "MalumHciFeaturesPage2"}, {hci::kReadBufferSize, 0u, 0u, "MalumHciBuffers"},
    {0x100bu, 0u, 0u, "MalumHciCodecs"},        {0x2002u, 0u, 0u, "MalumLeBuffers"},
    {0x2003u, 0u, 0u, "MalumLeFeatures"},       {0x200fu, 0u, 0u, "MalumLeAcceptList"},
    {0x201cu, 0u, 0u, "MalumLeStates"},         {0x202au, 0u, 0u, "MalumLeResolvingList"},
    {0x202fu, 0u, 0u, "MalumLeMaxDataLength"},  {hci::kReadScoRoute, 0u, 0u, "MalumScoRouteDefault"},
};

/* Commands the controller refused, and trouble it reported. No addresses and no payload are kept. */
struct LinkJournal {
    struct Refused { /* published as it is: opcode, status and count, little-endian */
        uint16_t opcode, status;
        uint32_t count;
    };
    static_assert(sizeof(Refused) == 8);
    static constexpr uint32_t kSlots = 24u;
    Refused refused[kSlots];
    uint32_t used;
    uint32_t hardware_errors, overflows, link_timeouts;
    uint8_t last_hardware_error;
    uint32_t changes;

    /* Which offloads macOS asks for: opcode, function and count. */
    static constexpr uint32_t kOffloads = 16u;
    Refused offloads[kOffloads];
    uint32_t offloads_used;

    /* A new random address is refused while the controller scans or advertises (Core Vol 4 Part E 7.8.4). The old
     * one then stays in use until macOS tries again. */
    bool le_scanning, le_advertising, address_stale;
    uint32_t address_set, address_refused_busy, address_refused_idle;

    /* A command from macOS, with its first parameter byte. */
    void sent(uint16_t opcode, uint8_t first) noexcept {
        if (opcode == hci::kReset) le_scanning = le_advertising = false;
        if (opcode == hci::kLeSetScanEnable) le_scanning = first != 0u;
        if (opcode == hci::kLeSetAdvertisingEnable) le_advertising = first != 0u;
        if (opcode == hci::kLeMeta || opcode == hci::kLeExtendedAdvertising)
            tally(offloads, kOffloads, offloads_used, opcode, first);
    }

    /* A complete event packet, starting with the H4 type byte. */
    void note(const uint8_t *packet, uint32_t size) noexcept {
        if (size < 4u || packet[0] != 4u) return;
        const uint32_t length = packet[2];
        if (size != 3u + length) return;
        switch (packet[1]) {
        case hci::kEventComplete:
            if (length >= 4u && packet[6]) refuse(opcode_at(packet + 4), packet[6]);
            if (length >= 4u && opcode_at(packet + 4) == hci::kLeSetRandomAddress) address_answer(packet[6]);
            break;
        case hci::kEventStatus:
            if (length == 4u && packet[3]) refuse(opcode_at(packet + 5), packet[3]);
            break;
        case hci::kEventHardwareError:
            ++hardware_errors;
            last_hardware_error = packet[3];
            ++changes;
            break;
        case hci::kEventOverflow:
            ++overflows;
            ++changes;
            break;
        case hci::kEventDisconnected:
            if (length == 4u && packet[6] == 0x08u) {
                ++link_timeouts;
                ++changes;
            }
            break;
        default:
            break;
        }
    }

  private:
    static uint16_t opcode_at(const uint8_t *p) noexcept { return static_cast<uint16_t>(p[0] | (p[1] << 8)); }
    void refuse(uint16_t opcode, uint8_t status) noexcept { tally(refused, kSlots, used, opcode, status); }
    void address_answer(uint8_t status) noexcept {
        ++changes;
        address_stale = status != 0u;
        if (!status)
            ++address_set;
        else if (le_scanning || le_advertising)
            ++address_refused_busy;
        else
            ++address_refused_idle;
    }
    void tally(Refused *list, uint32_t slots, uint32_t &n, uint16_t opcode, uint16_t value) noexcept {
        ++changes;
        for (uint32_t i = 0; i < n; ++i) {
            if (list[i].opcode == opcode && list[i].status == value) {
                ++list[i].count;
                return;
            }
        }
        if (n < slots) list[n++] = {opcode, value, 1u};
    }
};

/* Voice for headset calls has to reach macOS over HCI: the Pi 5 device tree describes no audio link to the
 * chip's PCM port. The route is a vendor setting. If the chip forgets it on HCI_Reset, which bluetoothd
 * sends first of all, it is written again behind every reset, before bluetoothd sees the reset complete.
 * A route that macOS writes itself is left alone. */
struct ScoRoute {
    enum class Next : uint8_t { Deliver, Hold, Swallow };

    uint8_t route[5];
    bool keep; /* set once the bring-up has seen a reset drop the route */
    bool host_routes;
    uint8_t held[16];
    uint8_t held_size;
    bool reset_sent, waiting;
    uint32_t rewrites, failures;

    void open() noexcept {
        host_routes = reset_sent = waiting = false;
        held_size = 0u;
    }

    void host_command(uint16_t opcode) noexcept {
        if (opcode == hci::kReset) reset_sent = true;
        if (opcode == hci::kWriteScoRoute) host_routes = true;
    }

    /* Decides about one Command Complete packet. `inject` sends nine bytes to the chip and returns false if the
     * outgoing stream is not between packets. After Swallow the caller delivers held[0..held_size). */
    template <class Inject>
    Next command_complete(const uint8_t *packet, uint32_t size, Inject inject) noexcept {
        if (size < 7u) return Next::Deliver;
        const uint16_t opcode = static_cast<uint16_t>(packet[4] | (packet[5] << 8));
        /* Once the caller has given up on the answer (nothing held), a late one is still kept from macOS, but
         * not if macOS has written the route since: then the answer can be to its own command. */
        if (waiting && opcode == hci::kWriteScoRoute) {
            waiting = false;
            if (!held_size && host_routes) return Next::Deliver;
            if (packet[6]) ++failures;
            return Next::Swallow;
        }
        if (opcode != hci::kReset || !reset_sent) return Next::Deliver;
        reset_sent = false;
        if (!keep || host_routes || packet[6] || size > sizeof(held)) return Next::Deliver;
        const uint8_t command[9] = {1u,
                                    hci::kWriteScoRoute & 0xffu,
                                    hci::kWriteScoRoute >> 8,
                                    5u,
                                    route[0],
                                    route[1],
                                    route[2],
                                    route[3],
                                    route[4]};
        if (!inject(command, sizeof(command))) {
            ++failures;
            return Next::Deliver;
        }
        for (uint32_t i = 0; i < size; ++i)
            held[i] = packet[i];
        held_size = static_cast<uint8_t>(size);
        waiting = true;
        ++rewrites;
        return Next::Hold;
    }
};

/* For images built with MALUM_BT_TEST=1: the controller's local loopback returns every ACL packet over the UART without using the
 * radio. That gives the transport's real speed and shows lost or changed bytes. */
struct LoopbackTest {
    static constexpr uint32_t kMaxPacket = 5u + 1100u;

    uint16_t acl_size, acl_slots; /* from Read_Buffer_Size */
    uint16_t handle;
    bool connected, entered, refused;
    uint32_t to_send, sent, returned, in_flight; /* packets */
    uint32_t wrong;                              /* packets with an unexpected length or content */
    uint64_t payload;                            /* returned bytes */

    void begin(uint16_t size, uint16_t slots, uint32_t packets) noexcept {
        *this = {};
        acl_size = size > 1100u ? uint16_t(1100u) : size;
        acl_slots = slots;
        to_send = packets;
    }

    static uint8_t pattern(uint32_t packet, uint32_t i) noexcept {
        return static_cast<uint8_t>(packet * 31u + i * 7u + (i >> 8));
    }

    bool ready() const noexcept { return connected && entered; }
    bool done() const noexcept { return refused || returned >= to_send; }

    /* The next packet to send, or 0 if there is none or the controller has no free buffer. */
    uint32_t next(uint8_t *out) noexcept {
        if (!ready() || sent >= to_send || in_flight >= acl_slots) return 0u;
        out[0] = 2u;
        out[1] = static_cast<uint8_t>(handle);
        out[2] = static_cast<uint8_t>((handle >> 8) | 0x20u); /* first packet of a message */
        out[3] = static_cast<uint8_t>(acl_size);
        out[4] = static_cast<uint8_t>(acl_size >> 8);
        for (uint32_t i = 0; i < acl_size; ++i)
            out[5u + i] = pattern(sent, i);
        ++sent;
        ++in_flight;
        return 5u + acl_size;
    }

    void receive(uint8_t b) noexcept {
        if (used_ < sizeof(packet_)) packet_[used_] = b;
        ++used_;
        const uint32_t header = packet_[0] == 4u ? 3u : packet_[0] == 3u ? 4u : 5u;
        if (used_ < header) return;
        const uint32_t length = packet_[0] == 4u   ? packet_[2]
                                : packet_[0] == 3u ? packet_[3]
                                                   : packet_[3] | (packet_[4] << 8);
        if (used_ < header + length) return;
        if (packet_[0] == 4u)
            event(length);
        else if (packet_[0] == 2u)
            data(length);
        used_ = 0u;
    }

  private:
    uint8_t packet_[kMaxPacket];
    uint32_t used_;

    void event(uint32_t length) noexcept {
        const uint8_t *p = packet_ + 3;
        if (packet_[1] == 0x03u && length == 11u && !p[0] && p[9] == 1u && !connected) {
            handle = static_cast<uint16_t>((p[1] | (p[2] << 8)) & 0xfffu);
            connected = true;
        } else if (packet_[1] == hci::kEventComplete && length >= 4u &&
                   (p[1] | (p[2] << 8)) == hci::kWriteLoopbackMode) {
            entered = !p[3];
            refused = p[3];
        } else if (packet_[1] == 0x13u && length >= 1u) {
            for (uint32_t i = 0; i < p[0] && 5u + i * 4u <= length; ++i) {
                const uint8_t *entry = p + 1 + i * 4u;
                const uint32_t count = entry[2] | (entry[3] << 8);
                if (((entry[0] | (entry[1] << 8)) & 0xfff) == handle)
                    in_flight = count < in_flight ? in_flight - count : 0u;
            }
        }
    }

    void data(uint32_t length) noexcept {
        bool good = length == acl_size && 5u + length <= sizeof(packet_);
        for (uint32_t i = 0; good && i < length; ++i)
            good = packet_[5u + i] == pattern(returned, i);
        if (!good) ++wrong;
        ++returned;
        payload += length;
    }
};

} // namespace malum::bt
