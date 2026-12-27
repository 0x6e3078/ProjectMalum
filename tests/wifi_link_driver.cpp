/* Runs the real cyw43455_link.cpp against a small simulated firmware: scans, joins, queries and sending. */
#include "cyw43455_link.hpp"
#include "wifi_io80211_26b131.hpp"
#include "wifi_native_sae_join.hpp"
#include "wifi_native_wcl_join.hpp"
#include "wifi_native_wpa2.hpp"
#include "wifi_tx_rings.hpp"
#include "wifi_native_wcl_scan.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <string>
#include <vector>

using namespace malum::wifi_native;
using namespace malum::wifi_native::native;

#define CHECK(condition)                                                                                     \
    do {                                                                                                     \
        if (!(condition)) {                                                                                  \
            std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition);                             \
            std::abort();                                                                                    \
        }                                                                                                    \
    } while (false)

namespace {

using Bytes = std::vector<uint8_t>;
constexpr uint8_t kAp[6]{2, 0x7a, 0xa4, 0x93, 0xcd, 0xe0};
constexpr uint8_t kRsn[]{48,   20,   1, 0, 0, 0x0f, 0xac, 4,    1, 0, 0,
                         0x0f, 0xac, 4, 1, 0, 0,    0x0f, 0xac, 2, 0, 0};

constexpr uint8_t kRsnMixed[]{48, 24, 1, 0, 0,    0x0f, 0xac, 4, 1,    0,    0, 0x0f, 0xac,
                              4,  2,  0, 0, 0x0f, 0xac, 2,    0, 0x0f, 0xac, 8, 0x80, 0};
constexpr uint8_t kRsnSae[]{48,   20,   1, 0, 0, 0x0f, 0xac, 4,    1, 0,    0,
                            0x0f, 0xac, 4, 1, 0, 0,    0x0f, 0xac, 8, 0xc0, 0};
constexpr uint8_t kRsnxe[]{244, 1, 0x20};

uint64_t clock_ns = 1000000000;

struct Escan {
    uint16_t action, token;
    bool active;
    std::vector<uint16_t> channels;
    std::string ssid;
};

struct Firmware {
    struct Due {
        uint64_t at;
        Bytes frame;
    };
    std::deque<Due> queue;
    Bytes current;
    size_t taken = 0;
    uint8_t host_sequence = 0;
    uint64_t reply_delay_ns = 50000;
    std::vector<Escan> escans;
    std::vector<std::string> set;
    unsigned data_frames = 0, writes = 0, last_write = 0;
    // The one access point in range.
    uint16_t channel = 0xd024;
    bool hidden = false;
    Bytes counters; // The answer to "counters". Empty: refused.
    Bytes ies{kRsn, kRsn + sizeof(kRsn)};
    uint8_t ap[6]{kAp[0], kAp[1], kAp[2], kAp[3], kAp[4], kAp[5]}; // Its address.
    Bytes asked_ies;           // What the last association request held. Empty: the WPA3 ones.
    uint32_t answered_ies = 0; // How long the access point's answer to it was.
    std::map<std::string, uint32_t> values;
    uint32_t tries[2]{7, 6}; // The firmware's retry limits, short and long.
    // WPA3: the other end of the exchange, and what goes wrong.
    SaeExchange sae;
    bool asks = true, bare_frames = false;
    unsigned lose = 0, commits = 0;
    Bytes sta_method, verdict;
    // How the next joins end, and how long each takes. Without an entry the firmware says nothing.
    std::deque<std::pair<uint32_t, unsigned>> outcomes;
    unsigned joins = 0;
    uint8_t last_priority = 0;
    Bytes join_request;

    bool ready() const { return taken < current.size() || (!queue.empty() && queue.front().at <= clock_ns); }

    void send(unsigned channel_id, const Bytes &body, uint64_t delay) {
        Bytes f(12 + body.size());
        store_le16(f.data(), static_cast<uint16_t>(f.size()));
        store_le16(f.data() + 2, static_cast<uint16_t>(~f.size()));
        f[5] = static_cast<uint8_t>(channel_id);
        f[7] = 12;
        f[9] = static_cast<uint8_t>(host_sequence + 20);
        std::memcpy(f.data() + 12, body.data(), body.size());
        const Due due{clock_ns + delay, f};
        auto at = queue.end();
        while (at != queue.begin() && (at - 1)->at > due.at)
            --at;
        queue.insert(at, due);
    }

    void event(uint32_t type, uint32_t status, const Bytes &payload, uint64_t delay) {
        Bytes b(4 + 14 + 10 + 48 + payload.size());
        b[0] = 0x20;
        uint8_t *p = b.data() + 4;
        const auto be32 = [](uint8_t *q, uint32_t v) {
            for (int i = 0; i < 4; ++i)
                q[i] = static_cast<uint8_t>(v >> (24 - 8 * i));
        };
        p[12] = 0x88, p[13] = 0x6c, p[14] = 0x80, p[15] = 0x01, p[20] = 0x10, p[21] = 0x18, p[23] = 1;
        uint8_t *m = p + 24;
        be32(m + 4, type);
        be32(m + 8, status);
        be32(m + 20, static_cast<uint32_t>(payload.size()));
        std::memcpy(m + 24, ap, 6);
        if (!payload.empty()) std::memcpy(m + 48, payload.data(), payload.size());
        send(kSdpcmEventChannel, b, delay);
    }

    Bytes bss_info(bool named) {
        const auto bss_size = static_cast<unsigned>(128 + ies.size());
        Bytes info(bss_size);
        uint8_t *b = info.data();
        store_le32(b, 109);
        store_le32(b + 4, bss_size);
        std::memcpy(b + 8, ap, 6);
        if (named) {
            b[18] = 3;
            std::memcpy(b + 19, "Pi5", 3);
        }
        store_le16(b + 72, channel);
        store_le16(b + 78, static_cast<uint16_t>(-50));
        b[88] = static_cast<uint8_t>(channel);
        store_le16(b + 116, 128);
        store_le32(b + 120, static_cast<uint32_t>(ies.size()));
        std::memcpy(b + 128, ies.data(), ies.size());
        return info;
    }

    void beacon(uint16_t token, bool named, uint64_t delay) {
        const Bytes info = bss_info(named);
        Bytes e(12);
        store_le32(e.data(), static_cast<uint32_t>(12 + info.size()));
        store_le16(e.data() + 8, token);
        store_le16(e.data() + 10, 1);
        e.insert(e.end(), info.begin(), info.end());
        event(kEscanEvent, kEventPartial, e, delay);
    }

    void authentication(ByteView body) {
        Bytes payload(16);
        if (!bare_frames) {
            payload.resize(16 + 24);
            payload[16] = 0xb0;
        }
        payload.insert(payload.end(), body.bytes, body.bytes + body.count);
        event(kExtAuthFrame, kEventSuccess, payload, 3000000);
    }

    void station_frame(const uint8_t *p) {
        const Bytes body(p + 32, p + 32 + load_le16(p + 8));
        CHECK(!std::memcmp(p + 14, kAp, 6) && !std::memcmp(p + 20, kAp, 6) && load_le16(p + 12) == 36);
        if (lose) {
            --lose;
            return;
        }
        if (body[2] == 1) {
            ++commits;
            sta_method = {body[4]};
            const Bytes own(sae.frame().bytes, sae.frame().bytes + sae.frame().count);
            if (sae.input({body.data(), body.size()}) == SaeExchange::Step::Send)
                authentication({own.data(), own.size()});
        } else {
            const Bytes own(sae.frame().bytes, sae.frame().bytes + sae.frame().count);
            if (sae.input({body.data(), body.size()}) == SaeExchange::Step::Accepted)
                authentication({own.data(), own.size()});
        }
    }

