/* Clean-room Radxa ROCK 5B (RK3588) freestanding C++20 kext entry point for macOS 27.2.1 (vma2).
 *
 * Hooked at bsd_init's call to _IOFindBSDRoot (0xfffffe000a474e8c):
 *   - Runs before root discovery so USB 3.0 mass storage devices attached via AppleUSBXHCIPCI
 *     can serve as macOS startup disks.
 *   - Keeps malum_trap_census_abi at KEXT_RW_VA (first qwords of RW) to match the EL1 shim ABI.
 */

#include <stddef.h>
#include <stdint.h>

#include "vma2_kpi.hpp"

/* First 3 qwords of RW (KEXT_RW_VA): matches TRAP_ABI_VA in malum-xlate/malum_el1_shim.c.
 * Zeroed by default so the EL1 shim treats the trap census as inactive until enabled. */
extern "C" __attribute__((section(".data.malum_trap_abi"), aligned(8), used))
uint64_t malum_trap_census_abi[3] = {0ULL, 0ULL, 0ULL};

/* -mstrict-align (build_rk3588_kext.py) emits calls to memcpy/memset for unaligned struct copies. */
extern "C" void *memcpy(void *dst, const void *src, size_t n) {
    auto *d = static_cast<volatile uint8_t *>(dst);
    const auto *s = static_cast<const volatile uint8_t *>(src);
    for (size_t i = 0; i < n; ++i)
        d[i] = s[i];
    return dst;
}

extern "C" void *memset(void *dst, int c, size_t n) {
    auto *d = static_cast<volatile uint8_t *>(dst);
    for (size_t i = 0; i < n; ++i)
        d[i] = static_cast<uint8_t>(c);
    return dst;
}

/* Darwin ARM64 variadic ABI trampoline:
 *   x0 = fmt, x1 = const uint64_t *args, x2 = count
 * Places args[0..count-1] on the 16-byte aligned stack, then calls kpi_IOLog. */
__asm__(".text\n"
        ".balign 4\n"
        ".global malum_darwin_iolog_tramp\n"
        "malum_darwin_iolog_tramp:\n"
        "  stp x29, x30, [sp, #-16]!\n"
        "  mov x29, sp\n"
        "  cbz x2, 2f\n"
        "  lsl x3, x2, #3\n"
        "  add x3, x3, #15\n"
        "  and x3, x3, #~15\n"
        "  sub sp, sp, x3\n"
        "  mov x4, #0\n"
        "1:\n"
        "  ldr x5, [x1, x4, lsl #3]\n"
        "  str x5, [sp, x4, lsl #3]\n"
        "  add x4, x4, #1\n"
        "  cmp x4, x2\n"
        "  b.lo 1b\n"
        "2:\n"
        "  bl kpi_IOLog\n"
        "  mov sp, x29\n"
        "  ldp x29, x30, [sp], #16\n"
        "  ret\n");

namespace malum::rk3588_dwmmc {
bool register_service() noexcept;
void root_device_resolved() noexcept;
}

namespace malum::rk3588_rtl8125 {
bool register_ethernet() noexcept;
}

namespace malum::rk3588_hdmi {
bool register_display() noexcept;
}

namespace malum::rk3588_mali {
bool bring_up() noexcept;
}

namespace malum::rk3588_gpu_sw {
bool register_service() noexcept;
}

namespace malum::rk3588_thermal {
bool start_fan_controller() noexcept;
}

namespace malum::rk3588_cpu_clk {
bool configure_clocks() noexcept;
}

namespace malum::rk3588_usb2 {
bool register_usb2() noexcept;
}

namespace malum::rk3588_rtc {
bool register_rtc() noexcept;
}

extern "C" int malum_rk3588_before_find_bsd_root(char *rootName, unsigned int rootNameSize, uint32_t *rootDev,
                                                 uint32_t *flags) {
    static bool s_logged = false;
    if (!s_logged) {
        s_logged = true;
        malum::klog(
            "[RK3588-KEXT] Radxa ROCK 5B (RK3588) kext online -> probing RTC + FAN + CLK + SDMMC + RTL8125B + HDMI0 + MALI + GPU(SW) + USB2\n");
        (void)malum::rk3588_rtc::register_rtc();
        (void)malum::rk3588_thermal::start_fan_controller();
        (void)malum::rk3588_cpu_clk::configure_clocks();
        (void)malum::rk3588_dwmmc::register_service();
        (void)malum::rk3588_rtl8125::register_ethernet();
        (void)malum::rk3588_hdmi::register_display();
        (void)malum::rk3588_mali::bring_up();
        (void)malum::rk3588_gpu_sw::register_service();
        (void)malum::rk3588_usb2::register_usb2();
    }
    const int rc = kpi_IOFindBSDRoot(rootName, rootNameSize, rootDev, flags);
    malum::rk3588_dwmmc::root_device_resolved();
    return rc;
}
