// Run one board policy case per host unittest, with checks enabled under NDEBUG.
#include "board_info.hpp"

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

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    if (!std::strcmp(argv[1], "serial_words")) return serial_words() ? 0 : 1;
    if (!std::strcmp(argv[1], "tag_reply")) return tag_reply() ? 0 : 1;
    if (!std::strcmp(argv[1], "throttle_transitions")) return throttle_transitions() ? 0 : 1;
    if (!std::strcmp(argv[1], "throttle_history")) return throttle_history() ? 0 : 1;
    return 2;
}