    void ask_for_sae() {
        Bytes request(60);
        std::memcpy(request.data() + 2, kAp, 6);
        store_le32(request.data() + 8, 3);
        std::memcpy(request.data() + 12, "Pi5", 3);
        event(kExtAuthRequest, kEventSuccess, request, 1000000);
    }

    void escan(const uint8_t *r) {
        Escan s{load_le16(r + 4), load_le16(r + 6), r[51] == 0, {}, {}};
        const unsigned count = load_le16(r + 68), names = load_le16(r + 70);
        for (unsigned i = 0; i < count; ++i)
            s.channels.push_back(load_le16(r + 72 + 2 * i));
        if (names) {
            const uint8_t *n = r + 72 + ((2 * count + 3) & ~3u);
            s.ssid.assign(reinterpret_cast<const char *>(n + 4), load_le32(n));
        }
        escans.push_back(s);
        if (s.action != 1) return;
        const unsigned visits = count ? count : 36;
        uint64_t at = 0;
        for (unsigned i = 0; i < visits; ++i) {
            at += (s.active ? 40 : 110) * 1000000ull;
            const bool here = count ? s.channels[i] == channel : i == 9;
            if (here) beacon(s.token, !hidden || (s.active && s.ssid == "Pi5"), at - 1000000);
        }
        event(kEscanEvent, kEventSuccess, {}, at);
    }

    void receive(const uint8_t *f, unsigned size) {
        ++writes;
        last_write = size;
        last_priority = f[13];
        host_sequence = f[4] + 1;
        if ((f[5] & 15) == kSdpcmDataChannel) {
            if (size > 30 && f[28] == 0x88 && f[29] == 0x8e) set.emplace_back("EAPOL");
            // Transmit credit comes back in the header of whatever the chip sends next.
            if (++data_frames % 8 == 0) {
                Bytes incoming(4 + 60);
                incoming[0] = 0x20;
                send(kSdpcmDataChannel, incoming, 500000);
            }
            return;
        }
        const uint8_t *c = f + 12;
        const uint32_t command = load_le32(c), flags = load_le32(c + 8);
        Bytes reply(16 + 64);
        std::memcpy(reply.data(), c, 4);
        store_le32(reply.data() + 8, flags & 0xffff0000u);
        const char *name = reinterpret_cast<const char *>(c + 16);
        if (command == kSetIovar) {
            set.emplace_back(name);
            const uint8_t *value = c + 16 + set.back().size() + 1;
            values[set.back()] = load_le32(value);
            if (set.back() == "escan") escan(value);
            if (set.back() == "join" && values["auth"] == 3 && asks) ask_for_sae();
            if (set.back() == "join") {
                ++joins;
                join_request.assign(value, value + 70);
                if (!outcomes.empty()) {
                    const auto [status, ms] = outcomes.front();
                    outcomes.pop_front();
                    if (status == 1) event(kAuthEvent, 5, {}, ms * 1000000ull - 1000);
                    event(kSetSsidEvent, status, {}, ms * 1000000ull);
                }
            }
            if (set.back() == "mgmt_frame") station_frame(value);
            if (set.back() == "auth_status") verdict.assign(value, value + 60);
        } else if (command == 23) {
            std::memcpy(reply.data() + 16, ap, 6);
        } else if (command == 136) {
            const Bytes info = bss_info(true);
            reply.resize(20);
            store_le32(reply.data() + 16, static_cast<uint32_t>(4 + info.size()));
            reply.insert(reply.end(), info.begin(), info.end());
        } else if (command == 32 || command == 34) {
            tries[command == 34] = load_le32(c + 16);
        } else if (command == 31 || command == 33) {
            store_le32(reply.data() + 16, tries[command == 33]);
        } else if (command == kGetIovar && !std::strcmp(name, "extsae_pwe")) {
            store_le32(reply.data() + 16, values["extsae_pwe"]);
        } else if (command == kGetIovar && !std::strcmp(name, "assoc_info") && !asked_ies.empty()) {
            store_le32(reply.data() + 16, static_cast<uint32_t>(asked_ies.size()));
            store_le32(reply.data() + 20, answered_ies);
        } else if (command == kGetIovar && !std::strcmp(name, "assoc_req_ies") && !asked_ies.empty()) {
            std::memcpy(reply.data() + 16, asked_ies.data(), asked_ies.size());
        } else if (command == kGetIovar && !std::strcmp(name, "assoc_info")) {
            store_le32(reply.data() + 16, sizeof(kRsnSae) + sizeof(kRsnxe));
        } else if (command == kGetIovar && !std::strcmp(name, "assoc_req_ies")) {
            std::memcpy(reply.data() + 16, kRsnSae, sizeof(kRsnSae));
            std::memcpy(reply.data() + 16 + sizeof(kRsnSae), kRsnxe, sizeof(kRsnxe));
        } else if (command == kGetIovar && !std::strcmp(name, "scan_ver")) {
            store_le32(reply.data() + 8, (flags & 0xffff0000u) | 1u);
            store_le32(reply.data() + 12, static_cast<uint32_t>(-23));
        } else if (command == kGetIovar && !std::strcmp(name, "counters")) {
            if (counters.empty()) {
                store_le32(reply.data() + 8, (flags & 0xffff0000u) | 1u);
                store_le32(reply.data() + 12, static_cast<uint32_t>(-23));
            } else {
                reply.resize(16);
                reply.insert(reply.end(), counters.begin(), counters.end());
            }
        } else if (command == kGetIovar && !std::strcmp(name, "nrate")) {
            store_le32(reply.data() + 16, 0x02030018u);
        }
        send(kSdpcmControlChannel, reply, reply_delay_ns);
    }
} chip;

struct Traffic {
    ControlLink *radio;
    unsigned passes = 0, sent = 0, stop_after = 0;
};

bool traffic(void *context) {
    auto &t = *static_cast<Traffic *>(context);
    uint8_t frame[1514]{};
    if (t.radio->send_data({frame, sizeof(frame)}) == ControlLink::Tx::Sent) ++t.sent;
    clock_ns += 1000000;
    return !t.stop_after || ++t.passes < t.stop_after;
}

} // namespace

extern "C" {
void kpi_clock_get_uptime(uint64_t *out) {
    *out = clock_ns += 1000;
}
void kpi_absolutetime_to_nanoseconds(uint64_t in, uint64_t *out) {
    *out = in;
}
void kpi_nanoseconds_to_absolutetime(uint64_t in, uint64_t *out) {
    *out = in;
}
void kpi_IOSleep(unsigned ms) {
    clock_ns += ms * 1000000ull;
}
void *kpi_IOMallocData(size_t n) {
    return std::calloc(1, n);
}
void kpi_IOFreeData(void *p, size_t) {
    std::free(p);
}
void malum_darwin_iolog_tramp(const char *, const uint64_t *, size_t) {}
}

