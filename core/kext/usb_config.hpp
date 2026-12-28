#pragma once
/* Reads a USB configuration descriptor (USB 2.0 §9.6.3 to §9.6.6, HID 1.11 §6.2.1, USB 3.2 §9.6.7). The bytes come
 * from the device, so nothing in them is trusted. No kernel calls, so tests/usb_config_fuzz.cpp covers it on the host. */

#include <stdint.h>

#include "usb_protocol.hpp"

namespace malum::usb {

inline constexpr uint8_t kDescInterface = 0x04u;
inline constexpr uint8_t kDescEndpoint = 0x05u;
inline constexpr uint8_t kDescHid = 0x21u;
inline constexpr uint8_t kDescSsCompanion = 0x30u;

struct BulkEndpoint {
    uint8_t address = 0u; /* 0: there is none */
    uint8_t burst = 0u;
    uint16_t mps = 512u;
};

/* next() stops where the driver has something to do: at each interface, and at each endpoint of a HID interface that
 * has no report endpoint yet. The driver clears in_hid_if once it has taken one. The mass storage endpoints are
 * collected on the way; they are complete when next() returns End. */
struct ConfigWalk {
    enum class Item : uint8_t { End, Interface, HidEndpoint };

    const uint8_t *cfg;
    uint32_t got;
    uint32_t pos = 0u;

    /* The interface that `pos` is in. */
    uint8_t if_num = 0u, if_class = 0u, if_sub = 0u, if_proto = 0u;
    uint16_t report_len = 0u; /* of the HID report descriptor */
    bool in_hid_if = false;
    bool in_msc_if = false;

    /* After HidEndpoint. */
    uint8_t ep_addr = 0u, ep_attr = 0u, ep_ival = 0u;
    uint16_t ep_mps = 0u;

    BulkEndpoint msc_in, msc_out;
    uint8_t msc_proto = 0u, msc_if_num = 0u;

    ConfigWalk(const uint8_t *bytes, uint32_t count) noexcept : cfg(bytes), got(count) {}

    Item next() noexcept {
        while (pos + 2u <= got) {
            const uint8_t *d = cfg + pos;
            const uint8_t dlen = d[0];
            if (dlen < 2u || pos + dlen > got) break;
            pos += dlen;
            if (d[1] == kDescInterface && dlen >= 9u) {
                interface(d);
                return Item::Interface;
            }
            if (d[1] == kDescEndpoint && dlen >= 7u && (d[2] & 0x0Fu) == 0u) {
                /* Endpoint 0 has no descriptor (USB 2.0 §9.6.6). The driver would take the number for an endpoint of
                 * its own and write over the control endpoint's context, or the slot's. */
                last_bulk_ = nullptr;
            } else if (d[1] == kDescHid && in_hid_if && dlen >= 9u) {
                report_len = le16(d + 7);
            } else if (d[1] == kDescEndpoint && in_hid_if && dlen >= 7u) {
                ep_addr = d[2];
                ep_attr = d[3] & 0x3u;
                ep_mps = le16(d + 4) & 0x7FFu;
                ep_ival = d[6];
                return Item::HidEndpoint;
            } else if (d[1] == kDescEndpoint && in_msc_if && dlen >= 7u) {
                bulk_endpoint(d);
            } else if (d[1] == kDescSsCompanion && dlen >= 6u && in_msc_if && last_bulk_) {
                last_bulk_->burst = d[2] & 0x0Fu;
                last_bulk_ = nullptr;
            }
        }
        return Item::End;
    }

  private:
    BulkEndpoint *last_bulk_ = nullptr; /* the endpoint a SuperSpeed companion that follows belongs to */

    static uint16_t le16(const uint8_t *p) noexcept { return static_cast<uint16_t>(p[0] | (p[1] << 8)); }

    void interface(const uint8_t *d) noexcept {
        if_num = d[2];
        if_class = d[5];
        if_sub = d[6];
        if_proto = d[7];
        report_len = 64u;
        in_hid_if = if_class == kClassHid;
        in_msc_if = if_class == kClassMassStorage && if_sub == kMscSubScsi && if_proto == kMscProtoBbb &&
                    msc_in.address == 0u;
        if (in_msc_if) {
            msc_proto = if_proto;
            msc_if_num = if_num;
        }
    }

    void bulk_endpoint(const uint8_t *d) noexcept {
        last_bulk_ = nullptr;
        if ((d[3] & 0x3u) != 2u) return;
        const uint16_t mps = le16(d + 4) & 0x7FFu;
        last_bulk_ = (d[2] & 0x80u) != 0u ? &msc_in : &msc_out;
        last_bulk_->address = d[2];
        last_bulk_->mps = mps ? mps : 512u;
    }
};

} // namespace malum::usb
