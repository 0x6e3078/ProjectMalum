/* Host tests for core/kext/radio_policy.hpp. */
#include "radio_policy.hpp"

#include <cassert>
#include <cstring>

using namespace malum::radio;

static WifiMode mode(const char *text) {
    char arg[kWifiArgBytes]{};
    std::strncpy(arg, text, sizeof(arg) - 1);
    return wifi_mode(true, arg);
}

int main() {
    const char none[kWifiArgBytes]{};
    assert(wifi_mode(false, none) == WifiMode::Auto);
    assert(mode("native") == WifiMode::Native);
    assert(mode("legacy") == WifiMode::Legacy && mode("cli") == WifiMode::Legacy);
    assert(mode("off") == WifiMode::Off);
    assert(wifi_mode(true, none) == WifiMode::Off); // malum_wifi=0 is stored as a zero integer
    const char one[kWifiArgBytes]{1};
    assert(wifi_mode(true, one) == WifiMode::Auto); // malum_wifi=1, or the bare word
    assert(mode("nativ") == WifiMode::Auto && mode("natives") == WifiMode::Auto &&
           mode("offf") == WifiMode::Auto);

    assert(bluetooth_wanted(false, 0) && bluetooth_wanted(true, 1) && !bluetooth_wanted(true, 0));

    // Three restarts in a row, then none.
    RestartBudget b;
    b.came_up(1000);
    assert(b.take(2000) && b.take(3000) && b.take(4000) && b.used() == 3);
    assert(!b.take(5000) && !b.take(6000));

    // A radio that stayed up for a minute gets a fresh budget; one that keeps dying does not.
    RestartBudget c;
    uint64_t now = 0;
    c.came_up(now);
    for (int i = 0; i < 20; ++i) {
        now += RestartBudget::kHealthyUs;
        assert(c.take(now) && c.used() == 1);
        c.came_up(now);
    }
    unsigned granted = 0;
    for (int i = 0; i < 20; ++i) {
        now += RestartBudget::kHealthyUs / 2;
        granted += c.take(now);
        c.came_up(now);
    }
    assert(granted == RestartBudget::kMaxRestarts - 1);
    return 0;
}