namespace malum::wifi_native {
unsigned g_read32_calls = 0;
bool g_sim_halt = false;
bool Backplane::read32(uint32_t address, uint32_t &value) noexcept {
    ++g_read32_calls;
    clock_ns += 20000;
    static bool started = false;
    value = 0;
    if (g_sim_halt) {
        if ((address & 0xff) == 0x20) value = 1u << 7;
        if ((address & 0xff) == 0x4c) value = 0x10u;
        return true;
    }
    if ((address & 0xff) == 0x20) value = !started ? 1u << 7 : chip.ready() ? 1u << 6 : 0;
    if ((address & 0xff) == 0x4c) value = 0x00040008, started = true;
    return true;
}
bool Backplane::write32(uint32_t, uint32_t) noexcept {
    return true;
}
bool Backplane::fifo(sdio::Direction direction, uint8_t *data, uint32_t size) noexcept {
    clock_ns += 40000;
    if (direction == sdio::Direction::Write) {
        chip.receive(data, size);
        return true;
    }
    if (chip.taken >= chip.current.size()) {
        chip.current.clear();
        chip.taken = 0;
        if (chip.queue.empty() || chip.queue.front().at > clock_ns) {
            std::memset(data, 0, size);
            return true;
        }
        chip.current = chip.queue.front().frame;
        chip.queue.pop_front();
    }
    for (uint32_t i = 0; i < size; ++i, ++chip.taken)
        data[i] = chip.taken < chip.current.size() ? chip.current[chip.taken] : 0;
    return true;
}
unsigned g_dat1_starts = 0, g_dat1_rearms = 0, g_deadline_renewals = 0;
namespace sdio {
bool Dat1Interrupt::start() noexcept {
    ++g_dat1_starts;
    return true;
}
bool Dat1Interrupt::wait(uint64_t) noexcept {
    clock_ns += 2000000;
    ++count_;
    return true;
}
bool Dat1Interrupt::rearm_after_drain(unsigned) noexcept {
    ++g_dat1_rearms;
    return true;
}
void Bcm2712Host::begin_firmware_probe() noexcept {
    ++g_deadline_renewals;
}
Dat1Interrupt::~Dat1Interrupt() {}
void Bcm2712Host::shutdown() noexcept {}
} // namespace sdio
} // namespace malum::wifi_native

namespace {

FirmwareScanChannels us_channels() {
    FirmwareScanChannels c{};
    for (unsigned n = 1; n <= 11; ++n)
        c.entries[c.count++] = {static_cast<uint16_t>(0x1000 | n), uint16_t(kChannel2Ghz | kChannelActive)};
    for (unsigned n : {36, 40, 44, 48, 149, 153, 157, 161, 165})
        c.entries[c.count++] = {static_cast<uint16_t>(0xd000 | n), uint16_t(kChannel5Ghz | kChannelActive)};
    for (unsigned n = 52; n <= 64; n += 4)
        c.entries[c.count++] = {static_cast<uint16_t>(0xd000 | n), uint16_t(kChannel5Ghz | kChannelDfs)};
    return c;
}

// macOS's join request for "Pi5" with one candidate.
void join_wire(uint8_t (&wire)[kWclAssociateBytes], uint16_t chanspec) {
    std::memset(wire, 0, sizeof(wire));
    store_le32(wire + 0x14, 8);
    store_le32(wire + 0x1c, 3);
    std::memcpy(wire + 0x20, "Pi5", 3);
    store_le16(wire + 0xd4, sizeof(kRsn));
    std::memcpy(wire + 0xd6, kRsn, sizeof(kRsn));
    store_le32(wire + 0x214, 1);
    std::memcpy(wire + 0x21c, kAp, 6);
    store_le16(wire + 0x228, chanspec);
}

bool join(ControlLink &radio, uint16_t candidate) {
    uint8_t wire[kWclAssociateBytes];
    join_wire(wire, candidate);
    static const auto allowed = us_channels();
    StationBss selected{};
    chip.escans.clear();
    chip.set.clear();
    const bool ok = begin_wcl_native_join(radio, {wire, sizeof(wire)}, nullptr, 0, false, selected, nullptr,
                                          nullptr, &allowed);
    CHECK(!ok || selected.chanspec == chip.channel);
    return ok;
}

void test_joins(ControlLink &radio) {
    // Known channel: one short scan of that channel, by name.
    uint64_t start = clock_ns;
    CHECK(join(radio, 0xe02a) && chip.escans.size() == 1); // 80 MHz around channel 36
    CHECK(chip.escans[0].active && chip.escans[0].channels == std::vector<uint16_t>{0xd024});
    CHECK(chip.escans[0].ssid == "Pi5" && chip.set.back() == "join" && clock_ns - start < 200000000);

    // A hidden network answers only when asked by name.
    chip.hidden = true;
    CHECK(join(radio, 0xe02a) && chip.escans.size() == 1);
    // The network moved: listen everywhere matches the hidden beacon by candidate BSSID (Pectin 7b9528af),
    // without needing to broadcast extra active probe requests for the hidden SSID.
    CHECK(join(radio, 0x1006) && chip.escans.size() == 2);
    CHECK(!chip.escans[1].active && chip.escans[1].channels.empty());
    chip.hidden = false;
    CHECK(join(radio, 0x1006) && chip.escans.size() == 2);

    // Radar channels are never probed.
    chip.channel = 0xd034;
    CHECK(join(radio, 0xd034) && chip.escans.size() == 1 && !chip.escans[0].active);
    CHECK(chip.escans[0].channels == std::vector<uint16_t>{0xd034} && chip.escans[0].ssid.empty());
    chip.channel = 0xd024;

    // Nobody there.
    chip.channel = 0;
    CHECK(!join(radio, 0xe02a) && chip.set.back() == "escan");
    chip.channel = 0xd024;
}

void connect_open(ControlLink &radio) {
    StationBss bss{};
    constexpr uint8_t ssid[]{'P', 'i', '5'};
    CHECK(radio.join_native({ssid, 3}, {}, kAnyBssid, bss, false, true, nullptr, 0, false));
    chip.event(kSetSsidEvent, kEventSuccess, {}, 0);
    CHECK(radio.service() && radio.station() == ControlLink::Station::Connected);
}

void test_scan_keeps_sending(ControlLink &radio, LinkCounters &counters) {
    Traffic state{&radio};
    radio.set_during_scan(traffic, &state);
    ControlLink::ScanCompletion done{};
    unsigned reports = 0;
    const auto report = [](void *context, const ScanBss &) { ++*static_cast<unsigned *>(context); };
    CHECK(radio.scan(nullptr, report, &reports, &done, nullptr) && done.received && !done.firmware_status);
    CHECK(reports == 1 && state.sent > 1000 && counters.longest_scan_ms > 3000);

    // macOS wants something else: the scan ends within a few passes, and the firmware is told.
    state = {&radio, 0, 0, 5};
    chip.escans.clear();
    const uint64_t start = clock_ns;
    CHECK(!radio.scan(nullptr, report, &reports, &done, nullptr));
    CHECK(done.received && done.firmware_status == kEventAborted && clock_ns - start < 50000000);
    CHECK(chip.escans.size() == 2 && chip.escans[1].action == 3 && counters.scans_stopped == 1);

    // Results of the stopped scan that arrive during the next one are not mistaken for its own.
    state = {&radio};
    reports = 0;
    CHECK(radio.scan(nullptr, report, &reports, &done, nullptr) && reports == 1);
    radio.set_during_scan(nullptr, nullptr);
}

void test_late_reply(ControlLink &radio, LinkCounters &counters) {
    uint32_t word = 0;
    CHECK(radio.read_rate_word(word) && word == 0x02030018u);
    chip.reply_delay_ns = 400000000;
    CHECK(!radio.read_rate_word(word));
    chip.reply_delay_ns = 150000000; // The old answer arrives while the next question waits for its own.
    CHECK(radio.read_rate_word(word) && counters.stale_replies == 1);
}

void test_send_size(ControlLink &radio) {
    uint8_t frame[1514]{};
    radio.set_fast(0);
    CHECK(radio.send_data({frame, 1514}) == ControlLink::Tx::Sent && chip.last_write == 1532);
    radio.set_fast(kFastBusy);
    CHECK(radio.send_data({frame, 1514}) == ControlLink::Tx::Sent && chip.last_write == 1536);
    CHECK(radio.send_data({frame, 60}) == ControlLink::Tx::Sent && chip.last_write == 76);
    // Priorities only with the option, and each waits for its own flow-control bit.
    frame[12] = 8, frame[15] = 46 << 2;
    CHECK(radio.send_data({frame, 60}) == ControlLink::Tx::Sent && !chip.last_priority);
    radio.set_fast(kFastPriority);
    CHECK(radio.send_data({frame, 60}) == ControlLink::Tx::Sent && chip.last_priority == 6);
    radio.set_fast(kFastDefault);
    const auto priority = [&](unsigned dscp, bool v6) {
        frame[12] = v6 ? 0x86 : 8, frame[13] = v6 ? 0xdd : 0;
        frame[14] = static_cast<uint8_t>(v6 ? 0x60 | dscp >> 2 : 0x45);
        frame[15] = static_cast<uint8_t>(v6 ? dscp << 6 : dscp << 2);
        return frame_priority({frame, 60});
    };
    for (const bool v6 : {false, true})
        CHECK(priority(0, v6) == 0 && priority(8, v6) == 1 && priority(18, v6) == 0 &&
              priority(34, v6) == 5 && priority(46, v6) == 6 && priority(48, v6) == 6);
    CHECK(priority_flow_bit(0) == 2 && priority_flow_bit(1) == 1 && priority_flow_bit(6) == 6);
}

// An upload that fills its ring leaves room for the others, and they do not wait behind it.
void test_tx_rings() {
    int packets[300]{};
    TxRings<int, 4, 128> rings;
    unsigned taken = 0;
    while (rings.push(1, &packets[taken]))
        ++taken;
    CHECK(taken == 128 && !rings.push(4, packets) && rings.push(3, &packets[200]) &&
          rings.push(3, &packets[201]));
    CHECK(rings.count() == 130 && rings.front() == &packets[0] && rings.front() == &packets[0]);
    rings.pop();
    CHECK(rings.front() == &packets[200]);
    rings.pop();
    CHECK(rings.front() == &packets[1] && rings.push(1, &packets[128]));
    rings.pop();
    CHECK(rings.front() == &packets[201]);
    rings.pop();
    for (unsigned i = 2; i <= 128; ++i, rings.pop())
        CHECK(rings.front() == &packets[i]);
    CHECK(!rings.count() && !rings.front());
    rings.pop();
    CHECK(!rings.count());
}

// How 26B131 judges a joined network: it looks every five seconds, and leaves once neither a beacon nor a
// working frame has been reported for 60 seconds.
struct MissedBeaconWatch {
    uint64_t beacon_us, frame_us;

