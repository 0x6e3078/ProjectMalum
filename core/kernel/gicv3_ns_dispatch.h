/* SPDX-License-Identifier: MIT
 * gicv3_ns_dispatch.h — Non-Secure GICv3 (GICD_CTLR.DS == 0) sleh_irq dispatch state machine.
 *
 * Shared between malum_el1_shim.c (freestanding EL1) and host unit tests.
 *
 * Contract (EOImode == 0: ICC_EOIR1_EL1 performs both priority drop and deactivation):
 *   1. ic != 0 && hppir != 27: do NOT read ICC_IAR1_EL1; return ic for AppleARMGICv3::handleInterrupt.
 *   2. hppir == 27, acked intid == 27: handle vtimer, EOI, return 0.
 *   3. acked intid >= 1020 (spurious): never EOI, return 0.
 *   4. race (hppir == 27 && ic != 0, acked intid != 27 && < 1020): EOI to deactivate, re-pend
 *      (SGI/PPI/SPI), log breadcrumb 0x6202, return ic so AppleARMGICv3 handles it.
 *   5. ic == 0 (pre-IOKit / pre-handler) && acked intid != 27 && < 1020: EOI, disable device
 *      interrupts (intid >= 16: GICR_ICENABLER0 for PPIs, GICD_ICENABLER for SPIs) so a level-high
 *      line left enabled by firmware cannot storm, log breadcrumb 0x6200, return 0.
 */
#ifndef MALUM_GICV3_NS_DISPATCH_H
#define MALUM_GICV3_NS_DISPATCH_H

#include <stdint.h>

#define GICV3_INTID_PPI_MIN 16u
#define GICV3_INTID_VTIMER 27u
#define GICV3_INTID_SPURIOUS_MIN 1020u
#define GICV3_INTID_MASK 0x00ffffffu
#define GICD_CTLR_DS_BIT (1u << 6)

#define GICV3_CRUMB_EARLY_OTHER 0x6200ULL
#define GICV3_CRUMB_RACE_REPEND 0x6202ULL

/* Non-Secure GICv3 operates with two security states (GICD_CTLR.DS == 0). */
static inline int gicv3_is_ns_gicd(uint32_t gicd_ctlr) {
    return (gicd_ctlr & GICD_CTLR_DS_BIT) == 0u;
}

typedef struct {
    uint32_t (*read_hppir1)(void *ctx);
    uint32_t (*read_iar1)(void *ctx);
    void (*write_eoir1)(void *ctx, uint32_t iar);
    void (*handle_vtimer)(void *ctx, uint32_t iar);
    void (*disable_intid)(void *ctx, uint32_t intid);
    void (*repend_intid)(void *ctx, uint32_t intid);
    void (*log_crumb)(void *ctx, uint64_t id, uint64_t a0, uint64_t a1);
} gicv3_ns_ops_t;

static inline uint64_t gicv3_ns_sleh_irq_dispatch(uint64_t ic, const gicv3_ns_ops_t *ops, void *ctx) {
    const uint32_t hppir = ops->read_hppir1(ctx) & GICV3_INTID_MASK;
    if (ic != 0ULL && hppir != GICV3_INTID_VTIMER) {
        return ic;
    }

    const uint32_t iar = ops->read_iar1(ctx);
    const uint32_t intid = iar & GICV3_INTID_MASK;

    if (intid >= GICV3_INTID_SPURIOUS_MIN) {
        return 0ULL;
    }

    if (intid == GICV3_INTID_VTIMER) {
        ops->handle_vtimer(ctx, iar);
        ops->write_eoir1(ctx, iar);
        return 0ULL;
    }

    /* Non-timer INTID acknowledged (either early boot ic == 0, or a race between HPPIR1 and IAR1). */
    ops->write_eoir1(ctx, iar);
    if (ic != 0ULL) {
        ops->repend_intid(ctx, intid);
        ops->log_crumb(ctx, GICV3_CRUMB_RACE_REPEND, intid, hppir);
        return ic;
    }

    /* Nobody can service a device interrupt yet. Mask PPIs/SPIs left enabled by firmware so a
     * level-high line does not come straight back after EOI; AppleARMGIC re-enables on attach. */
    if (intid >= GICV3_INTID_PPI_MIN && ops->disable_intid) {
        ops->disable_intid(ctx, intid);
    }
    ops->log_crumb(ctx, GICV3_CRUMB_EARLY_OTHER, intid, hppir);
    return 0ULL;
}

#endif /* MALUM_GICV3_NS_DISPATCH_H */
