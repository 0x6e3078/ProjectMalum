// Run one board policy case per host unittest, with checks enabled under NDEBUG.
#include "board_info.hpp"
#include "fan_control.hpp"

#include <cstdio>
#include <cstring>

using namespace ravyn;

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

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    if (!std::strcmp(argv[1], "serial_words")) return serial_words() ? 0 : 1;
    if (!std::strcmp(argv[1], "tag_reply")) return tag_reply() ? 0 : 1;
    if (!std::strcmp(argv[1], "measured_reply")) return measured_reply() ? 0 : 1;
    if (!std::strcmp(argv[1], "throttle_transitions")) return throttle_transitions() ? 0 : 1;
    if (!std::strcmp(argv[1], "throttle_history")) return throttle_history() ? 0 : 1;
    if (!std::strcmp(argv[1], "fan_rpm")) return fan_rpm() ? 0 : 1;
    if (!std::strcmp(argv[1], "fan_stall_status")) return fan_stall_status() ? 0 : 1;
    if (!std::strcmp(argv[1], "status_cache")) return status_cache() ? 0 : 1;
    return 2;
}