    void report(uint64_t now, const uint8_t (&m)[native::kLinkQualityBytes]) {
        if (!m[560] || !m[561]) return;
        if (m[128] && load_le32(m + 120)) beacon_us = now;
        if (load_le32(m + 108) > load_le32(m + 100) || load_le32(m + 116)) frame_us = now;
    }
    bool leaves(uint64_t now) const { return now - beacon_us > 60000000 && now - frame_us > 60000000; }
};

struct LinkRun {
    ControlLink &radio;
    LinkReporter reporter{};
    uint32_t beacons = 0xffffff00u, tx = 7, tx_fail = 0; // Wraps on the way.
    uint64_t rx = 0;
    unsigned beacons_per_step = 49, rx_per_step = 0, tx_per_step = 0, tx_fail_per_step = 0;
    LinkChange last{};

    // Seconds until macOS leaves, or 0 if it stays for all of `seconds`.
    unsigned run(unsigned seconds) {
        uint64_t now = 1000000000;
        const uint64_t start = now;
        MissedBeaconWatch watch{now, now};
        for (; now - start <= seconds * 1000000ull; now += 5000000) {
            if (!chip.counters.empty()) {
                store_le32(chip.counters.data() + 4, tx);
                store_le32(chip.counters.data() + 344, beacons);
                store_le32(chip.counters.data() + 432, tx_fail);
            }
            CHECK(reporter.due(now));
            FirmwareTotals totals{};
            const bool got = reporter.asks() && radio.read_totals(totals);
            if (reporter.update(now, got ? &totals : nullptr, rx, last)) {
                uint8_t message[native::kLinkQualityBytes];
                native::write_link_quality(message, last, -50, -90, 433);
                watch.report(now, message);
            }
            CHECK(!reporter.due(now + 4999999));
            if (watch.leaves(now)) return static_cast<unsigned>((now - start) / 1000000);
            beacons += beacons_per_step;
            rx += rx_per_step;
            tx += tx_per_step;
            tx_fail += tx_fail_per_step;
        }
        return 0;
    }
};

void test_link_reports(ControlLink &radio) {
    chip.counters.assign(976, 0);
    store_le16(chip.counters.data(), 11);
    store_le16(chip.counters.data() + 2, 976);

    // An idle link stays up on beacons alone, across a wrap of the counter.
    LinkRun idle{radio};
    CHECK(idle.run(600) == 0 && idle.last.firmware_known && idle.last.firmware.beacons == 49);
    // The access point disappears: nothing arrives and every frame sent fails.
    LinkRun gone{radio};
    gone.beacons_per_step = 0;
    gone.tx_per_step = gone.tx_fail_per_step = 20;
    CHECK(gone.run(600) == 65 && gone.last.firmware_known && !gone.last.firmware.beacons);
    // Starting values belong to one connection.
    idle.reporter.stop();
    idle.beacons = 5;
    CHECK(idle.run(5) == 0 && idle.last.firmware.beacons == 49);

    // A block of another version, and a refused query: received frames still count, silence does not.
    for (const bool refused : {false, true}) {
        if (refused)
            chip.counters.clear();
        else
            store_le16(chip.counters.data(), 30);
        LinkRun busy{radio}, silent{radio};
        busy.rx_per_step = 1;
        CHECK(busy.run(600) == 0 && !busy.reporter.asks() && !busy.last.firmware_known && busy.last.rx == 1);
        CHECK(silent.run(600) == 65);
        silent.reporter.stop();
        CHECK(silent.reporter.asks());
    }

    // A field that rises faster than beacons can is something else.
    chip.counters.assign(976, 0);
    store_le16(chip.counters.data(), 11);
    store_le16(chip.counters.data() + 2, 976);
    LinkRun wrong{radio};
    wrong.beacons_per_step = 5000;
    CHECK(wrong.run(600) == 65 && !wrong.reporter.asks());
    // Too short to hold every field.
    FirmwareTotals totals{};
    chip.counters.resize(435);
    CHECK(!radio.read_totals(totals));

    uint8_t m[native::kLinkQualityBytes];
    native::write_link_quality(m, {3, {40, 2, 5, 49}, true}, -50, -90, 433);
    CHECK(m[0] == 1 && load_le32(m + 4) == static_cast<uint32_t>(-50));
    CHECK(m[11] == 1 && load_le16(m + 12) == 40 && m[14] == 1 && load_le16(m + 16) == 0xffa6);
    CHECK(load_le32(m + 100) == 2 && load_le32(m + 104) == 5 && load_le32(m + 108) == 40);
    CHECK(load_le32(m + 116) == 3 && load_le32(m + 120) == 49 && m[128] == 1);
    CHECK(load_le32(m + 144) == 433000 && m[560] == 1 && m[561] == 1);
    CHECK(!m[18] && !m[164] && !m[400] && !m[420] && !m[424]); // Not measured here.
    native::write_link_quality(m, {}, 0, 0, 0);
    CHECK(!m[0] && !m[11] && !m[14] && !m[128] && !load_le32(m + 116));

    uint8_t leave[28]{};
    leave[12] = 2;
    CHECK(!native::read_leave_request(leave).involuntary);
    leave[17] = 1;
    CHECK(native::read_leave_request(leave).involuntary &&
          native::read_leave_request(leave).change_reason == 2);
}

void some_random(void *out, uint32_t bytes) {
    static uint32_t state = 1;
    for (uint32_t i = 0; i < bytes; ++i) {
        state = state * 1664525u + 1013904223u;
        static_cast<uint8_t *>(out)[i] = static_cast<uint8_t>(state >> 24);
    }
}

constexpr uint8_t kOwn[6]{2, 1, 2, 3, 4, 5}, kSsid[]{'P', 'i', '5'}, kPmk[32]{1, 2, 3};

ByteView text(const char *s) {
    return {reinterpret_cast<const uint8_t *>(s), std::strlen(s)};
}

uint64_t exchange_ns = 0; // How long the last exchange took, without the search before it.

// One WPA3 join the way the worker does it. The network's password is "swordfish".
ControlLink::Station settle(ControlLink &radio, std::deque<std::pair<uint32_t, unsigned>> outcomes) {
    chip.outcomes = std::move(outcomes);
    chip.joins = 0;
    CHECK(join(radio, 0xe02a) && chip.escans.size() == 1);
    for (unsigned n = 0; n < 20000 && radio.station() == ControlLink::Station::Joining; ++n) {
        CHECK(radio.service());
        clock_ns += 1000000;
    }
    CHECK(chip.escans.size() == 1); // Trying again never costs another scan.
    return radio.station();
}

void test_join_retries(ControlLink &radio, LinkCounters &counters) {
    using Station = ControlLink::Station;
    counters.join_tries = 0;
    CHECK(settle(radio, {{0, 200}}) == Station::Associated && chip.joins == 1);
    // One channel, long enough for a beacon.
    CHECK(load_le32(&chip.join_request[44]) > 103 && load_le32(&chip.join_request[64]) == 1);
    // As on the Pi: not found, then no association, then fine.
    const Bytes first = chip.join_request;
    CHECK(settle(radio, {{3, 100}, {1, 5300}, {0, 200}}) == Station::Associated && chip.joins == 3);
    CHECK(chip.join_request == first && counters.join_tries == 4);
    // Three tries at most, and none once macOS has waited long enough.
    CHECK(settle(radio, {{3, 100}, {3, 100}, {3, 100}, {0, 100}}) == Station::Failed && chip.joins == 3);
    CHECK(radio.last_disconnect_reason() == 1);
    CHECK(settle(radio, {{1, 5300}, {1, 5300}, {0, 100}}) == Station::Failed && chip.joins == 2);
    // Stopped on purpose, by the firmware or by macOS: no second try.
    CHECK(settle(radio, {{4, 100}, {0, 100}}) == Station::Failed && chip.joins == 1);
    chip.outcomes = {{3, 1}, {0, 1}};
    chip.joins = 0;
    CHECK(join(radio, 0xe02a) && radio.disconnect());
    for (unsigned n = 0; n < 50; ++n)
        CHECK(radio.service());
    CHECK(radio.station() == Station::Idle && chip.joins == 1);
    chip.outcomes.clear();
}

SaeJoin::Result wpa3_join(ControlLink &radio, SaeJoin &sae, const char *password, bool hash) {
    CHECK(chip.sae.start(text("swordfish"), {kSsid, 3}, kAp, kOwn, hash, some_random));
    chip.commits = 0;
    chip.verdict.clear();
    StationBss bss{};
    sae.reset();
    CHECK(radio.join_native({kSsid, 3}, {}, kAnyBssid, bss, true, false, text(password).bytes, 9, false));
    CHECK(radio.sae() && chip.values["auth"] == 3 && chip.values["mfp"] == 2 &&
          chip.values["wpa_auth"] == 0x40000);
    CHECK(sae.arm(text(password), {kSsid, 3}, kOwn, clock_ns / 1000));
    const uint64_t start = clock_ns;
    for (;;) {
        CHECK(radio.service());
        const auto result = sae.service(radio, bss, some_random, clock_ns / 1000);
        exchange_ns = clock_ns - start;
        if (result != SaeJoin::Result::Idle) return result;
        clock_ns += 1000000;
    }
}

void test_wpa3(ControlLink &radio, SaeJoin &sae) {
    using Result = SaeJoin::Result;
    chip.ies.assign(kRsnSae, kRsnSae + sizeof(kRsnSae));
    chip.ies.insert(chip.ies.end(), kRsnxe, kRsnxe + sizeof(kRsnxe));
    const auto accepted = [&] {
        CHECK(chip.verdict.at(0) == 4 && !std::memcmp(&chip.verdict[2], kAp, 6));
        CHECK(!std::memcmp(&chip.verdict[44], chip.sae.pmkid(), 16) &&
              !std::memcmp(sae.pmk(), chip.sae.pmk(), 32));
    };

    // The firmware does not announce hash-to-element, so the older method is used although the network knows both.
    CHECK(wpa3_join(radio, sae, "swordfish", false) == Result::Accepted && chip.sta_method[0] == 0);
    accepted();
    chip.event(kSetSsidEvent, kEventSuccess, {}, 0);
    CHECK(radio.service() && radio.station() == ControlLink::Station::Associated);
    uint8_t rsn[kRsnIeMax], rsnxe[kRsnxeMax];
    unsigned rsnxe_bytes = 0;
    CHECK(radio.association_rsn(rsn, rsnxe, rsnxe_bytes) == sizeof(kRsnSae) && rsnxe_bytes == sizeof(kRsnxe));
    // Not connected before every key is in, the one for management frames included.
    const uint8_t key[16]{1}, counter[6]{};
    CHECK(radio.set_ccmp_key(true, 0, key, nullptr) && radio.set_ccmp_key(false, 1, key, counter));
    CHECK(!radio.authorize() && radio.set_ccmp_key(false, 4, key, counter) && radio.authorize());

    chip.values["extsae_pwe"] = 1;
    chip.bare_frames = true;
    CHECK(wpa3_join(radio, sae, "swordfish", true) == Result::Accepted && chip.sta_method[0] == 126);
    accepted();
    // The password was accepted but the association was not: the other method next, and back after that.
    sae.association_refused();
    CHECK(wpa3_join(radio, sae, "swordfish", false) == Result::Accepted && chip.sta_method[0] == 0);
    sae.association_refused();
    CHECK(wpa3_join(radio, sae, "swordfish", true) == Result::Accepted);

    // Lost frames are sent again.
    chip.lose = 2;
    CHECK(wpa3_join(radio, sae, "swordfish", true) == Result::Accepted && chip.commits == 1);

    // A wrong password: the access point goes silent. That says nothing about the method.
    CHECK(wpa3_join(radio, sae, "swordfash", true) == Result::Failed && exchange_ns < 6000000000);
    CHECK(radio.last_disconnect_reason() == 15 && radio.station() == ControlLink::Station::Failed);
    CHECK(chip.verdict.at(0) == 3 && !sae.waiting());
    CHECK(wpa3_join(radio, sae, "swordfish", true) == Result::Accepted);

    // Firmware that never asks.
    chip.asks = false;
    CHECK(wpa3_join(radio, sae, "swordfish", true) == Result::Failed && exchange_ns < 6000000000);
    CHECK(radio.last_disconnect_reason() == 1 && chip.verdict.empty());
    chip.asks = true;
    CHECK(wpa3_join(radio, sae, "swordfish", true) == Result::Accepted && chip.sta_method[0] == 126);

    // A network for both WPA2 and WPA3, management frame protection optional: joined with either, as asked.
    chip.ies.assign(kRsnMixed, kRsnMixed + sizeof(kRsnMixed));
    CHECK(join(radio, 0xe02a) && !radio.sae() && chip.values["wpa_auth"] == 0x80 && chip.values["mfp"] == 0);
    CHECK(wpa3_join(radio, sae, "swordfish", false) == Result::Accepted && chip.sta_method[0] == 0);
    // WPA2 never picks a network that only takes WPA3.
    chip.ies.assign(kRsnSae, kRsnSae + sizeof(kRsnSae));
    CHECK(!join(radio, 0xe02a));
    chip.ies.assign(kRsn, kRsn + sizeof(kRsn));
}

} // namespace

