#pragma once
#include "display_scanout.hpp"

namespace ravyn::display::scanout {

// Legacy three-plane request. The routed 26B131 format uses different
// offsets and must never be decoded as a software frame.
struct SoftwareFrame {
    struct Plane {
        uint32_t slot, surface;
        Rect crop, destination;
    };

    Plane planes[3]{};
    unsigned count = 0;
    uint32_t background;
    bool painted = false;

    SoftwareFrame(const uint32_t *words, uint32_t bytes, uint32_t previous) noexcept : background(previous) {
        if (!words || bytes < 0x108 || bytes == 0x6e0) return;
        const auto updates = words[0xd8 / 4];
        const auto disabled = words[0xdc / 4];
        if (updates & (1u << 31)) background = words[0xe0 / 4];

        // Mode 8 can set both flags for the sole populated base plane.
        const bool base_only = words[0x104 / 4] == 8 && updates == 1 && disabled == 1;
        const auto mask = base_only ? 1u : updates & ~disabled;
        auto rect = [words](unsigned offset) {
            const auto *v = words + offset / 4;
            return Rect{int32_t(v[0]), int32_t(v[1]), int32_t(v[2]), int32_t(v[3])};
        };
        for (unsigned slot = 0; slot < 3; ++slot) {
            const auto id = words[0x54 / 4 + slot];
            if (id && (mask & (1u << slot)))
                planes[count++] = {slot, id, rect(0x60 + slot * 16), rect(0xa8 + slot * 16)};
        }
    }

    // Only the first successful plane initializes the background. Rejected
    // geometry must neither clear old pixels nor authorize a page flip.
    bool paint(Canvas target, const Plane &plane, Image image) noexcept {
        auto extent = [](Rect r, uint32_t width, uint32_t height) {
            return r.width && r.height ? r : Rect{0, 0, int32_t(width), int32_t(height)};
        };
        if (!target.draw(image, extent(plane.crop, image.width, image.height),
                         extent(plane.destination, target.width, target.height), !painted,
                         painted ? nullptr : &background))
            return false;
        painted = true;
        return true;
    }
};

} // namespace ravyn::display::scanout
