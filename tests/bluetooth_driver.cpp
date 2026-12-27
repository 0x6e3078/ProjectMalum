/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission. */
/* Host unit tests for Phase 10 Bluetooth H4 framing, radio boot handoff, and serial constants. */

#include "bt_h4.hpp"
#include "radio_boot_data.hpp"
#include "serial_stream.hpp"

#include <array>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>

using namespace malum::bt;
using namespace malum::boot;
using namespace malum::serial;
using Bytes = std::vector<uint8_t>;

static const Bytes kQuery{1, 0x79, 0xfc, 0};
static const Bytes kResponse{4, 14, 10, 1, 0x79, 0xfc, 0, 0x6b, 9, 8, 7, 6, 5};
static const Bytes kMapped{4, 14, 10, 1, 0x79, 0xfc, 0, 0x5c, 9, 8, 7, 6, 5};

struct Link {
    H4Commands tx{};
    H4Receive rx{};
    ChipReports counts{};
    Bytes output;

    void send(const Bytes &packet) {
        for (auto b : packet) {
            if (tx.chipQuery(b)) ++counts.queries;
        }
    }
    void read(const Bytes &packet) {
        for (auto b : packet) {
            rx.receive(b, counts,
                       [&](const uint8_t *p, unsigned n) { output.insert(output.end(), p, p + n); });
        }
    }
};

static void test_h4_fragmented() {
    for (unsigned split = 0; split < kResponse.size(); ++split) {
        Link l;
        l.send({1, 0x79});
        assert(!l.counts.queries);
        l.send({0xfc, 0});
        l.read({kResponse.begin(), kResponse.begin() + split});
        assert(l.output.empty() && !l.counts.replies);
        l.read({kResponse.begin() + split, kResponse.end()});
        assert(l.counts.queries == 1 && l.counts.replies == 1);
        assert(l.output == kMapped && l.counts.chip == 0x6b && l.counts.length == 10);
        assert(!l.counts.substituted && !l.counts.status);
        l.output.clear();
        l.read({kResponse.begin(), kResponse.begin() + split});
        l.rx = {}; // serial port closed mid-event
        l.read(kResponse);
        assert(l.output == kMapped && l.counts.replies == 2);
    }
}

static void test_h4_payloads() {
    for (unsigned kind : {2u, 3u, 5u}) {
        unsigned max = kind == 2 ? 65535u : kind == 3 ? 255u : 16383u;
        for (unsigned n : {0u, 1u, 17u, 255u, max}) {
            Link l;
            Bytes packet{uint8_t(kind), 0x79, 0xfc, uint8_t(n)};
            if (kind != 3) packet.push_back(uint8_t(n >> 8));
            for (unsigned i = 0; i < n; ++i) {
                packet.push_back(i < kQuery.size() ? kQuery[i]
                                                   : kResponse[(i - kQuery.size()) % kResponse.size()]);
            }
            l.read(packet);
            l.send(packet);
            assert(l.output == packet && !l.counts.queries && !l.counts.replies);
            l.output.clear();
            l.send(kQuery);
            l.read(kResponse);
            assert(l.counts.queries == 1 && l.counts.replies == 1 && l.output == kMapped);
        }
    }
}

static void test_h4_events() {
    for (unsigned code : {14u, 15u, 255u}) {
        for (unsigned len = 0; len <= 255; ++len) {
            Link l;
            Bytes packet{4, uint8_t(code), uint8_t(len)};
            for (unsigned i = 0; i < len; ++i)
                packet.push_back(kResponse[i % kResponse.size()]);
            l.read(packet);
            assert(l.output == packet && !l.counts.replies);
            l.output.clear();
            l.read(kResponse);
            assert(l.output == kMapped && l.counts.replies == 1);
        }
    }
    Link l;
    l.send({1, 3, 12, 4, 1, 0x79, 0xfc, 0});
    assert(l.counts.queries == 0);
    l.send({1, 0x79});
    l.tx = {};
    l.send(kQuery);
    l.read({4, 14, 4, 1, 0x79, 0xfc, 1});
    assert(l.counts.queries == 1 && l.counts.replies == 1 && l.counts.substituted == 1);
    assert(l.counts.status == 1 && l.counts.length == 4 && !l.counts.chip);
    assert(l.output == Bytes({4, 14, 10, 1, 0x79, 0xfc, 0, 0x5c, 0, 0, 0, 0, 0}));
}

static void store_le32(uint8_t *p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v & 0xffu);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xffu);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xffu);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xffu);
}

