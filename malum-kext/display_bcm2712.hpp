#pragma once
/* Clean-room Raspberry Pi 5 (BCM2712) HDMI Display / IOBootFramebuffer bring-up. */

#include <stdint.h>

namespace ravyn {
struct IOMemoryDescriptor;
}

namespace ravyn::display {

struct FramebufferDesc {
    uint64_t phys_addr;
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint32_t size;
};

bool register_display() noexcept;
const FramebufferDesc &active_fb() noexcept;
IOMemoryDescriptor *retain_fb_memory() noexcept;
void update_ethernet_stub_link(bool up, uint32_t speed_mbps) noexcept;

}  // namespace ravyn::display
