#pragma once
/* Raspberry Pi 5 (BCM2712) HDMI Display / IOBootFramebuffer bring-up. */

#include <stddef.h>
#include <stdint.h>
#include "display_transfer.hpp"

namespace malum {
struct IOMemoryDescriptor;
}

struct addon_scanout;

namespace malum::display {

struct FramebufferDesc {
    uint64_t phys_addr;
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint32_t size;
    uint32_t hdr_white = 0u; /* scanned out as HDR10 with this many nits for white, 0 for SDR */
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
bool hdr_wanted() noexcept; /* malum_hdr, whether or not a display shows it. Set before macOS's processes start */
/* Consistent copy of the scanout framebuffer; returns its generation, which changes whenever an
 * HDMI hot-plug moves the framebuffer or changes its size (the V3D client then maps it again). */
uint32_t fb_snapshot(FramebufferDesc &out, uint32_t display = 0u) noexcept;

/* Tear-free scanout (two framebuffers flipped at frame start on the HVS6 display list). */
enum class ScanoutResult : uint32_t { kOk = 0, kUnavailable, kBusy, kBadState };
// One output. Observations are collected on normal buffer reuse,
// so the final outstanding flip may have no observation yet.
struct PresentationStats {
    uint64_t rejected, copies, failures, expired, superseded;
    uint64_t early, early_superseded, other_held;
    RejectionStats rejection;
};

// WindowServer's direct path: its driver draws a picture into a scanout buffer, then swaps.
struct DirectStats {
    uint64_t frames;    // pictures flipped to
    uint64_t encode_us; // buffer handed out -> picture handed over (the driver's CPU work)
    uint64_t gpu_us;    // picture handed over -> flip armed (waiting for its GPU job)
};

// How long something WindowServer waits for took. Updated without a lock: each total stands alone.
struct CallTimes {
    uint64_t calls, total_us, over_1ms, over_8ms;

    __attribute__((noinline)) void add(uint64_t us) noexcept {
        const uint64_t more[4] = {1ULL, us, us >= 1000ULL, us >= 8000ULL};
        uint64_t *const totals[4] = {&calls, &total_us, &over_1ms, &over_8ms};
        for (unsigned i = 0; i < 4u; ++i)
            __atomic_fetch_add(totals[i], more[i], __ATOMIC_RELAXED);
    }
};

// Every client and display together.
struct SwapTimes {
    CallTimes cursor; // SwapBegin entered -> list with the new pointer armed
    CallTimes submit; // the whole SwapSubmit call
    CallTimes lock;   // SwapBegin and SwapSubmit waiting for the client's lock
};

struct ScanoutStats {
    uint64_t armed, confirmed, uncertain;
    uint64_t replaced; // flips replaced by a newer flip before the HVS was seen taking them
    uint64_t gaps[4];  // flips armed 0, 1, 2 and 3 or more frame starts after the previous flip
    uint64_t waits;    // acquires that found every buffer busy
    uint64_t wait_us;  // time those acquires waited
    uint32_t buffers;  // scanout buffers in use
    DirectStats direct;
    PresentationStats presentation;

    // One outstanding flip at most. Cursor-only list changes and
    // resets with no outstanding flip must not advance any counter.
    void settle(bool observed = false) noexcept {
        if (armed == confirmed + uncertain + replaced) return;
        if (observed)
            ++confirmed;
        else
            ++uncertain;
    }

    // The outstanding flip will never be shown: a newer one took its place in the armed list.
    void replace() noexcept {
        if (armed != confirmed + uncertain + replaced) ++replaced;
    }

    void arm() noexcept {
        settle();
        ++armed;
    }

    // `frames`: frame starts since the previous flip (UINT32_MAX: unknown, or a long time).
    void gap(uint32_t frames) noexcept { ++gaps[frames < 3u ? frames : 3u]; }
};
ScanoutStats scanout_stats(uint32_t display) noexcept;
// Notices to WindowServer about swaps on the screen, both displays together.
struct NoticeStats {
    uint64_t sent;    // delivered to the client's port
    uint64_t dropped; // refused by the port (its queue is full), or never made because too many swaps waited
    uint64_t rough;   // sent, but the frame start was known to no better than a sixteenth of a frame
    uint64_t clients[2]; // who asks for them, on the first and the second display
};
NoticeStats notice_stats() noexcept;
SwapTimes swap_times() noexcept;

struct ScanoutBuffer {
    uint32_t index;          /* buffer to render the next frame into (not scanned out) */
    uint32_t front;          /* buffer scanned out */
    uint64_t phys;           /* physical address of `index` */
    uint32_t size;           /* stride * height */
    uint32_t hdr_white = 0u; /* as in FramebufferDesc: holds 10-bit PQ pixels when not 0 */
};
/* A buffer the display does not read. With two buffers that means waiting (up to timeout_us) until the
 * previous flip has been taken over; with three or four, normally none. `buffers` is how many buffers the
 * client can map (indices 0 .. buffers-1, memory types MALUM_FB_PRIMARY + index). */
ScanoutResult scanout_acquire(uintptr_t owner, uint64_t timeout_us, ScanoutBuffer &out,
                              uint32_t buffers = 2u) noexcept;
/* Shows buffer `index` from the next frame start on. */
ScanoutResult scanout_flip(uintptr_t owner, uint32_t index, uint32_t *out_frame) noexcept;
/* Owner closed: its last frame goes back to buffer 0, which is scanned out again. */
void scanout_release(uintptr_t owner) noexcept;
/* The display (0 or 1) that a surface's next picture goes to. 2: not known, it cannot be drawn directly. */
uint32_t direct_display(void *task, uintptr_t owner, uint32_t sid) noexcept;
/* draw a surface's picture straight into that display's back buffer; its swap then only flips */
ScanoutResult direct_acquire(void *task, uintptr_t owner, uint32_t display, uint32_t sid, uint32_t width,
                             uint32_t height, uint32_t pitch, ScanoutBuffer &out, bool &lost,
                             uint32_t buffers = 2u) noexcept;
void direct_forget(uint32_t sid) noexcept;
bool direct_finish(void *task, uintptr_t owner, uint32_t display, uint32_t sid, uint32_t index, bool drawn,
                   uint64_t seqno) noexcept;
/* the GPU queue: job 'seqno' is over. A picture swapped before that is shown now. */
void direct_job_done(uint64_t seqno, bool ok) noexcept;
// Retain the current backing under fb_lock. For GPU mappings the requested
// physical span must still belong to the plane acquired before the mode change.
IOMemoryDescriptor *retain_scanout_memory(uint32_t display, uint32_t index, bool &dram, uint64_t base = 0,
                                          size_t bytes = 0) noexcept;

/* For add-ons (addon_slot.h), the first display only. The newest picture and the cursor on it, also without a monitor;
 * false when there is none to describe. While an add-on asks at least every 30 s, macOS keeps the display and draws it
 * without a monitor too. */
bool addon_view(addon_scanout &out) noexcept;
/* The hidden one of buffers 0 and 1, shown with addon_flip() and given up with scanout_release(). Never waits for
 * the display. kUnavailable: no monitor; kBadState: the last flip is still pending; kBusy: there is no second buffer,
 * WindowServer or another client uses it, or owner is 0. */
ScanoutResult addon_target(uintptr_t owner, addon_scanout &out) noexcept;
/* Shows the buffer that addon_target() handed out last, and no other. */
ScanoutResult addon_flip(uintptr_t owner, uint32_t index) noexcept;

} // namespace malum::display
