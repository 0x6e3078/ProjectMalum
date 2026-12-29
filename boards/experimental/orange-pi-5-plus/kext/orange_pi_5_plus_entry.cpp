// SPDX-License-Identifier: MIT
/* Where Malum's drivers start on an Orange Pi 5 Plus. There are none yet: this shows that code of ours runs in the kernel and
 * reaches the chip's devices, and lets macOS go on. build_malum_kext.py puts a call to the first function in the place of
 * bsd_init()'s call to IOFindBSDRoot(), and wants the other three names as well. */

#include "malum_platform.hpp"
#include "trap_census.hpp"
#include "vma2_kpi.hpp"

/* For the EL1 shim, which reads it from the first word of the kext's data: nothing switched on */
__attribute__((
    used, section(".data.malum_trap_abi"))) constinit malum::trap_census::Abi malum_trap_census_abi = [] {
    malum::trap_census::Abi abi{};
    abi.magic = malum::trap_census::kAbiMagic;
    return abi;
}();

/* Fixed texts, straight to the kernel: what klog() needs for numbers is in the Raspberry Pi's entry so far. */
extern "C" int malum_pi5_before_find_bsd_root(char *name, unsigned int name_size, uint32_t *device,
                                              uint32_t *flags) {
    using namespace malum;
    kpi_IOLog("[MALUM-RK3588] Orange Pi 5 Plus: no drivers yet\n");
    const uintptr_t gicd = kpi_ml_io_map(platform::kGicdBase, platform::kGicdBytes);
    if (gicd == 0u) {
        kpi_IOLog("[MALUM-RK3588] cannot map the interrupt controller\n");
    } else if (((*reinterpret_cast<const volatile uint32_t *>(gicd + platform::kGicdPidr2) >> 4) & 15u) ==
               3u) {
        kpi_IOLog("[MALUM-RK3588] interrupt controller: GICv3\n");
    } else {
        kpi_IOLog("[MALUM-RK3588] interrupt controller: not a GICv3\n");
    }
    return kpi_IOFindBSDRoot(name, name_size, device, flags);
}

/* kern.hv_vmm_present, which build_malum_kext.py sends here: what the kernel itself would have answered */
extern "C" int malum_hv_vmm_present_hook(void *oid, void *, int, void *request) {
    uint32_t set = 0u;
    (void)kpi_PE_get_default("vmm-present", &set, sizeof(set));
    int present = set != 0u;
    return kpi_sysctl_handle_int(oid, &present, 0, request);
}

/* The last step before the board goes off or restarts: no device to stop */
extern "C" void malum_halt_hook(uint32_t) {}