// A password is not a key, even when it is 32 characters long.
void test_wpa2_key(ControlLink &radio) {
    StationBss bss{};
    chip.joins = 0;
    CHECK(!radio.join_native({kSsid, 3}, {}, kAnyBssid, bss, false, false, kPmk, 32, true));
    CHECK(!radio.join_native({kSsid, 3}, {}, kAnyBssid, bss, false, false, kPmk, 9, false));
    CHECK(!chip.joins && radio.station() == ControlLink::Station::Idle);
    CHECK(radio.join_native({kSsid, 3}, {}, kAnyBssid, bss, false, false, kPmk, 32, false));
    CHECK(chip.joins == 1 && radio.fw_supplicant() && radio.disconnect());
}

// After a roam everything macOS can ask about describes the new access point.
unsigned roams = 0;
void test_roam(ControlLink &radio) {
    StationBss bss{};
    CHECK(radio.join_native({kSsid, 3}, {}, kAnyBssid, bss, false, false, kPmk, 32, false));
    chip.event(kSetSsidEvent, kEventSuccess, {}, 0);
    CHECK(radio.service());
    CHECK(radio.set_ccmp_key(true, 0, kPmk, nullptr) && radio.set_ccmp_key(false, 1, kPmk, nullptr) &&
          radio.authorize());
    chip.ap[5] ^= 1;
    chip.channel = 0xd028;
    chip.ies = {0, 3, 'P', 'i', '5'};
    chip.ies.insert(chip.ies.end(), kRsnMixed, kRsnMixed + sizeof(kRsnMixed));
    chip.asked_ies.assign(kRsn, kRsn + sizeof(kRsn));
    chip.event(kRoamEvent, kEventSuccess, {}, 0);
    CHECK(radio.service() && roams == 1 && radio.station() == ControlLink::Station::Roaming);

    uint8_t beacon[kWclBeaconBytesMax], rsn[kRsnIeMax];
    size_t beacon_bytes = 0;
    unsigned rsn_bytes = 0;
    BeaconCapture capture{beacon, &beacon_bytes};
    CHECK(radio.confirm_wpa2_roam(bss, rsn, rsn_bytes, capture_selected_beacon, &capture));
    CHECK(!std::memcmp(bss.bssid, chip.ap, 6) && !std::memcmp(radio.bssid(), chip.ap, 6));
    CHECK(rsn_bytes == sizeof(kRsn) && !std::memcmp(rsn, kRsn, sizeof(kRsn)));
    CHECK(beacon_bytes == kWclBeaconHeaderBytes + chip.ies.size() && load_le16(beacon + 4) == 0xd028 &&
          !std::memcmp(beacon + 0x29, chip.ap, 6) &&
          !std::memcmp(beacon + kWclBeaconHeaderBytes, chip.ies.data(), chip.ies.size()));
    CHECK(radio.disconnect());
    chip.ap[5] ^= 1;
    chip.channel = 0xd024;
    chip.ies.assign(kRsn, kRsn + sizeof(kRsn));
    chip.asked_ies.clear();
}

