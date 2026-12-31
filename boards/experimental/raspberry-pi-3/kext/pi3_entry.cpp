// SPDX-License-Identifier: MIT
// The kext builder uses the original hook names for every target.
#include "trap_census.hpp"
#include "vma2_kpi.hpp"

__attribute__((
    used, section(".data.malum_trap_abi"))) constinit malum::trap_census::Abi malum_trap_census_abi = [] {
    malum::trap_census::Abi abi{};
    abi.magic = malum::trap_census::kAbiMagic;
    return abi;
}();

extern "C" int malum_pi5_before_find_bsd_root(char *name, unsigned int size, uint32_t *dev, uint32_t *flags) {
    kpi_IOLog("[BCM2837] looking for the RAM disk\n");
    return kpi_IOFindBSDRoot(name, size, dev, flags);
}

extern "C" int malum_hv_vmm_present_hook(void *oid, void *, int, void *request) {
    uint32_t value = 0;
    (void)kpi_PE_get_default("vmm-present", &value, sizeof(value));
    int present = value != 0;
    return kpi_sysctl_handle_int(oid, &present, 0, request);
}

extern "C" void malum_halt_hook(uint32_t) {
    // This boot has no device drivers to quiesce. Drain outstanding stores before XNU halts.
    __asm__ volatile("dsb sy" ::: "memory");
}
