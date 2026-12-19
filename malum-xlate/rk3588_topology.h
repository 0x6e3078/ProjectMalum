/* rk3588_topology.h — RK3588 MPIDR-to-slot validation and PSCI CPU_ON admission checks.
 *
 * Shared between malum_el2.c (freestanding EL2) and host unit tests so the exact same
 * affinity validation runs in both places.
 *
 * RK3588 hardware MPIDR affinity layout (mainline rk3588s.dtsi):
 *   4x Cortex-A55: 0x000, 0x100, 0x200, 0x300 (Aff1 = 0..3, Aff0 = Aff2 = Aff3 = 0)
 *   4x Cortex-A76: 0x400, 0x500, 0x600, 0x700 (Aff1 = 4..7, Aff0 = Aff2 = Aff3 = 0)
 */
#ifndef MALUM_RK3588_TOPOLOGY_H
#define MALUM_RK3588_TOPOLOGY_H

#include <stdint.h>

#define RK3588_MAX_CPUS 8u
#define RK3588_MPIDR_AFF_MASK 0x000000ff00ffffffULL
#define RK3588_PSCI_SUCCESS 0LL
#define RK3588_PSCI_INVALID_PARAMETERS (-2LL)
#define RK3588_PSCI_ALREADY_ON (-4LL)

/* Map a full MPIDR value to its hardware slot [0..7] iff its affinity exactly matches
 * a core enabled in allowed_mask (Aff3=Aff2=Aff0=0, Aff1 in 0..7). Returns -1 otherwise. */
static inline int rk3588_mpidr_to_slot(uint64_t mpidr, uint32_t allowed_mask) {
    const uint64_t aff = mpidr & RK3588_MPIDR_AFF_MASK;
    if ((aff & ~0x700ULL) != 0ULL) return -1;
    const uint32_t slot = (uint32_t)(aff >> 8);
    if (slot >= RK3588_MAX_CPUS) return -1;
    if ((allowed_mask & (1u << slot)) == 0u) return -1;
    return (int)slot;
}

/* Validate an incoming PSCI_CPU_ON(target_mpidr, ...) request against the selected topology.
 * Rejects malformed or unselected MPIDRs (-2), the boot CPU (-4), and already-started slots (-4). */
static inline int64_t rk3588_validate_cpu_on(uint64_t target_mpidr, uint64_t boot_mpidr,
                                             uint32_t allowed_mask, const volatile uint64_t *cpu_entry,
                                             int *out_slot) {
    const int slot = rk3588_mpidr_to_slot(target_mpidr, allowed_mask);
    if (slot < 0) return RK3588_PSCI_INVALID_PARAMETERS;
    const uint64_t target_aff = target_mpidr & RK3588_MPIDR_AFF_MASK;
    const uint64_t boot_aff = boot_mpidr & RK3588_MPIDR_AFF_MASK;
    if (target_aff == boot_aff) return RK3588_PSCI_ALREADY_ON;
    if (cpu_entry[slot] != 0ULL) return RK3588_PSCI_ALREADY_ON;
    *out_slot = slot;
    return RK3588_PSCI_SUCCESS;
}

#endif /* MALUM_RK3588_TOPOLOGY_H */
