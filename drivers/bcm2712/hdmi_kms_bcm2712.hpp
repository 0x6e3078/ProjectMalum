#pragma once
/* BCM2712 (VC6 C0/D0) HDMI0/HDMI1 mode-setting interface (clean-room implementation, see docs/CLEANROOM-HDMI.md).
 * Programs HDMI PHY/PLL (25–600 MHz), SCDC HDMI 2.0 scrambling (>340 MHz),
 * PixelValve0/1, HVS6 COB/channel/dlist, CSC, and AVI InfoFrame directly
 * from EDID/CVT-RB timings without VideoCore legacy 1080p mailbox limits. */

#include <stdint.h>
#include "vc_mailbox.hpp"

namespace malum::hdmi_kms {

struct ModeSetResult {
    bool ok;
    bool hvs_d0;
    uint32_t vco_div;
    uint32_t rm_offset;
    uint32_t pclk_hz;
    uint32_t hvs_ctrl0;
    uint32_t hvs_primary[8];
    /* The link's rate, and what the HDMI core says about the color depth once the output runs */
    uint32_t link_hz, deep_color, gcp_config, gcp_word;
};

/* Returns true if BCM2712 VC6 HVS (C0=0x53 or D0=0x54) is present and pi5_kms != 0. */
bool is_supported() noexcept;

/* Cleanly disable PixelValve, HDMI PHY/SCDC, and HVS6 channel for `port` (0 or 1). */
void disable_port(uint32_t port) noexcept;

/* Program HDMI port (0 or 1), PixelValve (0 or 1), and HVS6 channel (0 or 1)
 * to drive `timing` directly from linear BGRA8888 framebuffer at `fb_pa`/`fb_stride`.
 * Writes the HVS6 primary plane descriptor into `out.hvs_primary` and arms `dlist_slot`. */
/* accepted(arg) runs once the arguments have passed, before the old output stops */
bool set_mode(uint32_t port, const mbox::EdidTiming &timing, uint64_t fb_pa, uint32_t fb_stride,
              uint32_t dlist_slot, bool is_hdmi, bool scdc_supported, ModeSetResult &out,
              void (*accepted)(void *) noexcept = nullptr, void *arg = nullptr) noexcept;

} // namespace malum::hdmi_kms