// Ported from Pectin (github.com/Cosmo/pectin, dbb7979b) by Cosmo; MIT license.
// The firmware may send other RSN capabilities than it was asked for. Message 2 repeats what it sent.
constexpr uint8_t kRsnSent[]{48,   20,   1, 0, 0, 0x0f, 0xac, 4,    1, 0,    0,
                             0x0f, 0xac, 4, 1, 0, 0,    0x0f, 0xac, 2, 0x0c, 0};

struct KeyFrame {
    uint8_t bytes[113]{};
    KeyFrame(uint16_t info, uint8_t replay, uint8_t nonce) {
        std::memcpy(bytes, kOwn, 6);
        std::memcpy(bytes + 6, kAp, 6);
        const uint8_t head[]{0x88, 0x8e, 2, 3, 0, 95, 2, uint8_t(info >> 8), uint8_t(info), 0, 16};
        std::memcpy(bytes + 12, head, sizeof(head));
        bytes[30] = replay;
        std::memset(bytes + 31, nonce, 32);
    }
};

using Handshake = Wpa2Supplicant::Action;

Wpa2Supplicant::Result receive(Wpa2Supplicant &wpa2, const KeyFrame &frame) {
    Wpa2Supplicant::Result res{};
    wpa2.process_eapol({frame.bytes, sizeof(frame.bytes)}, aes128_decrypt_block, res);
    return res;
}

void check_mic(const uint8_t *kck, const uint8_t *frame, size_t bytes, uint8_t *out) {
    Bytes covered(frame + 14, frame + bytes);
    std::fill(covered.begin() + 81, covered.begin() + 97, 0);
    uint8_t mic[20];
    Wpa2Supplicant::hmac_sha1(kck, 16, covered.data(), covered.size(), mic);
    std::memcpy(out, mic, 16);
}

