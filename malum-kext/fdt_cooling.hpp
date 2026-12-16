#pragma once
/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission. */

#include "firmware_fdt.hpp"

namespace ravyn::firmware::cooling {

enum class Route : uint8_t { Unknown, Disabled, Other, Connector };

struct Step {
    uint32_t enter, hysteresis, level;
};

struct Config {
    Route route;
    bool tach, valid;
    Step steps[4];
    uint32_t period_ns, poll_ms, critical;
};

// Resolve only the topology present in the supported Pi 5 and CM5 IO trees.
// A disabled node means the OS has no connector to manage. It cannot prove
// whether a passive heatsink, external fan or no cooler is installed.
inline Config discover(Tree tree) noexcept {
    constexpr auto fan = "/cooling_fan";
    constexpr auto pwm = "/axi/pcie@1000120000/rp1/pwm@9c000";
    constexpr auto pin = "/axi/pcie@1000120000/rp1/gpio@d0000/rp1_pwm1_gpio45";
    constexpr auto clocks = "/axi/pcie@1000120000/rp1/clocks@18000";
    constexpr auto zone = "/thermal-zones/cpu-thermal";
    Config c{};
    if (!tree.get(fan, "compatible").bytes) return c;
    if (!tree.enabled(fan)) {
        if (text(tree.get(fan, "status"), "disabled")) c.route = Route::Disabled;
        return c;
    }
    c.route = Route::Other;
    const auto ctl = tree.ph(pwm), mux = tree.ph(pin), clock = tree.ph(clocks);
    if (!ctl || !mux || !clock || !tree.enabled(pwm) || !tree.enabled(pin) || !tree.enabled(clocks) ||
        !tree.enabled("/axi/pcie@1000120000/rp1") || !tree.enabled("/axi/pcie@1000120000") ||
        !tree.enabled("/axi/pcie@1000120000/rp1/gpio@d0000") ||
        !text(tree.get(fan, "compatible"), "pwm-fan") ||
        !text(tree.get(pwm, "compatible"), "raspberrypi,rp1-pwm") ||
        !cells(tree.get(pwm, "reg"), {0xc0u, 0x4009c000u, 0u, 256u}) ||
        !cells(tree.get(pwm, "#pwm-cells"), {3u}) || !cells(tree.get(pwm, "pinctrl-0"), {mux}) ||
        !text(tree.get(pin, "pins"), "gpio45") || !text(tree.get(pin, "function"), "pwm1") ||
        !cells(tree.get(pwm, "clocks"), {clock, 18u}) ||
        !cells(tree.get(pwm, "assigned-clock-rates"), {50000000u}) ||
        !cells(tree.get(fan, "pwms"), {ctl, 3u, 41566u, 1u}))
        return c;

    c.route = Route::Connector;
    c.period_ns = load_be32(tree.get(fan, "pwms").bytes + 8);
    c.tach = cells(tree.get(fan, "rpm-regmap"), {ctl}) && cells(tree.get(fan, "rpm-offset"), {0x3cu}) &&
             !tree.get(fan, "interrupts").bytes && !tree.get(fan, "interrupts-extended").bytes;
    const auto id = tree.ph(fan);
    const auto levels = tree.get(fan, "cooling-levels");
    if (!id || !tree.enabled(zone) || !cells(tree.get(fan, "#cooling-cells"), {2u}) || levels.size != 20u ||
        load_be32(levels.bytes) != 0u)
        return c;
    auto number = [tree](const char *node, const char *prop) {
        const auto v = tree.get(node, prop);
        return v.size == 4u ? load_be32(v.bytes) : UINT32_MAX;
    };
    c.poll_ms = number(zone, "polling-delay");
    c.critical = number("/thermal-zones/cpu-thermal/trips/cpu-crit", "temperature");
    if (c.poll_ms != 1000u || !c.critical || c.critical > 125000u ||
        !text(tree.get("/thermal-zones/cpu-thermal/trips/cpu-crit", "type"), "critical"))
        return c;

    constexpr const char *trips[] = {
        "/thermal-zones/cpu-thermal/trips/cpu-tepid",
        "/thermal-zones/cpu-thermal/trips/cpu-warm",
        "/thermal-zones/cpu-thermal/trips/cpu-hot",
        "/thermal-zones/cpu-thermal/trips/cpu-vhot",
    };
    constexpr const char *maps[] = {
        "/thermal-zones/cpu-thermal/cooling-maps/tepid",
        "/thermal-zones/cpu-thermal/cooling-maps/warm",
        "/thermal-zones/cpu-thermal/cooling-maps/hot",
        "/thermal-zones/cpu-thermal/cooling-maps/vhot",
    };
    for (unsigned i = 0; i < 4; ++i) {
        const auto trip = tree.ph(trips[i]);
        if (!trip || !tree.enabled(trips[i]) || !tree.enabled(maps[i]) ||
            !text(tree.get(trips[i], "type"), "active") || !cells(tree.get(maps[i], "trip"), {trip}) ||
            !cells(tree.get(maps[i], "cooling-device"), {id, i + 1, i + 1}))
            return c;
        auto &step = c.steps[i];
        step = {number(trips[i], "temperature"), number(trips[i], "hysteresis"),
                load_be32(levels.bytes + 4 * (i + 1))};
        if (step.enter >= c.critical || step.hysteresis > step.enter || step.level > 255u ||
            (i && (step.enter < c.steps[i - 1].enter || step.level < c.steps[i - 1].level)))
            return c;
    }
    c.valid = true;
    return c;
}

} // namespace ravyn::firmware::cooling
