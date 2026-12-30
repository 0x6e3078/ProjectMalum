// SPDX-License-Identifier: MIT
#include "rk3588_display.hpp"
#include "hdptx_rk3588.hpp"
#include "irq_kernel.hpp"
#include "malum_platform.hpp"
#include "platform_helpers.hpp"
#include "rk3588_hdmi_hw.hpp"
#include "rk3588_scanout.hpp"
#include "rk3588_iomfb.hpp"

namespace malum::rk3588_hdmi {
namespace {

struct Regs : MmioRegion {
    uint32_t read(uint32_t address) const noexcept { return rd32(address); }
    void write(uint32_t address, uint32_t value) const noexcept { wr32(address, value); }
    void delay_us(uint32_t us) const noexcept { kpi_IODelay(us); }
};

constexpr uint32_t pa = platform::kScanoutPhys;
Regs pmu, cru, ioc, sys, grf, vo, tx, vop;
Regs phy, pmu1cru;
// On a timeout start() shuts down before returning. Preserve the last sample
// from its poll, since STATUS0 after reset can no longer explain the failure.
struct PhyGrf : Regs {
    uint32_t last;
    uint32_t read(uint32_t offset) noexcept {
        const auto value = rd32(offset);
        if (offset == rk3588_hdptx::kGrfStatus0) last = value;
        return value;
    }
};
PhyGrf phy_grf;
rk3588_hdptx::HdptxPhy<Regs, PhyGrf> transmitter() noexcept {
    return {phy, phy_grf, cru, pmu1cru};
}
IOLock *lock;
IOService *nub;
uint8_t *banks;
Scanout output{};
KernelWait edge_lock{};
bool live, stopping, bars, asleep;
Hotplug hpd;
bool copy_timed;
uint64_t edges, after_load, shown_time; // the first frame start after the last load()
unsigned pointer_front;
bool pointer_pending, console, desktop_owned;
constexpr unsigned kPointerBytes = 4 * kSide * kSide;
uint32_t *pointer_image; // the last one drawn, in cached memory
bool pointer_dirty;      // not in a bank yet
uint32_t pointer_at;
PointerSource pointer_source;
PE_Video text{};

// pexpert/pexpert.h, PE_Video and kPETextScreen / kPEReleaseScreen. Retire
// the console before either bank becomes a compositor back buffer.
bool set_text(bool show) noexcept {
    auto *platform = kpi_IOService_getPlatform();
    if (!platform) return false;
    text.v_baseAddr = pa;
    text.v_rowBytes = kStride;
    text.v_width = kMode.width;
    text.v_height = kMode.height;
    text.v_depth = 32;
    text.v_display = 2;
    text.v_length = kFrameBytes;
    text.v_scale = 1;
    if (kpi_IOPlatformExpert_setConsoleInfo(platform, &text, show ? 3 : 5) != kIOReturnSuccess) return false;
    console = show;
    return true;
}
static_assert(pa + 2 * kBankBytes == platform::kFirmwareFdtPhys);

bool map_registers() noexcept {
    // RK3588 TRM Part 1 pp.16-19. Mapping an unpowered block is safe. Access waits for BISR.
    using namespace rk3588_hdptx;
    return phy.map(kHdptxPhy0Phys, 0x10000) && phy_grf.map(kHdptxPhy0GrfPhys, 0x4000) &&
           pmu1cru.map(kPmu1CruPhys, 0x10000) && sys.map(0xfd58c000, 0x4000) && ioc.map(0xfd5f8000, 0x1000) &&
           pmu.map(0xfd8d0000, 0x10000) && cru.map(kCruPhys, 0x8000) && grf.map(0xfd5a4000, 0x2000) &&
           vo.map(0xfd5a8000, 0x4000) && tx.map(0xfde80000, 0x20000) && vop.map(0xfdd90000, 0x10000);
}

bool map_banks() noexcept {
    if (banks) return true;
    // The VOP does not snoop, so CPU writes have to reach RAM: Normal write-through as GMAC, or uncached,
    // which is what the same request gives under the full desktop system.
    constexpr uint32_t bytes = 2 * kBankBytes, write_through = 0xb;
    auto *base = reinterpret_cast<uint8_t *>(kpi_io_map(pa, bytes, write_through, kVmProtReadWrite, 0));
    const uint32_t attribute = base ? memory_attribute(base) : 0;
    if ((attribute & 0xccu) != 0x88u && attribute != 0x44u) {
        klog("[RK3588-HDMI] scanout RAM has memory attribute %x\n", attribute);
        return false;
    }
    cpu_cache_clean_inv(base, bytes);
    mem_zero(base, bytes);
    banks = base;
    return true;
}

void frame_start(OSObject *, void *, IOService *, int) noexcept {
    const auto enabled = edge_lock.lock();
    if (vop.read(kFsStatus) & 1) {
        vop.write(kFsClear, masked(1, 1));
        if (edges == after_load) __atomic_store_n(&shown_time, kpi_mach_absolute_time(), __ATOMIC_RELAXED);
        __atomic_add_fetch(&edges, 1, __ATOMIC_RELEASE);
        edge_lock.wake(&edges);
    }
    edge_lock.unlock(enabled);
}

uint64_t frames() noexcept {
    return __atomic_load_n(&edges, __ATOMIC_ACQUIRE);
}

// Serialize with FS on other cores and drain any latched edge. At worst
// this loses a frame, never making the previous front writable one refresh too soon.
void load() noexcept {
    platform::dsb_oshst();
    const bool enabled = edge_lock.lock();
    vop.write(0, kLoad);
    vop.write(kFsClear, masked(1, 1));
    after_load = frames();
    edge_lock.unlock(enabled);
}

void await_edge(uint64_t seen) noexcept {
    const bool enabled = edge_lock.lock();
    const bool wait = frames() == seen && edge_lock.prepare(&edges, 20000);
    edge_lock.unlock(enabled);
    if (wait) edge_lock.block();
}

// Writes the last pointer image and its position, for the next load().
void commit_pointer() noexcept {
    if (pointer_dirty) {
        const unsigned off = (1 - pointer_front) * kBankBytes + kPointerOffset;
        mem_copy(banks + off, pointer_image, kPointerBytes);
        vop.write(kPointer + 0x14, pa + off);
        pointer_pending = true;
        pointer_dirty = false;
    }
    vop.write(kPointer + 0x28, pointer_at);
}

// Take note of a frame start that has picked up the last load(). In standby nothing is read from the banks.
void settle() noexcept {
    if (!asleep && frames() == after_load) return;
    if (asleep) __atomic_store_n(&shown_time, kpi_mach_absolute_time(), __ATOMIC_RELAXED);
    output.observe();
    if (pointer_pending) pointer_front ^= 1;
    pointer_pending = false;
    if (!pointer_dirty) return;
    commit_pointer();
    load();
}

enum class Until { desktop, pointer };

// Until the last change of that window is on the screen. Gives up the display lock while it sleeps, so that
// a pointer move never waits for a desktop flip. Callers check again what may have changed meanwhile.
bool wait_frame(Until until = Until::desktop) noexcept {
    const auto start = now_usec();
    const bool online = live;
    for (unsigned sleeps = 0;; ++sleeps) {
        settle();
        if (until == Until::desktop ? !output.pending : !pointer_pending) return true;
        const auto elapsed = now_usec() - start;
        if (!hpd.present(sys) || (until == Until::desktop ? !output.wait_for_frame(elapsed, sleeps)
                                                          : (sleeps >= 40 || elapsed >= 40000)))
            return false;
        // connect() waits before the display is live and keeps the lock.
        const auto seen = after_load;
        if (online) kpi_IOLockUnlock(lock);
        await_edge(seen);
        if (online) kpi_IOLockLock(lock);
        if (live != online) return false;
    }
}

// Never waits. While the last image is not on the screen yet, a new one and its position stay back until
// the next frame start. False if there is nothing to load now.
bool move_pointer(const Layer &pointer) noexcept {
    settle();
    if (pointer_source.keep(pointer))
        pointer_at = (uint32_t(pointer.to.y) << 16) | uint32_t(pointer.to.x);
    else
        pointer_at = draw_pointer(pointer_image, pointer, pointer_dirty);
    if (pointer_dirty && pointer_pending) return false;
    commit_pointer();
    return true;
}

// Follows up on a pointer image, so that the one that came after it is loaded without another move.
void pointer_worker(void *) noexcept {
    kpi_IOLockLock(lock);
    while (!stopping) {
        if (!live || !pointer_pending)
            kpi_IOLockSleep(lock, &pointer_pending, kThreadUnint);
        else if (!wait_frame(Until::pointer)) {
            // No frame start, or unplugged. Look again now and then.
            kpi_IOLockUnlock(lock);
            kpi_IOSleep(10);
            kpi_IOLockLock(lock);
        }
    }
    kpi_IOLockUnlock(lock);
    kpi_IOExitThread();
}

// The lock is held since wait_frame(), so the other bank is free.
bool flip() noexcept {
    output.pending = true;
    vop.write(kDesktop + 0x14, pa + (1 - output.front) * kBankBytes);
    load();
    return wait_frame();
}

void disable() noexcept {
    vop.write(kFsEnable, masked(1));
    vop.write(kFsClear, masked(1, 1));
    vop.write(kVp, kStandby);
    // Hold DMA and VP0 in reset before taking its pixel clock away (Part 1 p.192).
    cru.write(0xad0, masked(0x2300, 0x2300));
    transmitter().stop();
    live = asleep = false;
}

bool connect() noexcept {
    klog("[RK3588-HDMI] %s, enabling VO1 and VOP\n", hpd.seen ? "HPD high" : "no HPD, trying without it");
    const auto power = power_up(pmu, cru);
    if (power != Power::ready) {
        klog("[RK3588-HDMI] power failed at %u (parent=1 repair=2 idle=3)\n", static_cast<unsigned>(power));
        return false;
    }
    klog("[RK3588-HDMI] power, clocks and resets ready\n");
    route(vo, grf);
    const Edid result = read_edid(tx, sys, hpd);
    if (result == Edid::disconnected || !hpd.present(sys)) return false;
    if (result == Edid::advertised)
        klog("[RK3588-HDMI] EDID selects 1080p60\n");
    else {
        constexpr const char *reasons[] = {"advertised", "no VIC or DTD", "invalid",    "timeout",
                                           "NACK",       "unplugged",     "block limit"};
        klog("[RK3588-HDMI] EDID %s, using 1080p60 anyway\n", reasons[static_cast<unsigned>(result)]);
    }
    // Only the loader that checks both banks publishes disp0. Require it before
    // clearing any RAM, including when somebody repacks with an older loader.
    if (!nub) nub = take_interrupt("/arm-io/disp0", 0, frame_start, nullptr);
    if (!nub) {
        klog("[RK3588-HDMI] cannot register VOP interrupt 188\n");
        return false;
    }
    if (!map_banks()) {
        klog("[RK3588-HDMI] cannot map scanout RAM\n");
        return false;
    }
    using rk3588_hdptx::Error;
    phy_grf.last = 0;
    const auto err = transmitter().start(kMode.pclk_hz / 1000);
    const char *step = nullptr;
    switch (err) {
    case Error::kOk:
        if (!transmitter().locked())
            step = "lock lost";
        else if (!hpd.present(sys))
            step = "unplugged";
        break;
    case Error::kRateOutOfRange:
        step = "TMDS rate";
        break;
    case Error::kNoValidPll:
        step = "PLL calculation";
        break;
    case Error::kPllLockTimeout:
        step = "PLL lock timeout";
        break;
    case Error::kLaneReadyTimeout:
        step = "lane ready timeout";
        break;
    }
    const auto status = phy_grf.rd32(rk3588_hdptx::kGrfStatus0);
    if (step) {
        klog("[RK3588-HDMI] PHY step=%s error=%u poll STATUS0=0x%x now=0x%x\n", step, unsigned(err),
             phy_grf.last, status);
        if (err == Error::kOk) transmitter().stop();
        return false;
    }
    klog("[RK3588-HDMI] PHY locked, TMDS %u kHz STATUS0=0x%x\n", kMode.pclk_hz / 1000, status);
    output = {};
    pointer_front = 0;
    pointer_pending = pointer_dirty = false;
    pointer_source.whole = false;
    mem_zero(pointer_image, kPointerBytes);
    mem_zero(banks + kPointerOffset, kBankBytes - kPointerOffset);
    if (desktop_owned) mem_zero(banks, kFrameBytes);
    if (bars) pattern(reinterpret_cast<uint32_t *>(banks), false);
    platform::dsb_oshst();
    if (scan(vop, cru, pmu, pa) != Power::ready) {
        klog("[RK3588-HDMI] Esmart power timeout\n");
        disable();
        return false;
    }
    const auto first = frames();
    for (unsigned i = 0; i < 40 && hpd.present(sys) && frames() == first; ++i)
        kpi_IOSleep(1);
    if (frames() == first || !hpd.present(sys)) {
        klog("[RK3588-HDMI] no frame start, status=%x\n", vop.read(kFsStatus));
        disable();
        return false;
    }
    klog("[RK3588-HDMI] first VP0 frame interrupt, BGRA at %x\n", pa);
    // Not before this point: the transmitter gets its video clock from VP0.
    if (!video_packets(tx)) {
        klog("[RK3588-HDMI] transmitter has no video clock, interface=%x video=%x link=%x\n", tx.read(0xb4),
             tx.read(0xb8), tx.read(0xbc));
        disable();
        return false;
    }
    if (bars) {
        pattern(reinterpret_cast<uint32_t *>(banks + kBankBytes), true);
        if (!flip()) {
            klog("[RK3588-HDMI] pattern flip failed\n");
            disable();
            return false;
        }
        klog("[RK3588-HDMI] bars and bottom ramp, flip at %x\n", pa + kBankBytes);
    }
    if (!bars && !desktop_owned && !console)
        klog("[RK3588-HDMI] text console %s\n", set_text(true) ? "requested" : "unavailable");
    live = true;
    return true;
}

void worker(void *) noexcept {
    bool high = false, published = false, tried = false, logged = false;
    klog("[RK3588-HDMI] watching HPD on TX0\n");
    for (;;) {
        bool changed = false, online = false;
        {
            platform::ScopedIoLock guard(lock);
            if (stopping) break;
            const bool seen = hpd.seen, present = hpd.present(sys);
            // If it failed without HPD, the first time that HPD rises is worth another try.
            const bool risen = high && !live && hpd.seen && !seen;
            if (present != high || risen) {
                high = present;
                const bool was = live;
                if (high) {
                    if (!connect()) high = hpd.present(sys);
                } else {
                    if (live) disable();
                    klog("[RK3588-HDMI] HPD low\n");
                }
                changed = was != live;
                online = live;
            }
        }
        // Publishing a service may synchronously enter its methods.
        if (changed && !bars) {
            if (online && !tried) {
                tried = true;
                published = register_iomfb(nub);
                if (!published) klog("[RK3588-HDMI] framebuffer registration failed\n");
            }
            if (published) connection_changed(online);
        }
        kpi_IOSleep(100);
        if (!logged) {
            // Part 1 pp.726-27, bits 16 to 20. Only now, so that HPD had time to settle after pins().
            logged = true;
            const auto status = sys.read(0x384);
            klog("[RK3588-HDMI] SOC_STATUS1=0x%x: level=%u int=%u in=%u port=%u low100ms=%u\n", status,
                 status >> 16 & 1, status >> 17 & 1, status >> 18 & 1, status >> 19 & 1, status >> 20 & 1);
        }
    }
    kpi_IOExitThread();
}

} // namespace

// Standby stops the pixels, so the monitor goes to sleep. The transmitter and its PHY stay up.
void power_picture(bool on) noexcept {
    platform::ScopedIoLock guard(lock);
    if (!live || on != asleep) return;
    if (!on) (void)wait_frame();
    if (!live || on != asleep) return;
    vop.write(kVp, on ? 0 : kStandby);
    asleep = !on;
    load();
}

// IOUserClient lock precedes the display lock. The IRQ takes neither. Both windows
// change with the same CFG_DONE and each keeps its own pair of banks.
IOReturn present(const Frame &frame, uint64_t &ticks) noexcept {
    platform::ScopedIoLock guard(lock);
    if (!live || bars || !hpd.present(sys)) return kIOReturnOffline;
    const auto &main = frame.desktop;
    if (main.updated) {
        if (!wait_frame()) return kIOReturnBusy;
        if (console && !set_text(false)) return kIOReturnIOError;
        desktop_owned = true;
        auto *dst = banks + (1 - output.front) * kBankBytes;
        if (!main.pixels) {
            auto *pixels = reinterpret_cast<uint32_t *>(dst);
            for (unsigned i = 0; i < kFrameBytes / 4; ++i)
                pixels[i] = frame.background;
        } else {
            const auto start = copy_timed ? 0 : now_usec();
            for (unsigned y = 0; y < kMode.height; ++y)
                mem_copy(dst + y * kStride,
                         main.pixels + (uint64_t(main.from.y) + y) * main.stride + main.from.x, kStride);
            if (!copy_timed) {
                copy_timed = true;
                klog("[RK3588-HDMI] first desktop frame copied in %llu us\n", now_usec() - start);
            }
        }
    }
    const bool moved = frame.pointer.updated && move_pointer(frame.pointer);
    if (main.updated) {
        if (!flip()) return kIOReturnIOError;
    } else if (moved) {
        load();
    }
    if (pointer_pending) kpi_IOLockWakeup(lock, &pointer_pending, true);
    // Only a desktop frame has been on the screen by now and gets a frame notice.
    ticks = main.updated ? __atomic_load_n(&shown_time, __ATOMIC_RELAXED) : 0;
    return kIOReturnSuccess;
}

void start_display(bool hpd_optional) noexcept {
    pointer_image = static_cast<uint32_t *>(kpi_IOMallocData(2 * kPointerBytes));
    pointer_source.pixels = pointer_image + kPointerBytes / 4;
    if (!pointer_image || !map_registers() || !edge_lock.init() || !(lock = kpi_IOLockAlloc())) {
        kpi_IOLog("[RK3588-HDMI] cannot map display registers or allocate memory\n");
        return;
    }
    unsigned test = 0;
    bars = kpi_PE_parse_boot_argn("malum_hdmi_pattern", &test, sizeof(test)) && test == 1;
    hpd.optional = hpd_optional;
    pins(ioc, sys);
    if (!kpi_IOCreateThread(pointer_worker, nullptr) || !kpi_IOCreateThread(worker, nullptr)) {
        stopping = true; // the lock stays, the other thread may have started
        kpi_IOLog("[RK3588-HDMI] cannot start the display threads\n");
    }
}

void stop_display() noexcept {
    if (!lock) return;
    platform::ScopedIoLock guard(lock);
    stopping = true;
    kpi_IOLockWakeup(lock, &pointer_pending, true);
    if (live) disable();
    // The interrupt nub also owns the published framebuffer. It lives until shutdown.
    if (nub) (void)kpi_IOService_disableInterrupt(nub, 0);
}
} // namespace malum::rk3588_hdmi