// `res` is message 2: the right element, the counter of the message it answers, and a MIC that fits.
void check_message2(const Wpa2Supplicant::Result &res, const KeyFrame &message1, ByteView element,
                    uint8_t (&ptk)[48]) {
    CHECK(res.action == Handshake::SendM2 && res.reply_len == 113 + element.count);
    CHECK(res.reply[112] == element.count && !std::memcmp(res.reply + 113, element.bytes, element.count));
    CHECK(!std::memcmp(res.reply + 23, message1.bytes + 23, 8));
    uint8_t mic[16];
    Wpa2Supplicant::derive_ptk(kPmk, kAp, kOwn, message1.bytes + 31, res.reply + 31, ptk);
    check_mic(ptk, res.reply, res.reply_len, mic);
    CHECK(!std::memcmp(mic, res.reply + 95, 16));
}

void test_message2_element(ControlLink &radio) {
    constexpr ByteView sent{kRsnSent, sizeof(kRsnSent)}, asked{kRsn, sizeof(kRsn)};
    static Wpa2Supplicant wpa2;
    uint8_t ptk[48];
    const auto start = [&] {
        StationBss bss{};
        CHECK(radio.join_native({kSsid, 3}, {}, kAnyBssid, bss, false, false, kPmk, 32, false));
        CHECK(wpa2.arm(kPmk, kAp, kOwn, {}, clock_ns) && wpa2.needs_assoc_rsn());
    };
    const auto associate = [&] {
        chip.event(kSetSsidEvent, kEventSuccess, {}, 0);
        CHECK(radio.service() && radio.station() == ControlLink::Station::Associated);
    };
    chip.asked_ies = {0, 3, 'P', 'i', '5'};
    chip.asked_ies.insert(chip.asked_ies.end(), kRsnSent, kRsnSent + sizeof(kRsnSent));

    // Message 1 comes first, twice, and before the firmware reports the association. The last one is answered.
    start();
    const KeyFrame first(0x008a, 1, 1), second(0x008a, 2, 2), third(0x008a, 3, 3);
    CHECK(receive(wpa2, first).action == Handshake::None && receive(wpa2, second).action == Handshake::None);
    Wpa2Supplicant::Result res{};
    CHECK(!confirm_assoc_rsn(wpa2, radio, res).done && res.action == Handshake::None);
    associate();
    auto step = confirm_assoc_rsn(wpa2, radio, res);
    CHECK(step.done && step.read && step.changed);
    check_message2(res, second, sent, ptk);
    // Message 3 fits the keys that waited, and nothing is read a second time.
    KeyFrame message3(0x01ca, 3, 2);
    check_mic(ptk, message3.bytes, sizeof(message3.bytes), message3.bytes + 95);
    const auto finished = receive(wpa2, message3);
    CHECK(finished.action == Handshake::InstallPtkGtkAndSendM4 && !std::memcmp(finished.tk, ptk + 32, 16));
    CHECK(!confirm_assoc_rsn(wpa2, radio, res).done);

    // Message 1 comes after it. The access point's answer does not fit the buffer, which does not matter.
    chip.answered_ies = 900;
    start();
    associate();
    res = {};
    step = confirm_assoc_rsn(wpa2, radio, res);
    CHECK(step.done && step.read && step.changed && res.action == Handshake::None);
    check_message2(receive(wpa2, first), first, sent, ptk);
    check_message2(receive(wpa2, third), third, sent, ptk);
    chip.answered_ies = 0;

    // A new join forgets a message 1 that still waits.
    start();
    CHECK(receive(wpa2, first).action == Handshake::None && wpa2.message1_waits());
    start();
    associate();
    CHECK(!wpa2.message1_waits() && confirm_assoc_rsn(wpa2, radio, res).done &&
          res.action == Handshake::None);

    // Later requests hold what was asked for.
    chip.asked_ies.assign(kRsn, kRsn + sizeof(kRsn));
    start();
    associate();
    step = confirm_assoc_rsn(wpa2, radio, res);
    CHECK(step.done && step.read && !step.changed);
    check_message2(receive(wpa2, first), first, asked, ptk);

    // The firmware does not say: what was asked for is the best guess.
    chip.asked_ies = {0, 0};
    start();
    CHECK(receive(wpa2, first).action == Handshake::None);
    associate();
    step = confirm_assoc_rsn(wpa2, radio, res);
    CHECK(step.done && !step.read && !step.changed);
    check_message2(res, first, asked, ptk);

    // After a roam and with WPA3 the element is known from the start. It stays, and message 1 does not wait.
    CHECK(wpa2.arm(kPmk, kAp, kOwn, sent, clock_ns) && !confirm_assoc_rsn(wpa2, radio, res).done);
    check_message2(receive(wpa2, first), first, sent, ptk);
    StationBss peer{};
    std::memcpy(peer.bssid, kAp, 6);
    Bytes sae_ies(kRsnSae, kRsnSae + sizeof(kRsnSae));
    sae_ies.insert(sae_ies.end(), kRsnxe, kRsnxe + sizeof(kRsnxe));
    CHECK(!wpa2.arm_sae(kPmk, peer, kOwn, {}, clock_ns) && !wpa2.armed());
    CHECK(wpa2.arm_sae(kPmk, peer, kOwn, {sae_ies.data(), sae_ies.size()}, clock_ns));
    CHECK(!confirm_assoc_rsn(wpa2, radio, res).done);
    res = receive(wpa2, KeyFrame(0x0088, 1, 1));
    CHECK(res.action == Handshake::SendM2 && res.reply_len == 113 + sae_ies.size() &&
          !std::memcmp(res.reply + 113, sae_ies.data(), sae_ies.size()));
    wpa2.reset();
    CHECK(!wpa2.needs_assoc_rsn() && radio.disconnect());
    chip.asked_ies.clear();
}

