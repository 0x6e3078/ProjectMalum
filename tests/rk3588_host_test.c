/* rk3588_host_test.c — Host unit tests for RK3588 MPIDR topology admission and GICv3 NS IRQ dispatch.
 *
 * Uses runtime checks (never NDEBUG-stripped assert()) so both Debug and Release (-O2 -DNDEBUG)
 * builds execute every verification.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../malum-xlate/gicv3_ns_dispatch.h"
#include "../malum-xlate/rk3588_topology.h"

#define CHECK(cond, msg)                                                                                     \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg));                                \
            return 1;                                                                                        \
        }                                                                                                    \
    } while (0)

typedef struct {
    uint32_t hppir1;
    uint32_t iar1;
    int read_iar_calls;
    int eoir_calls;
    uint32_t last_eoir;
    int vtimer_calls;
    uint32_t last_vtimer_iar;
    int repend_calls;
    uint32_t last_repend;
    int repend_after_eoir;
    int crumb_calls;
    uint64_t last_crumb_id;
    uint64_t last_crumb_a0;
} mock_gic_t;

static uint32_t mock_read_hppir1(void *ctx) {
    return ((mock_gic_t *)ctx)->hppir1;
}

static uint32_t mock_read_iar1(void *ctx) {
    mock_gic_t *m = (mock_gic_t *)ctx;
    m->read_iar_calls++;
    return m->iar1;
}

static void mock_write_eoir1(void *ctx, uint32_t iar) {
    mock_gic_t *m = (mock_gic_t *)ctx;
    m->eoir_calls++;
    m->last_eoir = iar;
}

static void mock_handle_vtimer(void *ctx, uint32_t iar) {
    mock_gic_t *m = (mock_gic_t *)ctx;
    m->vtimer_calls++;
    m->last_vtimer_iar = iar;
}

static void mock_repend(void *ctx, uint32_t intid) {
    mock_gic_t *m = (mock_gic_t *)ctx;
    m->repend_calls++;
    m->last_repend = intid;
    m->repend_after_eoir = (m->eoir_calls > 0) ? 1 : 0;
}

static void mock_crumb(void *ctx, uint64_t id, uint64_t a0, uint64_t a1) {
    mock_gic_t *m = (mock_gic_t *)ctx;
    (void)a1;
    m->crumb_calls++;
    m->last_crumb_id = id;
    m->last_crumb_a0 = a0;
}

static const gicv3_ns_ops_t kMockOps = {
    mock_read_hppir1, mock_read_iar1, mock_write_eoir1, mock_handle_vtimer, mock_repend, mock_crumb,
};

static int test_topology_and_psci(void) {
    /* Valid A55, A76, and octa-core MPIDRs (including hardware RES1/MT bits 31 & 24) */
    for (uint32_t slot = 0; slot < 8u; ++slot) {
        uint64_t mpidr = 0x81000000ULL | ((uint64_t)slot << 8);
        CHECK(rk3588_mpidr_to_slot(mpidr, 0xffu) == (int)slot, "all-cores slot match");
    }
    CHECK(rk3588_mpidr_to_slot(0x000ULL, 0x0fu) == 0, "a55-4 slot 0");
    CHECK(rk3588_mpidr_to_slot(0x300ULL, 0x0fu) == 3, "a55-4 slot 3");
    CHECK(rk3588_mpidr_to_slot(0x400ULL, 0x0fu) == -1, "a55-4 rejects A76 0x400");
    CHECK(rk3588_mpidr_to_slot(0x400ULL, 0xf0u) == 4, "a76-4 slot 4");
    CHECK(rk3588_mpidr_to_slot(0x700ULL, 0xf0u) == 7, "a76-4 slot 7");
    CHECK(rk3588_mpidr_to_slot(0x000ULL, 0xf0u) == -1, "a76-4 rejects A55 0x000");

    /* Invalid affinities must NEVER fold onto a valid slot */
    CHECK(rk3588_mpidr_to_slot(0x001ULL, 0xffu) == -1, "reject non-zero Aff0");
    CHECK(rk3588_mpidr_to_slot(0x101ULL, 0xffu) == -1, "reject Aff1+Aff0");
    CHECK(rk3588_mpidr_to_slot(0x800ULL, 0xffu) == -1, "reject Aff1 == 8");
    CHECK(rk3588_mpidr_to_slot(0x10000ULL, 0xffu) == -1, "reject non-zero Aff2");
    CHECK(rk3588_mpidr_to_slot(0x100000000ULL, 0xffu) == -1, "reject non-zero Aff3");

    /* PSCI CPU_ON admission for a55-4 */
    volatile uint64_t entries[RK3588_MAX_CPUS];
    memset((void *)entries, 0, sizeof(entries));
    int slot = -1;
    CHECK(rk3588_validate_cpu_on(0x000ULL, 0x000ULL, 0x0fu, entries, &slot) == RK3588_PSCI_ALREADY_ON,
          "reject boot cpu 0x000");
    CHECK(rk3588_validate_cpu_on(0x400ULL, 0x000ULL, 0x0fu, entries, &slot) == RK3588_PSCI_INVALID_PARAMETERS,
          "reject unselected 0x400");
    CHECK(rk3588_validate_cpu_on(0x100ULL, 0x000ULL, 0x0fu, entries, &slot) == RK3588_PSCI_SUCCESS &&
              slot == 1,
          "admit secondary 0x100");
    entries[1] = 0x43890000ULL;
    CHECK(rk3588_validate_cpu_on(0x100ULL, 0x000ULL, 0x0fu, entries, &slot) == RK3588_PSCI_ALREADY_ON,
          "reject already-started slot 1");

    /* PSCI CPU_ON admission for a76-4 (boot_mpidr = 0x400) */
    memset((void *)entries, 0, sizeof(entries));
    CHECK(rk3588_validate_cpu_on(0x400ULL, 0x400ULL, 0xf0u, entries, &slot) == RK3588_PSCI_ALREADY_ON,
          "a76-4 reject boot cpu 0x400");
    CHECK(rk3588_validate_cpu_on(0x000ULL, 0x400ULL, 0xf0u, entries, &slot) == RK3588_PSCI_INVALID_PARAMETERS,
          "a76-4 reject A55 0x000");
    CHECK(rk3588_validate_cpu_on(0x500ULL, 0x400ULL, 0xf0u, entries, &slot) == RK3588_PSCI_SUCCESS &&
              slot == 5,
          "a76-4 admit secondary 0x500");

    return 0;
}