static void test_radio_boot_data() {
    std::array<uint8_t, kBluetoothHcdDescriptorBytes> raw{};
    store_le32(raw.data() + 0, kBluetoothHcdPa);
    store_le32(raw.data() + 8, 63806u);
    store_le32(raw.data() + 16, 0x4e8b3271u);

    BluetoothHcdDescriptor desc{};
    assert(parse_bluetooth_hcd_descriptor(raw.data(), raw.size(), desc));
    assert(desc.pa == kBluetoothHcdPa);
    assert(desc.size == 63806u);
    assert(desc.crc32 == 0x4e8b3271u);

    // Reject wrong length, null pointer, bad PA, zero/oversized length, nonzero reserved.
    assert(!parse_bluetooth_hcd_descriptor(nullptr, raw.size(), desc));
    assert(!parse_bluetooth_hcd_descriptor(raw.data(), raw.size() - 1, desc));

    auto bad = raw;
    store_le32(bad.data() + 0, kBluetoothHcdPa + 4u);
    assert(!parse_bluetooth_hcd_descriptor(bad.data(), bad.size(), desc));

    bad = raw;
    store_le32(bad.data() + 4, 1u);
    assert(!parse_bluetooth_hcd_descriptor(bad.data(), bad.size(), desc));

    bad = raw;
    store_le32(bad.data() + 8, 0u);
    assert(!parse_bluetooth_hcd_descriptor(bad.data(), bad.size(), desc));

    bad = raw;
    store_le32(bad.data() + 8, kBluetoothHcdMaxBytes + 1u);
    assert(!parse_bluetooth_hcd_descriptor(bad.data(), bad.size(), desc));

    bad = raw;
    store_le32(bad.data() + 20, 1u);
    assert(!parse_bluetooth_hcd_descriptor(bad.data(), bad.size(), desc));

    // Standard IEEE 802.3 CRC32 vector ("123456789" -> 0xcbf43926), unaligned tail (9 bytes).
    const uint8_t vec[12] = {'1', '2', '3', '4', '5', '6', '7', '8', '9', 0xaa, 0xbb, 0xcc};
    auto word_reader = [&](uint32_t off) -> uint32_t {
        assert((off & 3u) == 0u);
        return load_le32(vec + off);
    };
    assert(firmware_crc32(word_reader, 9u) == 0xcbf43926u);

    // Unaligned copy_bytes across word boundaries.
    uint8_t out[7] = {};
    copy_bytes(word_reader, 1u, out, sizeof(out));
    assert(std::memcmp(out, "2345678", 7) == 0);
}

static void test_h4_idle() {
    // Ported from Pectin (github.com/Cosmo/pectin, 93394501) by Cosmo; MIT license.
    H4Commands tx{};
    assert(tx.idle());
    // Start a 4-byte HCI Reset command (0x01 0x03 0x0c 0x00)
    assert(!tx.completes(0x01u));
    assert(!tx.idle());
    assert(!tx.completes(0x03u));
    assert(!tx.idle());
    assert(!tx.completes(0x0cu));
    assert(!tx.idle());
    assert(tx.completes(0x00u));
    assert(tx.idle());

    // Simulate tx_discard_locked retaining only the tail of a half-sent packet
    H4Commands half{};
    assert(!half.completes(0x01u));
    assert(!half.completes(0x79u));
    assert(!half.idle());
    const uint8_t queued[] = {0xfcu, 0x00u, 0x01u, 0x03u, 0x0cu, 0x00u};
    H4Commands wire = half;
    uint32_t keep = 0u;
    while (keep < sizeof(queued) && !wire.idle()) {
        (void)wire.completes(queued[keep]);
        ++keep;
    }
    assert(keep == 2u); // finishes 0xfc79, drops the queued HCI Reset

    // H4Receive::idle() tracks packet boundaries across event bytes
    H4Receive rx{};
    ChipReports rep{};
    assert(rx.idle());
    const uint8_t ev[] = {0x04u, 0x0eu, 0x04u, 0x01u, 0x03u, 0x0cu, 0x00u};
    for (size_t i = 0; i < sizeof(ev); ++i) {
        rx.receive(ev[i], rep, [](const uint8_t *, uint32_t) {});
        assert(rx.idle() == (i + 1u == sizeof(ev)));
    }
}

static void test_serial_constants() {
    assert(kPdEEoq == 0u);
    assert(kPdEActive == (kPdDataByte | (1u << 2)));
    assert(kPdEDataRate == (kPdDataLong | (12u << 2)));
    assert(kPdEValidDataByte == (kPdDataByte | (21u << 2)));
    assert((kPdSAcquired & kPdSActive) == 0u);
    assert(kPdRs232SDtr == 0x2u && kPdRs232SRts == 0x4u && kPdRs232SCts == 0x20u);
}

int main(int argc, char **argv) {
    if (argc != 2) {
        std::fprintf(stderr, "usage: %s <case>\n", argv[0]);
        return 2;
    }
    const char *c = argv[1];
    if (std::strcmp(c, "h4_fragmented") == 0) {
        test_h4_fragmented();
    } else if (std::strcmp(c, "h4_payloads") == 0) {
        test_h4_payloads();
    } else if (std::strcmp(c, "h4_events") == 0) {
        test_h4_events();
    } else if (std::strcmp(c, "radio_boot_data") == 0) {
        test_radio_boot_data();
    } else if (std::strcmp(c, "h4_idle") == 0) {
        test_h4_idle();
    } else if (std::strcmp(c, "serial_constants") == 0) {
        test_serial_constants();
    } else {
        std::fprintf(stderr, "unknown case: %s\n", c);
        return 2;
    }
    return 0;
}
