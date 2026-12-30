// Run one board policy case per host unittest, with checks enabled under NDEBUG.
#include "board_info.hpp"
#include "fan_control.hpp"
#include "led_bcm2712.hpp"
#include "link_state.hpp"
#include "nvme_option.hpp"
#include "rtc_policy.hpp"
#include "nvme_smart.hpp"
#include "sd_cid.hpp"
#include "sd_reader_info.hpp"

#include <cstdio>
#include <cstring>

using namespace malum;

#define CHECK(expr)                                                                                          \
    do {                                                                                                     \
        if (!(expr)) {                                                                                       \
            std::fprintf(stderr, "line %d: %s\n", __LINE__, #expr);                                          \
            return false;                                                                                    \
        }                                                                                                    \
    } while (0)

static bool serial_words() {
    char value[17] = {};
    CHECK(board::format_serial(0x89abcdefu, 0x01234567u, value));
    CHECK(std::strcmp(value, "0123456789abcdef") == 0);
    CHECK(board::format_serial(1, 0, value));
    CHECK(std::strcmp(value, "0000000000000001") == 0);
    CHECK(!board::format_serial(0, 0, value));
    return true;
}

static bool tag_reply() {
    CHECK(board::has_reply(0x80000008u, 8));
    CHECK(!board::has_reply(8, 8));
    CHECK(!board::has_reply(0x80000004u, 8));
    CHECK(board::has_reply(0x8000000cu, 8));
    return true;
}

static bool reply_validation() {
    constexpr uint32_t kTag = 0x00038002u;
    CHECK(board::tag_reply(0x80000008u, 8u, kTag, kTag, 12u, 12u));
    CHECK(board::tag_reply(0x8000000cu, 8u, kTag, kTag, 12u, 12u)); /* future longer format */
    CHECK(!board::tag_reply(0x80000008u, 8u, kTag, kTag + 1u, 12u, 12u));
    CHECK(!board::tag_reply(0x80000008u, 8u, kTag, kTag, 12u, 8u));
    CHECK(!board::tag_reply(0x80000008u, 8u, kTag, kTag, 12u, 16u));
    CHECK(!board::tag_reply(0x80000004u, 8u, kTag, kTag, 12u, 12u));
    CHECK(!board::tag_reply(8u, 0u, kTag, kTag, 12u, 12u));
    CHECK(board::tag_reply(0x80000004u, 0u, kTag, kTag, 12u, 12u)); /* success bit only */
    return true;
}

static bool measured_reply() {
    CHECK(board::id_reply(0x80000008u, 3, 0, true));
    CHECK(board::id_reply(0x80000008u, 5, 0, true));
    CHECK(board::id_reply(0x80000008u, 3, 3, true));
    CHECK(!board::id_reply(0x80000008u, 3, 5, true));
    CHECK(!board::id_reply(0x80000008u, 3, 0, false));
    CHECK(!board::id_reply(0x80000004u, 3, 0, true));
    CHECK(!board::id_reply(8, 3, 3, true));
    return true;
}

static bool throttle_transitions() {
    board::Throttle state{};
    CHECK(state.update(0) == 0);
    CHECK(state.update(0x00010001) == 1);
    CHECK(state.update(0x00010001) == 0);
    CHECK(state.update(0x00010000) == 1);
    CHECK(state.sticky == 1 && state.raw == 0x10000);
    CHECK(state.update(0) == 0 && state.sticky == 1);
    CHECK(state.update(1) == 1);
    CHECK(state.update(0) == 1);
    return true;
}

static bool throttle_history() {
    board::Throttle state{};
    CHECK(state.update(0x000a0000) == 0xa);
    CHECK(state.update(0x000a0000) == 0);
    CHECK(state.update(0x5) == 5 && state.sticky == 15);
    CHECK(state.update(0xf0005) == 0);
    CHECK(state.update(0xfff000f5) == 0);
    CHECK(state.raw == 0xfff000f5 && state.sticky == 15);
    CHECK(state.update(0xf) == 10);
    CHECK(state.update(0) == 15);
    return true;
}

static bool fan_rpm() {
    CHECK(fanctl::tach_rpm(0) == 0);
    CHECK(fanctl::tach_rpm(63) == 63);
    CHECK(fanctl::tach_rpm(0x1234) == 4660);
    CHECK(fanctl::tach_rpm(7200) == 7200);
    return true;
}

static bool fan_stall_status() {
    CHECK(!fanctl::stalled(fanctl::kFlagTempFail | fanctl::kFlagSafeguard));
    CHECK(fanctl::stalled(fanctl::kFlagStalled | fanctl::kFlagSafeguard));
    return true;
}

static bool status_cache() {
    board::Reading value{};
    CHECK(value.changed(0));
    value = {0, true};
    CHECK(!value.changed(0));
    CHECK(value.changed(1));
    value = {0xffffffffu, true};
    CHECK(!value.changed(0xffffffffu));
    CHECK(value.changed(0));
    return true;
}

static bool led_modes() {
    using led::Mode;
    CHECK(led::mode(nullptr) == Mode::Activity);
    CHECK(led::mode("activity") == Mode::Activity);
    CHECK(led::mode("off") == Mode::Off);
    CHECK(led::mode("steady") == Mode::Steady);
    CHECK(led::mode("offx") == Mode::Invalid);
    CHECK(led::mode("") == Mode::Invalid);
    return true;
}

static bool led_mux() {
    CHECK(led::is_pi5(0xd04170));
    CHECK(led::is_pi5(0xc04171));
    CHECK(!led::is_pi5(0));
    CHECK(!led::is_pi5(0x504170));
    CHECK(!led::is_pi5(0xd04181));
    CHECK(led::mux_shift(0xd04170) == 4);
    CHECK(led::mux_shift(0xd04171) == 0);
    CHECK(led::level(0xdeadbeefu, false) == (0xdeadbeefu & ~(1u << 9)));
    CHECK(led::level(0x18u, true) == 0x218u);
    CHECK(led::level(0x218u, false) == 0x18u);
    return true;
}

static bool led_pulses() {
    led::Pulse p{};
    CHECK(!p.step(0) && !p.dark && p.count == 0);
    CHECK(p.step(17) && p.dark);
    CHECK(p.step(17) && !p.dark && p.count == 1);
    CHECK(!p.step(17) && p.count == 1);
    CHECK(p.step(18) && p.dark);
    CHECK(p.step(35) && !p.dark && p.count == 2);
    CHECK(p.step(35) && p.dark);
    CHECK(p.step(35) && !p.dark && p.count == 3);
    return true;
}

static bool led_wrap() {
    led::Pulse p{};
    CHECK(p.step(0xffffffffu));
    CHECK(p.step(0) && !p.dark);
    CHECK(p.step(0) && p.dark);
    CHECK(p.step(0) && !p.dark && p.count == 2);
    CHECK(!p.step(0));
    return true;
}

static bool rtc_write_limiter() {
    rtc::WriteLimiter w{};
    const uint64_t t0 = 1000000000ULL;
    CHECK(w.should_write(1800000000u, t0)); /* first write */
    w.record(1800000000u, t0);
    CHECK(!w.should_write(1800000000u, t0 + 100000u));        /* same second, 0.1 s later */
    CHECK(!w.should_write(1800000001u, t0 + 1000000u));       /* the clock simply moved on */
    CHECK(!w.should_write(1800000002u, t0 + 1000000u));       /* 1 s off the prediction */
    CHECK(w.should_write(1800000003u, t0 + 1000000u));        /* 2 s step */
    CHECK(w.should_write(1799999998u, t0 + 1000000u));        /* 3 s back */
    CHECK(!w.should_write(1800000004u, t0 + 4999999u));       /* rounded prediction 1800000005 */
    CHECK(w.should_write(1800000005u, t0 + 5000000u));        /* window over */
    CHECK(w.should_write(1800000000u, t0 - 1u));              /* clock went backwards: write */
    CHECK(w.should_write(0xFFFFFFFFu, t0 + 1u));              /* no overflow at the top */
    w.record(0xFFFFFFFFu, t0 + 1u);
    CHECK(!w.should_write(0xFFFFFFFFu, t0 + 2u));
    CHECK(w.should_write(0u, t0 + 2u));
    static_assert(rtc::kWriteDebounceUs == 5000000ULL && rtc::kWriteStepSec == 2u);
    return true;
}

static bool rtc_reply() {
    CHECK(board::rtc_reply(0x80000004u, 0, 0));
    CHECK(board::rtc_reply(0x80000004u, 5, 0));
    CHECK(board::rtc_reply(0x80000004u, 7, 0));
    CHECK(!board::rtc_reply(0x80000004u, 5, 7));
    CHECK(!board::rtc_reply(0x80000000u, 0, 0));
    CHECK(!board::rtc_reply(4, 5, 0));
    CHECK(board::rtc_reply(0x80000008u, 5, 5));
    CHECK(!board::rtc_reply(0x80000008u, 5, 7));
    return true;
}

static bool charge_opt_in() {
    using rtc::Charge;
    CHECK(rtc::charge_request(nullptr).mode == Charge::Absent);
    CHECK(rtc::charge_request("").mode == Charge::Absent);
    CHECK(rtc::charge_request("xmalum_rtc_charge=max malum_rtc_charge_other=3000000").mode == Charge::Absent);
    CHECK(rtc::charge_request("malum_rtc_charge").mode == Charge::Invalid);
    CHECK(rtc::charge_request("malum_rtc_charge=").mode == Charge::Invalid);
    CHECK(rtc::charge_request(" malum_rtc_charge=0").mode == Charge::Invalid);
    CHECK(rtc::charge_request("malum_rtc_charge=3000000 malum_rtc_charge=max").mode == Charge::Invalid);
    auto value = rtc::charge_request("a=13\tmalum_rtc_charge=3000000 x=y");
    CHECK(value.mode == Charge::Voltage && value.uv == 3000000);
    CHECK(rtc::charge_request("malum_rtc_charge=max\t").mode == Charge::Max);
    return true;
}

static bool charge_invalid() {
    using rtc::Charge;
    CHECK(rtc::charge_request("malum_rtc_charge=+1").mode == Charge::Invalid);
    CHECK(rtc::charge_request("malum_rtc_charge=-1").mode == Charge::Invalid);
    CHECK(rtc::charge_request("malum_rtc_charge=3000000uV").mode == Charge::Invalid);
    CHECK(rtc::charge_request("malum_rtc_charge=3M").mode == Charge::Invalid);
    CHECK(rtc::charge_request("malum_rtc_charge=maximum").mode == Charge::Invalid);
    CHECK(rtc::charge_request("malum_rtc_charge=4294967295").uv == 4294967295u);
    CHECK(rtc::charge_request("malum_rtc_charge=4294967296").mode == Charge::Invalid);
    CHECK(rtc::charge_request("malum_rtc_charge=123456789012345678901").mode == Charge::Invalid);
    return true;
}

static bool charge_clamp() {
    CHECK(rtc::charge_request("malum_rtc_charge=1").clamp(1600000, 3500000) == 1600000);
    CHECK(rtc::charge_request("malum_rtc_charge=1777000").clamp(1600000, 3500000) == 1777000);
    CHECK(rtc::charge_request("malum_rtc_charge=3690000").clamp(1600000, 3500000) == 3500000);
    CHECK(rtc::charge_request("malum_rtc_charge=max").clamp(1600000, 3500000) == 3500000);
    CHECK(rtc::charge_request("malum_rtc_charge=2000000").clamp(1600000, 1600000) == 1600000);
    return true;
}

static bool charge_no_write() {
    CHECK(rtc::charge_request("").clamp(100, 200) == 0);
    CHECK(rtc::charge_request("malum_rtc_charge=oops").clamp(100, 200) == 0);
    const auto req = rtc::charge_request("malum_rtc_charge=max");
    CHECK(req.clamp(0, 3000000) == 0);
    CHECK(req.clamp(3000000, 0) == 0);
    CHECK(req.clamp(3100000, 3000000) == 0);
    return true;
}

static bool rtc_property_policy() {
    CHECK(rtc::epoch_plausible(rtc::kFloorEpoch));
    CHECK(rtc::epoch_plausible(rtc::kFloorEpoch + 1u));
    CHECK(!rtc::epoch_plausible(rtc::kFloorEpoch - 1u));
    CHECK(!rtc::epoch_plausible(0u));
    CHECK(!rtc::epoch_plausible(1700000000u));

    rtc::AlarmEnableProp prop{0u, false};
    CHECK(!prop.wrote(false, 1u)); /* failed write leaves the property untouched */
    CHECK(!prop.published && prop.value == 0u);
    CHECK(prop.wrote(true, 1u));
    CHECK(prop.published && prop.value == 1u);
    CHECK(!prop.wrote(true, 3u)); /* only bit 0 is defined, value unchanged */
    CHECK(prop.value == 1u);
    CHECK(!prop.wrote(false, 0u));
    CHECK(prop.published && prop.value == 1u);
    CHECK(prop.wrote(true, 0u));
    CHECK(prop.value == 0u);

    rtc::AlarmEnableProp seeded{1u, true};
    CHECK(!seeded.wrote(false, 0u) && seeded.value == 1u && seeded.published);
    CHECK(!seeded.wrote(true, 1u));
    CHECK(seeded.wrote(true, 0u) && seeded.value == 0u);
    return true;
}

/* Times from the Pi's boot logs of 2026-12-21. */
static bool rtc_far_ahead_is_invalid() {
    CHECK(rtc::epoch_plausible(1797912189u));  /* right */
    CHECK(rtc::epoch_plausible(1891756851u));  /* three years ahead: within the limit, the jump guard's job */
    CHECK(!rtc::epoch_plausible(1985601544u)); /* six years ahead */
    CHECK(!rtc::epoch_plausible(1985602647u));
    CHECK(rtc::epoch_plausible(rtc::kCeilingEpoch));
    CHECK(!rtc::epoch_plausible(rtc::kCeilingEpoch + 1u));
    CHECK(!rtc::epoch_plausible(UINT32_MAX));
    return true;
}

static bool rtc_jump_guard() {
    constexpr uint64_t s = 1000000u;
    constexpr uint32_t day = 86400u;
    rtc::JumpGuard g;
    CHECK(g.may_store(UINT32_MAX, 0u)); /* not started */

    /* the two boots that each went about 93.84 million seconds ahead */
    g.start(1797912189u, 5u * s);
    CHECK(!g.may_store(1891756751u, 25u * s));
    CHECK(g.may_store(1797912221u, 37u * s)); /* the right time is still stored after a refusal */
    g.start(1891756851u, 5u * s);
    CHECK(!g.may_store(1985601409u, 25u * s));
    CHECK(g.may_store(1797912400u, 60u * s)); /* real correction, three years back */

    /* a usual boot: timed's saved time, then network time */
    g.start(1797860083u, 5u * s);
    CHECK(g.may_store(1797858339u, 25u * s));
    CHECK(g.may_store(1797860116u, 38u * s));

    /* 40 days without power, RTC kept running: the saved time is 40 days old, network time must pass */
    g.start(1797860083u + 40u * day, 5u * s);
    CHECK(g.may_store(1797860083u, 25u * s));
    CHECK(g.may_store(1797860116u + 40u * day, 38u * s));

    /* no RTC cell (counts from zero), or an RTC six years ahead: everything is stored */
    g.start(12u, 5u * s);
    CHECK(g.may_store(1797860083u, 25u * s));
    CHECK(g.may_store(1797860083u + 200u * day, 38u * s));
    g.start(1985601544u, 5u * s);
    CHECK(g.may_store(1797912600u, 38u * s));

    /* the limit moves with the time since boot, and nothing wraps */
    g.start(rtc::kFloorEpoch, 5u * s);
    CHECK(g.may_store(rtc::kFloorEpoch + 30u * day, 5u * s));
    CHECK(!g.may_store(rtc::kFloorEpoch + 30u * day + 1u, 5u * s));
    CHECK(g.may_store(rtc::kFloorEpoch + 130u * day, 5u * s + 100u * uint64_t{day} * s));
    CHECK(!g.may_store(rtc::kFloorEpoch + 30u * day + 1u, 0u)); /* clock before start */
    CHECK(!g.may_store(UINT32_MAX, 5u * s));
    CHECK(g.may_store(0u, 5u * s));
    return true;
}

static bool battery_low() {
    using rtc::Battery;
    CHECK(rtc::battery_state(true, 0, 1300000, true) == Battery::Low);
    CHECK(rtc::battery_state(true, 1299999, 1300000, true) == Battery::Low);
    CHECK(rtc::battery_state(true, 1300000, 1300000, true) == Battery::Good);
    CHECK(rtc::battery_state(true, 2900000, 1300000, true) == Battery::Good);
    CHECK(rtc::battery_state(false, 2900000, 1300000, true) == Battery::Low);
    return true;
}

static bool battery_unread() {
    using rtc::Battery;
    CHECK(rtc::battery_state(true, 0, 1300000, false) == Battery::Unknown);
    CHECK(rtc::battery_state(true, 2800000, 0, true) == Battery::Unknown);
    CHECK(rtc::battery_state(false, 0, 0, false) == Battery::Low);
    return true;
}

static bool link_transitions() {
    using link::State;
    using link::step;
    State st{false, 1000, true, false};
    auto r = step(st, 0, 0);
    CHECK(!r.changed && r.link_down && !r.fault && !r.state.up);
    for (uint32_t hcd = 0; hcd < 8u; ++hcd) {
        const int aux = static_cast<int>(hcd << 8);
        r = step(r.state, 0x0024, aux);
        CHECK(r.changed && !r.link_down && !r.fault && r.state.up);
        if (hcd == 7u) CHECK(r.state.speed_mbps == 1000u && r.state.full_duplex);
        if (hcd == 6u) CHECK(r.state.speed_mbps == 1000u && !r.state.full_duplex);
        if (hcd == 5u) CHECK(r.state.speed_mbps == 100u && r.state.full_duplex);
        if (hcd == 3u) CHECK(r.state.speed_mbps == 100u && !r.state.full_duplex);
        if (hcd == 2u) CHECK(r.state.speed_mbps == 10u && r.state.full_duplex);
        if (hcd == 1u) CHECK(r.state.speed_mbps == 10u && !r.state.full_duplex);
        if (hcd == 0u || hcd == 4u) CHECK(r.state.speed_mbps == 1000u && r.state.full_duplex);
        r = step(r.state, 0x0024, aux);
        CHECK(!r.changed && r.state.up);
    }
    State half{true, 100u, false, false};
    r = step(half, 0, 0);
    CHECK(r.changed && r.link_down && !r.fault && !r.state.up);
    CHECK(r.state.speed_mbps == 100u && !r.state.full_duplex);
    r = step(r.state, 0, 0);
    CHECK(!r.changed && !r.state.up);
    return true;
}

static bool link_mdio_fault() {
    using link::State;
    using link::step;
    State down{false, 1000u, true, false};
    auto r = step(down, -1, -1);
    CHECK(r.changed && r.log && !r.state.up && r.fault && r.link_down);
    r = step(r.state, 0xFFFF, -1);
    CHECK(!r.changed && !r.log && r.fault);
    r = step(r.state, 0, -1);
    CHECK(!r.changed && !r.log && !r.fault && !r.state.up);
    r = step(r.state, -1, -1);
    CHECK(r.changed && r.log && r.fault);
    State up{true, 100u, false, false};
    r = step(up, -1, -1);
    CHECK(r.changed && r.fault && r.link_down && !r.state.up);
    CHECK(r.state.speed_mbps == 100u && !r.state.full_duplex);
    r = step(r.state, 0xFFFF, -1);
    CHECK(!r.changed && !r.log && r.fault && !r.state.up);
    r = step(r.state, 0x0024, 7 << 8);
    CHECK(r.changed && r.log && !r.fault && !r.link_down && r.state.up);
    CHECK(r.state.speed_mbps == 1000u && r.state.full_duplex);
    State up_aux_bad{true, 100u, true, false};
    r = step(up_aux_bad, 0x0024, -1);
    CHECK(!r.changed && !r.log && r.state.up && r.state.speed_mbps == 100u && r.state.full_duplex);
    return true;
}


static bool nvme_smart_decode() {
    uint8_t raw[512]{};
    raw[0] = 0x05u;          /* critical_warning */
    raw[1] = 0x3Eu;          /* temperature_k = 0x013E = 318 K = 45 C */
    raw[2] = 0x01u;
    raw[3] = 95u;            /* avail_spare */
    raw[4] = 10u;            /* avail_spare_thresh */
    raw[5] = 12u;            /* pct_used */
    /* data_units_read @ 32 */
    raw[32] = 0x78u; raw[33] = 0x56u; raw[34] = 0x34u; raw[35] = 0x12u;
    /* data_units_written @ 48 */
    raw[48] = 0x01u; raw[49] = 0x02u;
    /* power_cycles @ 112 */
    raw[112] = 42u;
    /* power_on_hours @ 128 */
    raw[128] = 0xE8u; raw[129] = 0x03u; /* 1000 */
    /* unsafe_shutdowns @ 144 */
    raw[144] = 7u;
    /* media_errors @ 160 */
    raw[160] = 3u;

    const auto s = malum::nvme::decode_smart_log(raw);
    CHECK(s.valid);
    CHECK(s.critical_warning == 0x05u);
    CHECK(s.temperature_k == 318u);
    CHECK(malum::nvme::temperature_c(s.temperature_k) == 45u);
    CHECK(malum::nvme::temperature_c(200u) == 0u);
    CHECK(s.avail_spare == 95u);
    CHECK(s.avail_spare_thresh == 10u);
    CHECK(s.pct_used == 12u);
    CHECK(s.data_units_read == 0x12345678ULL);
    CHECK(s.data_units_written == 0x0201ULL);
    CHECK(s.power_cycles == 42ULL);
    CHECK(s.power_on_hours == 1000ULL);
    CHECK(s.unsafe_shutdowns == 7ULL);
    CHECK(s.media_errors == 3ULL);
    return true;
}

static bool nvme_smart_refresh() {
    malum::nvme::SmartRefreshPolicy pol{};
    CHECK(pol.should_refresh(1000u));
    pol.mark_refreshed(1000u);
    CHECK(!pol.should_refresh(1000u));
    CHECK(!pol.should_refresh(60999u));
    CHECK(pol.should_refresh(61000u));
    /* wraparound check */
    pol.mark_refreshed(0xFFFFF000u);
    CHECK(!pol.should_refresh(0xFFFFF500u));
    CHECK(pol.should_refresh(0xFFFFF000u + 60000u));

    uint8_t prev = 0xFFu;
    CHECK(!pol.warning_changed(0u, prev)); /* initial 0 does not fire */
    CHECK(!pol.warning_changed(0u, prev));
    CHECK(pol.warning_changed(0x02u, prev) && prev == 0u);
    CHECK(!pol.warning_changed(0x02u, prev));
    CHECK(pol.warning_changed(0x06u, prev) && prev == 0x02u);
    CHECK(pol.warning_changed(0x00u, prev) && prev == 0x06u);

    malum::nvme::SmartRefreshPolicy non_zero_init{};
    CHECK(non_zero_init.warning_changed(0x01u, prev) && prev == 0u);
    return true;
}


static bool sd_reader_info() {
    using namespace malum::sd;
    const uint8_t v101[8] = {0x00, 0x25, 0x00, 0x00}, v110[8] = {0x01, 0x25, 0x00, 0x00};
    const uint8_t v200[8] = {0x02, 0x35, 0x00, 0x00}, v300[8] = {0x02, 0x35, 0x80, 0x00};
    const uint8_t v4[8] = {0x02, 0x35, 0x84, 0x00}, v5[8] = {0x02, 0x35, 0x80, 0x43};
    const uint8_t v8[8] = {0x02, 0x35, 0x81, 0x00}, v9[8] = {0x02, 0x35, 0x81, 0x40};
    CHECK(!std::strcmp(spec_version(v101), "1.01"));
    CHECK(!std::strcmp(spec_version(v110), "1.10"));
    CHECK(!std::strcmp(spec_version(v200), "2.00"));
    CHECK(!std::strcmp(spec_version(v300), "3.00"));
    CHECK(!std::strcmp(spec_version(v4), "4.xx"));
    CHECK(!std::strcmp(spec_version(v5), "5.xx"));
    CHECK(!std::strcmp(spec_version(v8), "8.xx"));
    CHECK(!std::strcmp(spec_version(v9), "9.xx"));
    CHECK(!std::strcmp(spec_version(nullptr), ""));

    CHECK(!std::strcmp(card_type(64ULL << 30, true), "SDXC"));
    CHECK(!std::strcmp(card_type(32ULL << 30, true), "SDHC"));
    CHECK(!std::strcmp(card_type(2ULL << 30, false), "SD"));

    const uint32_t resp[4] = {0x5678A181u, 0x30121234u, 0x38453453u, 0x001b534du};
    CHECK(cid_serial(resp) == 0x12345678u);
    CHECK(cid_application_id(resp) == 0x534du);
    char date[8];
    cid_date(resp, date);
    CHECK(!std::strcmp(date, "2024-01"));
    const uint32_t dec[4] = {0x0000018Cu, 0u, 0u, 0x001b0000u};
    cid_date(dec, date);
    CHECK(!std::strcmp(date, "2024-12"));
    CHECK(cid_application_id(dec) == 0u);
    const uint32_t bad0[4] = {0x00000180u, 0u, 0u, 0x001b7f41u}, bad13[4] = {0x0000018Du, 0u, 0u, 0u};
    cid_date(bad0, date);
    CHECK(date[0] == 0);
    cid_date(bad13, date);
    CHECK(date[0] == 0);
    CHECK(cid_application_id(bad0) == 0u); /* 0x7f is not printable */
    return true;
}

static bool sd_cid_decode() {
    /* Real Pi 5 bench Samsung card: CID=001b534d:38453453 (MID=0x1b, OID="SM", PNM="8E4S0", PRV=1.2) */
    const uint32_t resp[4] = {0x00001801u, 0x30120000u, 0x38453453u, 0x001b534du};
    const auto id = malum::sd::decode_sdhci_cid(resp, true);
    CHECK(id.valid);
    CHECK(id.mid == 0x1bu);
    CHECK(std::strcmp(id.oid, "SM") == 0);
    CHECK(std::strcmp(id.pnm, "8E4S0") == 0);
    CHECK(id.prv_major == 1u && id.prv_minor == 2u);
    CHECK(std::strcmp(id.vendor, "Samsung") == 0);
    CHECK(std::strcmp(id.product, "8E4S0 SDHC/SDXC") == 0);
    CHECK(std::strcmp(id.revision, "1.2") == 0);

    /* SanDisk card with trailing spaces in PNM */
    const uint32_t sd_resp[4] = {0u, 0x20800000u, 0x53443634u, 0x00035344u};
    const auto sd_id = malum::sd::decode_sdhci_cid(sd_resp, false);
    CHECK(sd_id.valid);
    CHECK(std::strcmp(sd_id.vendor, "SanDisk") == 0);
    CHECK(std::strcmp(sd_id.pnm, "SD64") == 0);
    CHECK(std::strcmp(sd_id.product, "SD64 SD") == 0);
    CHECK(std::strcmp(sd_id.revision, "8.0") == 0);

    /* Unknown MID falls back to printable OID or hex MID, and all-zero falls back cleanly */
    const uint32_t zero_resp[4] = {0u, 0u, 0u, 0u};
    const auto z_id = malum::sd::decode_sdhci_cid(zero_resp, true);
    CHECK(!z_id.valid);
    CHECK(std::strcmp(z_id.vendor, "Broadcom") == 0);

    CHECK(!malum::sd::bench_enabled(false, 0));
    CHECK(!malum::sd::bench_enabled(false, 1));
    CHECK(malum::sd::bench_enabled(true, 1));
    CHECK(!malum::sd::bench_enabled(true, 0));
    CHECK(malum::link::poll_interval_us(false) == malum::link::kPollIntervalNegotiatingUs);
    CHECK(malum::link::poll_interval_us(true) == malum::link::kPollIntervalUpUs);
    CHECK(malum::link::poll_interval_us(false) < malum::link::poll_interval_us(true));
    CHECK(malum::pcie::nvme_enabled(false, 0u));
    CHECK(malum::pcie::nvme_enabled(true, 1u));
    CHECK(!malum::pcie::nvme_enabled(true, 0u));
    return true;
}


static bool sd_card_detect() {
    using malum::sd::CardDetectDebounce;
    using T = CardDetectDebounce::Transition;
    /* Active-low gio_aon[5]: bit 5 clear => card present, bit 5 set => absent */
    CHECK(malum::sd::cd_pin_present(0u));
    CHECK(!malum::sd::cd_pin_present(1u << 5));
    CHECK(malum::sd::cd_pin_present(0xFFFFFFDFu));

    CardDetectDebounce cd{};
    CHECK(cd.sample(true) == T::None);
    CHECK(cd.initialized && cd.present);
    /* Single-sample glitch must not flip state */
    CHECK(cd.sample(false) == T::None);
    CHECK(cd.present);
    CHECK(cd.sample(true) == T::None);
    CHECK(cd.present);
    /* Two consecutive absent samples confirm removal */
    CHECK(cd.sample(false) == T::None);
    CHECK(cd.sample(false) == T::Removed);
    CHECK(!cd.present);
    CHECK(cd.sample(false) == T::None);
    /* Two consecutive present samples confirm insertion */
    CHECK(cd.sample(true) == T::None);
    CHECK(cd.sample(true) == T::Inserted);
    CHECK(cd.present);
    return true;
}

static bool link_registry_props() {
    const auto down = malum::link::registry_link_props(false, 1000u);
    CHECK(down.status == 1ULL);
    CHECK(down.speed_bps == 0ULL);

    const auto up1g = malum::link::registry_link_props(true, 1000u);
    CHECK(up1g.status == 3ULL);
    CHECK(up1g.speed_bps == 1000000000ULL);

    const auto up100m = malum::link::registry_link_props(true, 100u);
    CHECK(up100m.status == 3ULL);
    CHECK(up100m.speed_bps == 100000000ULL);

    const auto up10m = malum::link::registry_link_props(true, 10u);
    CHECK(up10m.status == 3ULL);
    CHECK(up10m.speed_bps == 10000000ULL);
    return true;
}

static bool gencmd_framing() {
    uint32_t req[malum::board::kGencmdWords]{};
    CHECK(!malum::board::build_gencmd_request(nullptr, req));
    char too_long[malum::board::kGencmdMaxString + 1u];
    std::memset(too_long, 'x', sizeof(too_long) - 1u);
    too_long[sizeof(too_long) - 1u] = '\0';
    CHECK(!malum::board::build_gencmd_request(too_long, req));
    too_long[malum::board::kGencmdMaxString - 1u] = '\0';
    CHECK(malum::board::build_gencmd_request(too_long, req));

    CHECK(malum::board::build_gencmd_request("pmic_read_adc", req));
    CHECK(req[0] == malum::board::kGencmdWords * 4u);
    CHECK(req[2] == malum::board::kTagGetGencmdResult);
    /* Value buffer must cover status (4 B) + string[1024] = 1028 B so the end tag sits at req[262]. */
    CHECK(req[3] == malum::board::kGencmdMaxString + 4u);
    CHECK(5u + req[3] / 4u == malum::board::kGencmdWords - 1u);
    CHECK(req[5u + req[3] / 4u] == 0u);
    CHECK(std::strcmp(reinterpret_cast<const char *>(&req[6]), "pmic_read_adc") == 0);

    /* Simulate firmware reply filling bytes 0..1022 (including req[261], which was previously truncated). */
    req[4] = 0x80000000u | malum::board::kGencmdValueBytes;
    req[5] = 0u;
    auto *str = reinterpret_cast<char *>(&req[6]);
    std::memset(str, 'A', malum::board::kGencmdMaxString - 1u);
    str[1020] = 'X';
    str[1021] = 'Y';
    str[1022] = 'Z';
    str[1023] = '\0';

    char out[malum::board::kGencmdMaxString]{};
    uint32_t status = 99u;
    CHECK(malum::board::parse_gencmd_reply(req, out, sizeof(out), &status));
    CHECK(status == 0u);
    CHECK(std::strlen(out) == malum::board::kGencmdMaxString - 1u);
    CHECK(out[1020] == 'X' && out[1021] == 'Y' && out[1022] == 'Z');

    /* Reject legacy-buggy value-buffer size (1024 instead of 1028) and short/unacked replies. */
    uint32_t bad_size[malum::board::kGencmdWords];
    std::memcpy(bad_size, req, sizeof(req));
    bad_size[3] = malum::board::kGencmdMaxString;
    CHECK(!malum::board::parse_gencmd_reply(bad_size, out, sizeof(out), &status));

    uint32_t bad_len[malum::board::kGencmdWords];
    std::memcpy(bad_len, req, sizeof(req));
    bad_len[4] = 0x80000000u | 2u;
    CHECK(!malum::board::parse_gencmd_reply(bad_len, out, sizeof(out), &status));
    return true;
}

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    if (!std::strcmp(argv[1], "serial_words")) return serial_words() ? 0 : 1;
    if (!std::strcmp(argv[1], "tag_reply")) return tag_reply() ? 0 : 1;
    if (!std::strcmp(argv[1], "reply_validation")) return reply_validation() ? 0 : 1;
    if (!std::strcmp(argv[1], "measured_reply")) return measured_reply() ? 0 : 1;
    if (!std::strcmp(argv[1], "throttle_transitions")) return throttle_transitions() ? 0 : 1;
    if (!std::strcmp(argv[1], "throttle_history")) return throttle_history() ? 0 : 1;
    if (!std::strcmp(argv[1], "fan_rpm")) return fan_rpm() ? 0 : 1;
    if (!std::strcmp(argv[1], "fan_stall_status")) return fan_stall_status() ? 0 : 1;
    if (!std::strcmp(argv[1], "status_cache")) return status_cache() ? 0 : 1;
    if (!std::strcmp(argv[1], "led_modes")) return led_modes() ? 0 : 1;
    if (!std::strcmp(argv[1], "led_mux")) return led_mux() ? 0 : 1;
    if (!std::strcmp(argv[1], "led_pulses")) return led_pulses() ? 0 : 1;
    if (!std::strcmp(argv[1], "led_wrap")) return led_wrap() ? 0 : 1;
    if (!std::strcmp(argv[1], "rtc_reply")) return rtc_reply() ? 0 : 1;
    if (!std::strcmp(argv[1], "rtc_write_limiter")) return rtc_write_limiter() ? 0 : 1;
    if (!std::strcmp(argv[1], "charge_opt_in")) return charge_opt_in() ? 0 : 1;
    if (!std::strcmp(argv[1], "charge_invalid")) return charge_invalid() ? 0 : 1;
    if (!std::strcmp(argv[1], "charge_clamp")) return charge_clamp() ? 0 : 1;
    if (!std::strcmp(argv[1], "charge_no_write")) return charge_no_write() ? 0 : 1;
    if (!std::strcmp(argv[1], "battery_low")) return battery_low() ? 0 : 1;
    if (!std::strcmp(argv[1], "rtc_property_policy")) return rtc_property_policy() ? 0 : 1;
    if (!std::strcmp(argv[1], "rtc_far_ahead_is_invalid")) return rtc_far_ahead_is_invalid() ? 0 : 1;
    if (!std::strcmp(argv[1], "rtc_jump_guard")) return rtc_jump_guard() ? 0 : 1;
    if (!std::strcmp(argv[1], "nvme_smart_decode")) return nvme_smart_decode() ? 0 : 1;
    if (!std::strcmp(argv[1], "nvme_smart_refresh")) return nvme_smart_refresh() ? 0 : 1;
    if (!std::strcmp(argv[1], "sd_cid_decode")) return sd_cid_decode() ? 0 : 1;
    if (!std::strcmp(argv[1], "sd_reader_info")) return sd_reader_info() ? 0 : 1;
    if (!std::strcmp(argv[1], "sd_card_detect")) return sd_card_detect() ? 0 : 1;
    if (!std::strcmp(argv[1], "battery_unread")) return battery_unread() ? 0 : 1;
    if (!std::strcmp(argv[1], "link_transitions")) return link_transitions() ? 0 : 1;
    if (!std::strcmp(argv[1], "link_mdio_fault")) return link_mdio_fault() ? 0 : 1;
    if (!std::strcmp(argv[1], "link_registry_props")) return link_registry_props() ? 0 : 1;
    if (!std::strcmp(argv[1], "gencmd_framing")) return gencmd_framing() ? 0 : 1;
    return 2;
}
