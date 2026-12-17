#pragma once
/* Raspberry Pi 5 (BCM2712) HDMI Display / IOBootFramebuffer bring-up. */

#include <stddef.h>
#include <stdint.h>
#include "display_transfer.hpp"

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

struct BootHdmiScanout {
    FramebufferDesc fb;
    uint32_t firmware_index;
    uint32_t firmware_id;
};

/* Boot snapshot indexed by HDMI port. The capture precedes firmware
 * reconfiguration and cannot be used as a live framebuffer lease. */
bool boot_hdmi_scanout(uint32_t port, BootHdmiScanout &out) noexcept;

// WindowServer negotiates the display-directed hardware present path on its V3D connection.
int32_t enable_dual_presentation(void *task, uintptr_t owner) noexcept;
bool owns_dual_presentation(void *task, uintptr_t owner) noexcept;
void release_dual_presentation(uintptr_t owner) noexcept;

bool register_display() noexcept;
/* Consistent copy of the scanout framebuffer; returns its generation, which changes whenever an
 * HDMI hot-plug moves the framebuffer or changes its size (the V3D client then maps it again). */
uint32_t fb_snapshot(FramebufferDesc &out) noexcept;

/* Tear-free scanout (two framebuffers flipped at frame start on the HVS6 display list). */
enum class ScanoutResult : uint32_t { kOk = 0, kUnavailable, kBusy, kBadState };
// Primary output only. Observations are collected on normal buffer reuse,
// so the final outstanding flip may have no observation yet.
struct PresentationStats {
    uint64_t rejected, copies, failures, expired, superseded;
    uint64_t early, early_superseded, other_held;
    RejectionStats rejection;
};

struct ScanoutStats {
    uint64_t armed, confirmed, uncertain;
    PresentationStats presentation;

    // One outstanding primary flip at most. Cursor-only list changes and
    // resets with no outstanding flip must not advance any counter.
    void settle(bool observed = false) noexcept {
        if (armed == confirmed + uncertain) return;
        if (observed)
            ++confirmed;
        else
            ++uncertain;
    }

    void arm() noexcept {
        settle();
        ++armed;
    }
};
ScanoutStats primary_scanout_stats() noexcept;

struct ScanoutBuffer {
    uint32_t index; /* buffer to render the next frame into (not scanned out) */
    uint32_t front; /* buffer scanned out */
    uint64_t phys;  /* physical address of `index` */
    uint32_t size;  /* stride * height */
};
/* Waits (up to timeout_us) until the previous flip has been taken over by the display. */
ScanoutResult scanout_acquire(uintptr_t owner, uint64_t timeout_us, ScanoutBuffer &out) noexcept;
/* Shows buffer `index` from the next frame start on. */
ScanoutResult scanout_flip(uintptr_t owner, uint32_t index, uint32_t *out_frame) noexcept;
/* Owner closed: its last frame goes back to buffer 0, which is scanned out again. */
void scanout_release(uintptr_t owner) noexcept;
/* draw a surface's picture straight into the back buffer; its swap then only flips */
ScanoutResult direct_acquire(void *task, uintptr_t owner, uint32_t sid, uint32_t width, uint32_t height,
                             uint32_t pitch, ScanoutBuffer &out, bool &lost) noexcept;
void direct_forget(uint32_t sid) noexcept;
bool direct_finish(void *task, uintptr_t owner, uint32_t sid, uint32_t index, bool drawn,
                   uint64_t seqno) noexcept;
/* the GPU queue: job 'seqno' is over. A picture swapped before that is shown now. */
void direct_job_done(uint64_t seqno, bool ok) noexcept;
// Retain the current backing under fb_lock. For GPU mappings the requested
// physical span must still belong to the plane acquired before the mode change.
IOMemoryDescriptor *retain_scanout_memory(uint32_t index, bool &dram, uint64_t base = 0,
                                          size_t bytes = 0) noexcept;

}  // namespace ravyn::display