// Message 4 leaves before its keys are used, a repeated message 3 is answered the same way, and a key in use is never
// installed again.
void test_key_order(ControlLink &radio) {
    StationBss bss{};
    CHECK(radio.join_native({kSsid, 3}, {}, kAnyBssid, bss, false, false, kPmk, 32, false));
    chip.event(kSetSsidEvent, kEventSuccess, {}, 0);
    CHECK(radio.service() && radio.station() == ControlLink::Station::Associated);

    InstalledKey key{};
    PendingEapolReply m4{};
    m4.active = m4.have_gtk = true;
    m4.action = Wpa2Supplicant::Action::InstallPtkGtkAndSendM4;
    m4.frame_len = 113;
    m4.frame[12] = 0x88, m4.frame[13] = 0x8e;
    m4.gtk_index = 2;
    m4.tk[0] = 7;
    const auto count = [](const char *what) { return std::count(chip.set.begin(), chip.set.end(), what); };
    chip.set.clear();
    auto p = m4;
    CHECK(!service_pending_eapol(p, key, radio, 1000).done && count("EAPOL") == 1);
    CHECK(!service_pending_eapol(p, key, radio, 1000 + kKeyDelayUs - 1).done && !count("wsec_key"));
    // Message 3 comes again: another unencrypted answer, and the wait starts over.
    p = m4;
    CHECK(!service_pending_eapol(p, key, radio, 101000).done && count("EAPOL") == 2);
    CHECK(!service_pending_eapol(p, key, radio, 1000 + kKeyDelayUs).done && !count("wsec_key"));
    auto step = service_pending_eapol(p, key, radio, 101000 + kKeyDelayUs);
    CHECK(step.done && step.sent && step.keys && step.installed && count("EAPOL") == 2 &&
          count("wsec_key") == 2);
    CHECK(radio.station() == ControlLink::Station::Connected);
    // Once more, now with the key in use.
    p = m4;
    step = service_pending_eapol(p, key, radio, 900000);
    CHECK(step.done && step.sent && !step.keys && count("wsec_key") == 2);
    // The access point changes the group key only, then all of them.
    p = m4;
    p.action = Wpa2Supplicant::Action::InstallGtkAndSendG2;
    p.gtk[0] = 3;
    CHECK(service_pending_eapol(p, key, radio, 910000).installed && count("wsec_key") == 3);
    p = m4;
    p.gtk[0] = 3;
    p.tk[0] = 8;
    CHECK(!service_pending_eapol(p, key, radio, 920000).done);
    // The group key is the one in use: only the pairwise key goes in.
    CHECK(service_pending_eapol(p, key, radio, 920000 + kKeyDelayUs).installed && count("wsec_key") == 4);

    // A repeated group message 1 is answered, and its key is not installed again. A new key is.
    auto g1 = m4;
    g1.action = Wpa2Supplicant::Action::InstallGtkAndSendG2;
    g1.gtk[0] = 9;
    p = g1;
    CHECK(service_pending_eapol(p, key, radio, 2000000).installed && count("wsec_key") == 5);
    const auto answers = count("EAPOL");
    p = g1;
    step = service_pending_eapol(p, key, radio, 3000000);
    CHECK(step.done && step.sent && step.installed && count("wsec_key") == 5 &&
          count("EAPOL") == answers + 1);
    p = g1;
    p.gtk_index = 1;
    CHECK(service_pending_eapol(p, key, radio, 3100000).installed && count("wsec_key") == 6);

    // A group message while the pairwise key waits does not take its place.
    p = m4;
    p.tk[0] = 9;
    CHECK(!service_pending_eapol(p, key, radio, 4000000).done);
    Wpa2Supplicant::Result group{};
    group.action = Wpa2Supplicant::Action::InstallGtkAndSendG2;
    group.reply_len = 113;
    CHECK(!stage_pending_eapol(p, group));
    CHECK(service_pending_eapol(p, key, radio, 4000000 + kKeyDelayUs).installed && key.tk[0] == 9);
    // Anything else replaces the reply and starts over.
    p = m4;
    CHECK(!service_pending_eapol(p, key, radio, 5000000).done);
    group.action = Wpa2Supplicant::Action::SendM2;
    CHECK(!stage_pending_eapol(p, group) && p.sent_us);
    group.action = Wpa2Supplicant::Action::InstallPtkGtkAndSendM4;
    CHECK(stage_pending_eapol(p, group) && !p.sent_us);

    // A join, roam or lost link erases the record with the radio's keys: the same group key goes in again.
    key = {};
    p = g1;
    p.action = Wpa2Supplicant::Action::InstallPtkGtkAndSendM4;
    p.gtk_index = 1;
    const auto before = count("wsec_key");
    CHECK(!service_pending_eapol(p, key, radio, 6000000).done);
    CHECK(service_pending_eapol(p, key, radio, 6000000 + kKeyDelayUs).installed &&
          count("wsec_key") == before + 2);
    CHECK(radio.disconnect());
}

int main() {
    alignas(sdio::Bcm2712Host) static uint8_t memory[sizeof(sdio::Bcm2712Host)];
    Backplane bus(*reinterpret_cast<sdio::Bcm2712Host *>(memory));
    ControlLink radio(bus);
    LinkCounters counters{};
    radio.set_counters(counters);
    CHECK(radio.ready(0x18002000));
    static SaeJoin sae;
    // The firmware's own retry limits for comparison, then ours.
    radio.set_diagnostics(kDiagFewTries);
    CHECK(radio.prepare_station([](void *, ByteView) {}, nullptr, nullptr, nullptr));
    CHECK(chip.tries[0] == 7 && chip.tries[1] == 6 && counters.short_tries == 7 && counters.long_tries == 6);
    // Everything from here on runs with the options that are on by default.
    radio.set_diagnostics(0);
    radio.set_fast(kFastDefault);
    CHECK(radio.prepare_station([](void *, ByteView) {},
                                [](void *context, unsigned what, ByteView frame) {
                                    static_cast<SaeJoin *>(context)->event(what, frame);
                                },
                                [](void *) { ++roams; }, &sae));
    CHECK(chip.tries[0] == 15 && chip.tries[1] == 15 && counters.short_tries == 15 &&
          counters.long_tries == 15);
    test_joins(radio);
    connect_open(radio);
    test_scan_keeps_sending(radio, counters);
    test_late_reply(radio, counters);
    test_send_size(radio);
    test_tx_rings();
    test_link_reports(radio);
    test_join_retries(radio, counters);
    test_wpa2_key(radio);
    test_message2_element(radio);
    test_key_order(radio);
    test_roam(radio);
    test_wpa3(radio, sae);
    // Ported from Pectin (github.com/Cosmo/pectin, d81d0360 / 092d0c15 / 7b9528af) by Cosmo; MIT license.
    // 1. Multiple scans with a shared Dat1Interrupt never call start() again and renew the deadline each scan.
    {
        sdio::Dat1Interrupt shared_dat1(*reinterpret_cast<sdio::Bcm2712Host *>(memory));
        radio.set_during_scan(nullptr, nullptr);
        g_dat1_starts = 0;
        g_dat1_rearms = 0;
        const unsigned renewals_before = g_deadline_renewals;
        CHECK(radio.passive_scan(&shared_dat1));
        CHECK(radio.passive_scan(&shared_dat1));
        CHECK(g_dat1_starts == 0);
        CHECK(g_dat1_rearms >= 2);
        CHECK(g_deadline_renewals >= renewals_before + 2);
    }
    // 2. hidden_ssid() accepts empty and all-zero SSIDs and rejects non-empty names.
    {
        const uint8_t zeros[4]{0, 0, 0, 0};
        const uint8_t name[3]{0x50, 0x69, 0x35};
        CHECK(hidden_ssid({}));
        CHECK(hidden_ssid({zeros, sizeof(zeros)}));
        CHECK(!hidden_ssid({name, sizeof(name)}));
    }
    // 3. Passive join finds a hidden network when macOS candidate rank identifies the BSSID.
    {
        chip.hidden = true;
        uint8_t wire[kWclAssociateBytes];
        join_wire(wire, chip.channel);
        StationBss selected{};
        const FirmwareScanChannels allowed = us_channels();
        uint8_t beacon[kWclBeaconBytesMax]{};
        size_t beacon_len = 0;
        CHECK(begin_wcl_native_join(radio, {wire, sizeof(wire)}, nullptr, 0, false, selected, beacon,
                                    &beacon_len, &allowed));
        CHECK(std::memcmp(selected.bssid, chip.ap, 6) == 0);
        CHECK(beacon_len > 0);
        chip.hidden = false;
    }
    // 4. Firmware halt mailbox (0x10) latches halted_ so subsequent service() calls fail without bus reads.
    {
        g_sim_halt = true;
        CHECK(!radio.service());
        g_sim_halt = false;
        const unsigned reads_after_halt = g_read32_calls;
        CHECK(!radio.service());
        CHECK(g_read32_calls == reads_after_halt);
    }
    std::puts("PASS: joins by candidate, name and full search, traffic during scans, stopped scans, late "
              "replies, link reports, join retries, "
              "key order, roaming, send queues, WPA3, shared DAT1, hidden passive join");
}
