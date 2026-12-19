#pragma once

#include "board_info.hpp"
#include "vc_mailbox.hpp"

namespace ravyn {
struct OSObject;
}

namespace ravyn::status {

struct Stages {
    bool mailbox, rtc, sd, led, nvme, v3d, accelerator, display, ethernet, fan, apple_usb, usb, wifi,
        bluetooth, power_button, smc, header;
    uint32_t boot_init_ms;
};

bool publish(const Stages &stages) noexcept;
void update(bool temp_ok, uint32_t millic, bool throttle_ok, const board::Throttle &throttle, bool thermal,
            const fan::Sample &fan) noexcept;
bool update_pmic(const char *pmic_text) noexcept;
/* Set one property on the status service. False before publish() or when the registry refuses it. */
bool set_object(const char *key, OSObject *value) noexcept;

} // namespace ravyn::status
