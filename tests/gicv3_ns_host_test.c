/* SPDX-License-Identifier: MIT
 * Host unit tests for core/kernel/gicv3_ns_dispatch.h.
 * Uses always-active runtime checks (never NDEBUG-stripped assert()).
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "gicv3_ns_dispatch.h"

#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                                  \
            exit(1);                                                                                         \
        }                                                                                                    \
    } while (0)

typedef struct {
    uint32_t hppir1;
    uint32_t iar1;
    int iar_reads;
    int eoi_writes;
    uint32_t last_eoi;
    int vtimer_calls;
    int disable_calls;
    uint32_t last_disabled;
    int repend_calls;
    uint32_t last_repend;
    int crumb_calls;
    uint64_t last_crumb_id;
    uint64_t last_crumb_a0;
} mock_ctx_t;

static uint32_t mock_read_hppir1(void *c) {
    return ((mock_ctx_t *)c)->hppir1;
}
static uint32_t mock_read_iar1(void *c) {
    mock_ctx_t *m = (mock_ctx_t *)c;
    m->iar_reads++;
    return m->iar1;
}
static void mock_write_eoir1(void *c, uint32_t iar) {
    mock_ctx_t *m = (mock_ctx_t *)c;
    m->eoi_writes++;
    m->last_eoi = iar;
}
static void mock_handle_vtimer(void *c, uint32_t iar) {
    (void)iar;
    ((mock_ctx_t *)c)->vtimer_calls++;
}
static void mock_disable(void *c, uint32_t intid) {
    mock_ctx_t *m = (mock_ctx_t *)c;
    m->disable_calls++;
    m->last_disabled = intid;
}
static void mock_repend(void *c, uint32_t intid) {
    mock_ctx_t *m = (mock_ctx_t *)c;
    m->repend_calls++;
    m->last_repend = intid;
}
static void mock_crumb(void *c, uint64_t id, uint64_t a0, uint64_t a1) {
    (void)a1;
    mock_ctx_t *m = (mock_ctx_t *)c;
    m->crumb_calls++;
    m->last_crumb_id = id;
    m->last_crumb_a0 = a0;
}

static const gicv3_ns_ops_t kOps = {
    mock_read_hppir1, mock_read_iar1, mock_write_eoir1, mock_handle_vtimer,
    mock_disable,     mock_repend,    mock_crumb,
};

int main(void) {
    const uint64_t kIc = 0xfffffe0012345000ULL;

    /* 1. GICD_CTLR.DS bit detection */
    CHECK(gicv3_is_ns_gicd(0x00000012u) == 1); /* DS=0 -> Non-Secure GICv3 */
    CHECK(gicv3_is_ns_gicd(0x00000053u) == 0); /* DS=1 -> Single security state */

    /* 2. Post-IOKit device SPI: must NOT read IAR1 or EOI, pass directly to AppleARMGICv3 */
    {
        mock_ctx_t m = {.hppir1 = 253u, .iar1 = 253u};
        CHECK(gicv3_ns_sleh_irq_dispatch(kIc, &kOps, &m) == kIc);
        CHECK(m.iar_reads == 0 && m.eoi_writes == 0 && m.vtimer_calls == 0 && m.disable_calls == 0 &&
              m.repend_calls == 0);
    }

    /* 3. Post-IOKit vtimer PPI 27: ack, call rtclock_intr, EOI, return 0 */
    {
        mock_ctx_t m = {.hppir1 = 27u, .iar1 = 27u};
        CHECK(gicv3_ns_sleh_irq_dispatch(kIc, &kOps, &m) == 0ULL);
        CHECK(m.iar_reads == 1 && m.vtimer_calls == 1 && m.eoi_writes == 1 && m.last_eoi == 27u &&
              m.disable_calls == 0 && m.repend_calls == 0);
    }

    /* 4. Pre-IOKit vtimer PPI 27 (ic == 0): handled identically */
    {
        mock_ctx_t m = {.hppir1 = 27u, .iar1 = 27u};
        CHECK(gicv3_ns_sleh_irq_dispatch(0ULL, &kOps, &m) == 0ULL);
        CHECK(m.iar_reads == 1 && m.vtimer_calls == 1 && m.eoi_writes == 1 && m.last_eoi == 27u &&
              m.disable_calls == 0);
    }

    /* 5. Spurious 1020..1023: never EOI, never disable, never repend */
    for (uint32_t sp = 1020u; sp <= 1023u; ++sp) {
        mock_ctx_t m = {.hppir1 = 27u, .iar1 = sp};
        CHECK(gicv3_ns_sleh_irq_dispatch(kIc, &kOps, &m) == 0ULL);
        CHECK(m.iar_reads == 1 && m.eoi_writes == 0 && m.vtimer_calls == 0 && m.disable_calls == 0 &&
              m.repend_calls == 0);
    }

    /* 6. Race: HPPIR1 saw 27 while ic != 0, IAR1 returned higher-priority SPI 100 -> EOI + repend + NOT disabled */
    {
        mock_ctx_t m = {.hppir1 = 27u, .iar1 = 100u};
        CHECK(gicv3_ns_sleh_irq_dispatch(kIc, &kOps, &m) == kIc);
        CHECK(m.iar_reads == 1 && m.eoi_writes == 1 && m.last_eoi == 100u);
        CHECK(m.disable_calls == 0);
        CHECK(m.repend_calls == 1 && m.last_repend == 100u);
        CHECK(m.crumb_calls == 1 && m.last_crumb_id == GICV3_CRUMB_RACE_REPEND && m.last_crumb_a0 == 100u);
    }

    /* 7. Early boot (ic == 0) non-timer SPI 100: EOI + disable to prevent level-high storm + crumb */
    {
        mock_ctx_t m = {.hppir1 = 100u, .iar1 = 100u};
        CHECK(gicv3_ns_sleh_irq_dispatch(0ULL, &kOps, &m) == 0ULL);
        CHECK(m.eoi_writes == 1 && m.last_eoi == 100u && m.repend_calls == 0);
        CHECK(m.disable_calls == 1 && m.last_disabled == 100u);
        CHECK(m.crumb_calls == 1 && m.last_crumb_id == GICV3_CRUMB_EARLY_OTHER && m.last_crumb_a0 == 100u);
    }

    /* 8. Early boot (ic == 0) non-timer PPI 30: EOI + disable; SGI 1: EOI + NOT disabled */
    {
        mock_ctx_t m = {.hppir1 = 30u, .iar1 = 30u};
        CHECK(gicv3_ns_sleh_irq_dispatch(0ULL, &kOps, &m) == 0ULL);
        CHECK(m.eoi_writes == 1 && m.disable_calls == 1 && m.last_disabled == 30u);
    }
    {
        mock_ctx_t m = {.hppir1 = 1u, .iar1 = 1u};
        CHECK(gicv3_ns_sleh_irq_dispatch(0ULL, &kOps, &m) == 0ULL);
        CHECK(m.eoi_writes == 1 && m.disable_calls == 0);
    }

    return 0;
}
