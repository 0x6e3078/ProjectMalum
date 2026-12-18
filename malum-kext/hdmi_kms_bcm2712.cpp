// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Project Malum contributors
//
// Placeholder for the BCM2712 HDMI mode-setting engine.
//
// The previous implementation was derived from the Linux vc4 HDMI driver
// (GPL-2.0) and cannot ship in this MIT tree. A clean-room replacement is
// being written from a functional specification. Until it lands, mode setting
// is reported as unsupported and every output keeps the mode the firmware set,
// which display_bcm2712.cpp already handles as fixed timing.

#include "hdmi_kms_bcm2712.hpp"

namespace ravyn::hdmi_kms {

bool is_supported() noexcept { return false; }

void disable_port(uint32_t) noexcept {}

bool set_mode(uint32_t, const mbox::EdidTiming &, uint64_t, uint32_t, uint32_t, bool, bool,
              ModeSetResult &out) noexcept {
    out = ModeSetResult{};
    return false;
}

} // namespace ravyn::hdmi_kms