static int test_gicv3_ns_dispatch(void) {
    CHECK(gicv3_is_ns_gicd(0x00000037u) == 1, "DS==0 is Non-Secure");
    CHECK(gicv3_is_ns_gicd(0x00000077u) == 0, "DS==1 is single security state (QEMU)");

    const uint64_t ic = 0xfffffe0012345678ULL;
    mock_gic_t m;

    /* Case A: ic != 0 && hppir != 27 -> pass straight to AppleARMGICv3 without reading IAR1 */
    memset(&m, 0, sizeof(m));
    m.hppir1 = 333u;
    m.iar1 = 333u;
    CHECK(gicv3_ns_sleh_irq_dispatch(ic, &kMockOps, &m) == ic, "Case A returns ic");
    CHECK(m.read_iar_calls == 0 && m.eoir_calls == 0 && m.vtimer_calls == 0, "Case A touches no IAR/EOIR");

    /* Case B1: vtimer PPI 27 with ic == 0 and ic != 0 */
    for (int with_ic = 0; with_ic < 2; ++with_ic) {
        memset(&m, 0, sizeof(m));
        m.hppir1 = 27u;
        m.iar1 = 27u;
        CHECK(gicv3_ns_sleh_irq_dispatch(with_ic ? ic : 0ULL, &kMockOps, &m) == 0ULL, "Case B1 returns 0");
        CHECK(m.read_iar_calls == 1 && m.vtimer_calls == 1 && m.eoir_calls == 1 && m.last_eoir == 27u,
              "Case B1 handles and EOIs PPI 27");
        CHECK(m.repend_calls == 0 && m.crumb_calls == 0, "Case B1 no repend/crumb");
    }

    /* Case B2: spurious INTIDs 1020..1023 must NEVER be EOI'd */
    for (uint32_t sp = 1020u; sp <= 1023u; ++sp) {
        memset(&m, 0, sizeof(m));
        m.hppir1 = 27u;
        m.iar1 = sp;
        CHECK(gicv3_ns_sleh_irq_dispatch(ic, &kMockOps, &m) == 0ULL, "Case B2 returns 0");
        CHECK(m.read_iar_calls == 1 && m.eoir_calls == 0 && m.vtimer_calls == 0 && m.repend_calls == 0,
              "Case B2 never EOIs spurious INTID");
    }

    /* Case B3: Race (hppir == 27, ic != 0, IAR1 returns SGI/PPI/SPI) -> EOI then repend, return ic */
    const uint32_t race_ids[3] = {1u, 30u, 333u};
    for (int i = 0; i < 3; ++i) {
        memset(&m, 0, sizeof(m));
        m.hppir1 = 27u;
        m.iar1 = race_ids[i];
        CHECK(gicv3_ns_sleh_irq_dispatch(ic, &kMockOps, &m) == ic, "Case B3 returns ic");
        CHECK(m.eoir_calls == 1 && m.last_eoir == race_ids[i], "Case B3 EOIs raced INTID");
        CHECK(m.repend_calls == 1 && m.last_repend == race_ids[i] && m.repend_after_eoir == 1,
              "Case B3 repends after EOI");
        CHECK(m.crumb_calls == 1 && m.last_crumb_id == GICV3_CRUMB_RACE_REPEND, "Case B3 logs race crumb");
        CHECK(m.vtimer_calls == 0, "Case B3 does not run vtimer");
    }

    /* Case C: Early boot (ic == 0) non-timer INTID -> log crumb 0x6200, EOI, return 0 */
    memset(&m, 0, sizeof(m));
    m.hppir1 = 333u;
    m.iar1 = 333u;
    CHECK(gicv3_ns_sleh_irq_dispatch(0ULL, &kMockOps, &m) == 0ULL, "Case C returns 0");
    CHECK(m.eoir_calls == 1 && m.last_eoir == 333u && m.repend_calls == 0, "Case C EOIs without repend");
    CHECK(m.crumb_calls == 1 && m.last_crumb_id == GICV3_CRUMB_EARLY_OTHER, "Case C logs early crumb");

    return 0;
}

int main(void) {
    if (test_topology_and_psci() != 0) return 1;
    if (test_gicv3_ns_dispatch() != 0) return 1;
    return 0;
}
