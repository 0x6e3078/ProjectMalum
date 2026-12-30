/*
 * BCM2712 PCIe1 start-up for Project Malum (MIT).
 *
 * This is a PORT of OpenBSD's sys/dev/fdt/bcm2711_pcie.c (rev 1.20), bcmstbrescal.c (rev 1.1) and
 * bcmstbreset.c (rev 1.1), with additions taken from worproject/edk2-platforms (branch rpi5-dev),
 * Bcm2712PciHostBridge.c, Bcm2712Pcie.h and Bcm2712.h. Written from those sources and Malum's
 * description of the interface; class code and bridge window format are the PCI specifications'.
 *
 * Copyright (c) 2020, 2025 Mark Kettenis <kettenis@openbsd.org>
 *
 * Permission to use, copy, modify, and distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 *
 * Parts from edk2-platforms:
 * Copyright (c) 2023-2024, Mario Bălănică <mariobalanica02@gmail.com>
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */

#include "pcie_bringup_bcm2712.hpp"

namespace malum::pcie {

namespace {

/*
 * Deliberately NOT written (to be measured later):
 * - PCIE_MISC_AXI_INTF_CTRL bits
 * - priority/QoS passing (CTRL_1, VDM registers)
 * - outstanding request limit
 * - CLKREQ control (bcmpcie_setup_clkreq and edk2 PcieSetupAspm)
 * - root-port check and L1SS mode
 * - inbound windows (configured by the caller)
 * - ASPM advertising
 * - interrupts
 */

/* OpenBSD: bcmstbrescal.c */
constexpr uint32_t RESCAL_START = 0x00u;
constexpr uint32_t RESCAL_START_BIT = 1u << 0;
constexpr uint32_t RESCAL_STATUS = 0x08u;
constexpr uint32_t RESCAL_STATUS_BIT = 1u << 0;

/* OpenBSD: bcmstbreset.c */
constexpr uint32_t sw_init_set(uint32_t bank) noexcept {
    return 0x00u + bank * 24u;
}
constexpr uint32_t sw_init_clr(uint32_t bank) noexcept {
    return 0x04u + bank * 24u;
}

/* PCI Code and ID Assignment Specification: base class 06h (bridge), sub-class 04h (PCI-to-PCI). */
constexpr uint32_t kBridgeClassCode = 0x060400u;

/* PCI-to-PCI Bridge Architecture Specification, Memory Base and Memory Limit: two 16-bit registers in one
 * word, each with address bits 31:20 in its bits 15:4. */
constexpr uint32_t bridge_memory_window(uint64_t base, uint64_t limit) noexcept {
    const uint32_t low = static_cast<uint32_t>(base >> 20) & 0xfffu;
    const uint32_t high = static_cast<uint32_t>(limit >> 20) & 0xfffu;
    return high << 20 | low << 4;
}

/* OpenBSD: bcm2711_pcie.c */
constexpr uint32_t PCIE_RC_CFG_PRIV1_ID_VAL3 = 0x043cu;
constexpr uint32_t PCIE_RC_CFG_PRIV1_ID_VAL3_CLASS_MASK = 0xffffffu << 0;

constexpr uint32_t PCIE_RC_DL_MDIO_ADDR = 0x1100u;
constexpr uint32_t PCIE_RC_DL_MDIO_PORT_SHIFT = 16u;
constexpr uint32_t PCIE_RC_DL_MDIO_REGAD_SHIFT = 0u;
constexpr uint32_t PCIE_RC_DL_MDIO_CMD_READ = 1u << 20;
constexpr uint32_t PCIE_RC_DL_MDIO_CMD_WRITE = 0u << 20;
constexpr uint32_t PCIE_RC_DL_MDIO_WR_DATA = 0x1104u;
constexpr uint32_t PCIE_RC_DL_MDIO_RD_DATA = 0x1108u;
constexpr uint32_t PCIE_RC_DL_MDIO_DATA_DONE = 1u << 31;
constexpr uint32_t PCIE_RC_DL_MDIO_DATA_MASK = 0x7fffffffu << 0;

constexpr uint32_t PCIE_RC_PL_PHY_CTL_15 = 0x184cu;
constexpr uint32_t PCIE_RC_PL_PHY_CTL_15_PM_CLK_PERIOD_MASK = 0xffu << 0;
constexpr uint32_t PCIE_RC_PL_PHY_CTL_15_PM_CLK_PERIOD_SHIFT = 0u;

constexpr uint32_t PCIE_MISC_MISC_CTRL = 0x4008u;
constexpr uint32_t PCIE_MISC_MISC_CTRL_PCIE_RCB_64B_MODE = 1u << 7;
constexpr uint32_t PCIE_MISC_MISC_CTRL_PCIE_RCB_MPS_MODE = 1u << 10;
constexpr uint32_t PCIE_MISC_MISC_CTRL_SCB_ACCESS_EN = 1u << 12;
constexpr uint32_t PCIE_MISC_MISC_CTRL_CFG_READ_UR_MODE = 1u << 13;
constexpr uint32_t PCIE_MISC_MISC_CTRL_MAX_BURST_SIZE_MASK = 0x3u << 20;
constexpr uint32_t PCIE_MISC_MISC_CTRL_MAX_BURST_SIZE_512 = 0x2u << 20;

constexpr uint32_t PCIE_MISC_CPU_2_PCIE_MEM_WIN0_LO = 0x400cu;
constexpr uint32_t PCIE_MISC_CPU_2_PCIE_MEM_WIN0_HI = 0x4010u;

constexpr uint32_t PCIE_MISC_RC_BAR1_CONFIG_LO = 0x402cu;
constexpr uint32_t PCIE_MISC_RC_BAR1_CONFIG_SIZE_MASK = 0x1fu << 0;

constexpr uint32_t PCIE_MISC_MSI_BAR_CONFIG_LO = 0x4044u;
constexpr uint32_t PCIE_MISC_MSI_BAR_CONFIG_HI = 0x4048u;

constexpr uint32_t PCIE_MISC_RC_CONFIG_RETRY_TIMEOUT = 0x405cu;

constexpr uint32_t PCIE_MISC_PCIE_CTRL = 0x4064u;
constexpr uint32_t PCIE_MISC_PCIE_CTRL_PCIE_PERSTB = 1u << 2;

constexpr uint32_t PCIE_MISC_PCIE_STATUS = 0x4068u;
constexpr uint32_t PCIE_MISC_PCIE_STATUS_PCIE_PHYLINKUP = 1u << 4;
constexpr uint32_t PCIE_MISC_PCIE_STATUS_PCIE_DL_ACTIVE = 1u << 5;

constexpr uint32_t PCIE_MISC_CPU_2_PCIE_MEM_WIN0_BASE_LIMIT = 0x4070u;
constexpr uint32_t PCIE_MISC_CPU_2_PCIE_MEM_WIN0_BASE_HI = 0x4080u;
constexpr uint32_t PCIE_MISC_CPU_2_PCIE_MEM_WIN0_LIMIT_HI = 0x4084u;

constexpr uint32_t PCIE_MISC_UBUS_CTRL = 0x40a4u;
constexpr uint32_t PCIE_MISC_UBUS_CTRL_UBUS_PCIE_REPLY_ERR_DIS = 1u << 13;
constexpr uint32_t PCIE_MISC_UBUS_CTRL_UBUS_PCIE_REPLY_DECERR_DIS = 1u << 19;
constexpr uint32_t PCIE_MISC_UBUS_TIMEOUT = 0x40a8u;

constexpr uint32_t PCIE_MISC_AXI_READ_ERROR_DATA = 0x4170u;

constexpr uint32_t PCIE_HARD_DEBUG_7712 = 0x4304u;
constexpr uint32_t PCIE_HARD_DEBUG_SERDES_IDDQ = 1u << 27;

constexpr uint32_t PCIE_EXT_CFG_DATA = 0x8000u;
constexpr uint32_t PCIE_EXT_CFG_INDEX = 0x9000u;

constexpr uint16_t MDIO_SET_ADDR = 0x1fu;
constexpr uint32_t MDIO_SSC_REGS_ADDR = 0x1100u;
constexpr uint16_t MDIO_SSC_STATUS = 0x01u;
constexpr uint32_t MDIO_SSC_STATUS_SSC = 1u << 10;
constexpr uint32_t MDIO_SSC_STATUS_PLL_LOCK = 1u << 11;
constexpr uint16_t MDIO_SSC_CNTL = 0x02u;
constexpr uint32_t MDIO_SSC_CNTL_OVRD_EN = 1u << 15;
constexpr uint32_t MDIO_SSC_CNTL_OVRD_VAL = 1u << 14;

/* edk2: Bcm2712Pcie.h */
constexpr uint32_t BRCM_PCIE_CAP_REGS = 0x00acu;
constexpr uint32_t PCIE_LINK_CAPABILITIES = 0x0cu;
constexpr uint32_t PCIE_LINK_CAPABILITIES_SUPPORTED_LINK_SPEED_MASK = 0xfu;
constexpr uint32_t PCIE_LINK_STATUS_LINK_SPEED_MASK = 0xfu;
constexpr uint32_t PCIE_LINK_STATUS_LINK_WIDTH_SHIFT = 4u;
constexpr uint32_t PCIE_LINK_STATUS_LINK_WIDTH_MASK = 0x3fu << 4;
constexpr uint32_t PCIE_LINK_CONTROL_2 = 0x30u;
constexpr uint16_t PCIE_LINK_CONTROL_2_TARGET_LINK_SPEED_MASK = 0xfu;
constexpr uint32_t PCIE_RC_CFG_VENDOR_VENDOR_SPECIFIC_REG1 = 0x0188u;
constexpr uint32_t PCIE_RC_CFG_VENDOR_VENDOR_SPECIFIC_REG1_ENDIAN_MODE_BAR2_SHIFT = 2u;
constexpr uint32_t PCIE_RC_CFG_VENDOR_VENDOR_SPECIFIC_REG1_ENDIAN_MODE_BAR2_MASK = 0x3u << 2;
constexpr uint32_t PCIE_RC_CFG_VENDOR_SPCIFIC_REG1_LITTLE_ENDIAN = 0x0u;
constexpr uint32_t PCIE_MISC_RC_BAR3_CONFIG_LO = 0x403cu;
constexpr uint32_t PCIE_MISC_RC_BAR_CONFIG_LO_SIZE_MASK = 0x1fu;

/* INTERFACE.md: Link Status is in the upper half of the 32-bit word at 0xBC. */
constexpr uint32_t PCIE_LINK_STATUS_WORD_OFF = 0x00bcu;

/* edk2: PcieInitRc() timeout values */
constexpr uint32_t UBUS_TIMEOUT_VAL = 0x0b2d0000u;
constexpr uint32_t RC_CONFIG_RETRY_TIMEOUT_VAL = 0x0aba0000u;

/* INTERFACE.md: outbound window 0 maps CPU 0x1B00000000 -> PCIe 0, size 1 GiB. */
constexpr uint64_t OUTBOUND_WIN0_CPU_BASE = 0x1b00000000ULL;
constexpr uint64_t OUTBOUND_WIN0_PCI_BASE = 0x0ULL;
constexpr uint64_t OUTBOUND_WIN0_SIZE = 0x40000000ULL;

/* OpenBSD: bcmpcie_make_tag() for bus 1, device 0, function 0. */
constexpr uint32_t EP_CFG_TAG = 1u << 20;

} // namespace

/* OpenBSD: bcmpcie_link_up() */
static bool link_up_status(uint32_t reg) noexcept {
    return ((reg & PCIE_MISC_PCIE_STATUS_PCIE_DL_ACTIVE) != 0u) &&
           ((reg & PCIE_MISC_PCIE_STATUS_PCIE_PHYLINKUP) != 0u);
}

static bool link_up(MmioRegion &rc) noexcept {
    return link_up_status(rc.rd32(PCIE_MISC_PCIE_STATUS));
}

/* OpenBSD: bcmpcie_mdio_read() */
static bool mdio_read(MmioRegion &rc, uint8_t port, uint16_t addr, uint32_t &data) noexcept {
    uint32_t reg = PCIE_RC_DL_MDIO_CMD_READ;
    reg |= static_cast<uint32_t>(port) << PCIE_RC_DL_MDIO_PORT_SHIFT;
    reg |= static_cast<uint32_t>(addr) << PCIE_RC_DL_MDIO_REGAD_SHIFT;
    rc.wr32(PCIE_RC_DL_MDIO_ADDR, reg);
    (void)rc.rd32(PCIE_RC_DL_MDIO_ADDR);

    uint32_t timo = 10u;
    for (; timo > 0u; --timo) {
        reg = rc.rd32(PCIE_RC_DL_MDIO_RD_DATA);
        if ((reg & PCIE_RC_DL_MDIO_DATA_DONE) != 0u) {
            break;
        }
        udelay(10u);
    }
    if (timo == 0u) {
        klog("[PI5-PCIE] mdio read timeout (addr=0x%x)\n", static_cast<uint32_t>(addr));
        return false;
    }

    data = reg & PCIE_RC_DL_MDIO_DATA_MASK;
    return true;
}

/* OpenBSD: bcmpcie_mdio_write() */
static bool mdio_write(MmioRegion &rc, uint8_t port, uint16_t addr, uint32_t data) noexcept {
    uint32_t reg = PCIE_RC_DL_MDIO_CMD_WRITE;
    reg |= static_cast<uint32_t>(port) << PCIE_RC_DL_MDIO_PORT_SHIFT;
    reg |= static_cast<uint32_t>(addr) << PCIE_RC_DL_MDIO_REGAD_SHIFT;
    rc.wr32(PCIE_RC_DL_MDIO_ADDR, reg);
    (void)rc.rd32(PCIE_RC_DL_MDIO_ADDR);

    rc.wr32(PCIE_RC_DL_MDIO_WR_DATA, data | PCIE_RC_DL_MDIO_DATA_DONE);
    uint32_t timo = 10u;
    for (; timo > 0u; --timo) {
        reg = rc.rd32(PCIE_RC_DL_MDIO_WR_DATA);
        if ((reg & PCIE_RC_DL_MDIO_DATA_DONE) == 0u) {
            break;
        }
        udelay(10u);
    }
    if (timo == 0u) {
        klog("[PI5-PCIE] mdio write timeout (addr=0x%x)\n", static_cast<uint32_t>(addr));
        return false;
    }

    return true;
}

// STEP rescal
/* OpenBSD: bcmstbrescal_reset() */
static void step_rescal(MmioRegion *rescal) noexcept {
    if (rescal == nullptr) {
        return;
    }

    rescal->wr32(RESCAL_START, rescal->rd32(RESCAL_START) | RESCAL_START_BIT);

    uint32_t timo = 10u;
    for (; timo > 0u; --timo) {
        const uint32_t status = rescal->rd32(RESCAL_STATUS);
        if ((status & RESCAL_STATUS_BIT) != 0u) {
            break;
        }
        udelay(100u);
    }

    if (timo == 0u) {
        klog("[PI5-PCIE] rescal timeout\n");
        return;
    }

    rescal->wr32(RESCAL_START, rescal->rd32(RESCAL_START) & ~RESCAL_START_BIT);
}

// STEP perst
/* OpenBSD: bcmpcie_perst() (BCM2712 branch) */
static void step_perst(MmioRegion &rc, bool assert_perst) noexcept {
    uint32_t reg = rc.rd32(PCIE_MISC_PCIE_CTRL);
    if (assert_perst) {
        reg &= ~PCIE_MISC_PCIE_CTRL_PCIE_PERSTB;
    } else {
        reg |= PCIE_MISC_PCIE_CTRL_PCIE_PERSTB;
    }
    rc.wr32(PCIE_MISC_PCIE_CTRL, reg);
}

// STEP bridge_reset
/* OpenBSD: bcmpcie_attach() (the delay), bcmpcie_reset_bridge(), bcmstbreset_reset(); edk2: PcieInitRc() */
static void step_bridge_reset(const Pcie1Blocks &blocks) noexcept {
    const uint32_t bank = blocks.bridge_id / 32u;
    const uint32_t bit = blocks.bridge_id % 32u;
    const bool have_bridge = (blocks.reset != nullptr) && (bank < blocks.reset_banks);

    if (have_bridge) {
        blocks.reset->wr32(sw_init_set(bank), 1u << bit);
    }
    udelay(200u);
    if (have_bridge) {
        blocks.reset->wr32(sw_init_clr(bank), 1u << bit);
    }
}

// STEP serdes_iddq
/* OpenBSD: bcmpcie_attach() */
static void step_clear_serdes_iddq(MmioRegion &rc) noexcept {
    uint32_t reg = rc.rd32(PCIE_HARD_DEBUG_7712);
    reg &= ~PCIE_HARD_DEBUG_SERDES_IDDQ;
    rc.wr32(PCIE_HARD_DEBUG_7712, reg);
    udelay(200u);
}

// STEP misc_ctrl
/* OpenBSD: bcmpcie_attach() */
static void step_misc_ctrl(MmioRegion &rc) noexcept {
    uint32_t reg = rc.rd32(PCIE_MISC_MISC_CTRL);
    reg &= ~PCIE_MISC_MISC_CTRL_MAX_BURST_SIZE_MASK;
    reg |= PCIE_MISC_MISC_CTRL_MAX_BURST_SIZE_512;
    reg |= PCIE_MISC_MISC_CTRL_SCB_ACCESS_EN;
    reg |= PCIE_MISC_MISC_CTRL_CFG_READ_UR_MODE;
    reg |= PCIE_MISC_MISC_CTRL_PCIE_RCB_64B_MODE;
    reg |= PCIE_MISC_MISC_CTRL_PCIE_RCB_MPS_MODE;
    rc.wr32(PCIE_MISC_MISC_CTRL, reg);
}

// STEP ubus_errors_and_timeouts
/* INTERFACE.md: never a bus error; edk2: PcieInitRc(); register names from OpenBSD bcm2711_pcie.c */
static void step_ubus_errors_and_timeouts(MmioRegion &rc) noexcept {
    uint32_t reg = rc.rd32(PCIE_MISC_UBUS_CTRL);
    reg |= PCIE_MISC_UBUS_CTRL_UBUS_PCIE_REPLY_ERR_DIS | PCIE_MISC_UBUS_CTRL_UBUS_PCIE_REPLY_DECERR_DIS;
    rc.wr32(PCIE_MISC_UBUS_CTRL, reg);
    rc.wr32(PCIE_MISC_UBUS_TIMEOUT, UBUS_TIMEOUT_VAL);
    rc.wr32(PCIE_MISC_RC_CONFIG_RETRY_TIMEOUT, RC_CONFIG_RETRY_TIMEOUT_VAL);
}

// STEP disable_msi_and_gisb_scb_windows
/* INTERFACE.md: message window unused; edk2: PcieInitRc() ("Disable GISB & SCB windows");
 * PCIE_MISC_RC_BAR3_CONFIG_LO from edk2 Bcm2712Pcie.h, other register names from OpenBSD bcm2711_pcie.c */
static void step_disable_msi_and_bar_windows(MmioRegion &rc) noexcept {
    rc.wr32(PCIE_MISC_MSI_BAR_CONFIG_LO, 0u);
    rc.wr32(PCIE_MISC_MSI_BAR_CONFIG_HI, 0u);

    uint32_t bar1 = rc.rd32(PCIE_MISC_RC_BAR1_CONFIG_LO);
    bar1 &= ~PCIE_MISC_RC_BAR1_CONFIG_SIZE_MASK;
    rc.wr32(PCIE_MISC_RC_BAR1_CONFIG_LO, bar1);

    uint32_t bar3 = rc.rd32(PCIE_MISC_RC_BAR3_CONFIG_LO);
    bar3 &= ~PCIE_MISC_RC_BAR_CONFIG_LO_SIZE_MASK;
    rc.wr32(PCIE_MISC_RC_BAR3_CONFIG_LO, bar3);
}

// STEP class_code
/* OpenBSD: bcmpcie_attach() */
static void step_class_code(MmioRegion &rc) noexcept {
    uint32_t reg = rc.rd32(PCIE_RC_CFG_PRIV1_ID_VAL3);
    reg &= ~PCIE_RC_CFG_PRIV1_ID_VAL3_CLASS_MASK;
    reg |= kBridgeClassCode;
    rc.wr32(PCIE_RC_CFG_PRIV1_ID_VAL3, reg);
}

// STEP endian_mode
/* edk2: PcieInitRc() ("PCIe->SCB little-endian mode for BAR"); names and values from Bcm2712Pcie.h
 * (PCIE_RC_CFG_VENDOR_VENDOR_SPECIFIC_REG1 also named in OpenBSD bcm2711_pcie.c) */
static void step_endian_mode(MmioRegion &rc) noexcept {
    uint32_t reg = rc.rd32(PCIE_RC_CFG_VENDOR_VENDOR_SPECIFIC_REG1);
    reg &= ~PCIE_RC_CFG_VENDOR_VENDOR_SPECIFIC_REG1_ENDIAN_MODE_BAR2_MASK;
    reg |= PCIE_RC_CFG_VENDOR_SPCIFIC_REG1_LITTLE_ENDIAN
           << PCIE_RC_CFG_VENDOR_VENDOR_SPECIFIC_REG1_ENDIAN_MODE_BAR2_SHIFT;
    rc.wr32(PCIE_RC_CFG_VENDOR_VENDOR_SPECIFIC_REG1, reg);
}

// STEP setup_bcm2712
/* OpenBSD: bcmpcie_setup_bcm2712() */
static bool step_setup_bcm2712(MmioRegion &rc) noexcept {
    struct MdioEntry {
        uint16_t addr;
        uint16_t data;
    };
    static constexpr MdioEntry kRegs[] = {
        {0x16u, 0x50b9u}, {0x17u, 0xbda1u}, {0x18u, 0x0094u}, {0x19u, 0x97b4u},
        {0x1bu, 0x5030u}, {0x1cu, 0x5030u}, {0x1eu, 0x0007u},
    };

    rc.wr32(PCIE_MISC_AXI_READ_ERROR_DATA, 0xffffffffu);

    if (!mdio_write(rc, 0u, MDIO_SET_ADDR, 0x1600u)) {
        klog("[PI5-PCIE] can't set refclk\n");
        return false;
    }
    for (size_t i = 0u; i < sizeof(kRegs) / sizeof(kRegs[0]); ++i) {
        if (!mdio_write(rc, 0u, kRegs[i].addr, kRegs[i].data)) {
            klog("[PI5-PCIE] can't set refclk\n");
            return false;
        }
    }

    udelay(100u);

    uint32_t reg = rc.rd32(PCIE_RC_PL_PHY_CTL_15);
    reg &= ~PCIE_RC_PL_PHY_CTL_15_PM_CLK_PERIOD_MASK;
    reg |= 18u << PCIE_RC_PL_PHY_CTL_15_PM_CLK_PERIOD_SHIFT;
    rc.wr32(PCIE_RC_PL_PHY_CTL_15, reg);
    return true;
}

// STEP speed_limit
/* edk2: PcieSetupLinkSpeed(); register names from edk2 Bcm2712Pcie.h; default Gen 2 from INTERFACE.md */
static void step_speed_limit(MmioRegion &rc, uint8_t max_gen) noexcept {
    uint8_t speed = max_gen;
    if (speed == 0u) {
        speed = 2u;
    } else if (speed > 3u) {
        speed = 3u;
    }

    uint16_t lctl2 = rc.rd16(BRCM_PCIE_CAP_REGS + PCIE_LINK_CONTROL_2);
    lctl2 = static_cast<uint16_t>((lctl2 & ~PCIE_LINK_CONTROL_2_TARGET_LINK_SPEED_MASK) | speed);
    rc.wr16(BRCM_PCIE_CAP_REGS + PCIE_LINK_CONTROL_2, lctl2);

    uint32_t lcap = rc.rd32(BRCM_PCIE_CAP_REGS + PCIE_LINK_CAPABILITIES);
    lcap = (lcap & ~PCIE_LINK_CAPABILITIES_SUPPORTED_LINK_SPEED_MASK) | static_cast<uint32_t>(speed);
    rc.wr32(BRCM_PCIE_CAP_REGS + PCIE_LINK_CAPABILITIES, lcap);
}

// STEP wait_link_up
/* OpenBSD: bcmpcie_attach() + bcmpcie_link_up() */
static bool step_wait_link_up(MmioRegion &rc) noexcept {
    constexpr uint32_t kPolls = 100u;
    constexpr uint32_t kPollMs = 1u;
    uint32_t last_status = 0u;
    for (uint32_t timo = kPolls; timo > 0u; --timo) {
        last_status = rc.rd32(PCIE_MISC_PCIE_STATUS);
        if (link_up_status(last_status)) {
            return true;
        }
        kpi_IOSleep(kPollMs);
    }

    klog("[PI5-PCIE] Link did not train after %u polls of %u ms (status=0x%08x)\n", kPolls, kPollMs,
         last_status);
    return false;
}

// STEP post_link_wait
/* PCIe base specification 6.6.1: 100 ms after training before the first config request (INTERFACE.md
 * asks for the specification's time; OpenBSD has no such wait). OpenBSD: bcmpcie_link_up() */
static bool step_post_link_wait(MmioRegion &rc) noexcept {
    kpi_IOSleep(100u);
    if (!link_up(rc)) {
        klog("[PI5-PCIE] Link dropped after training\n");
        return false;
    }
    return true;
}

// STEP setup_ssc
/* OpenBSD: bcmpcie_setup_ssc() */
static void step_setup_ssc(MmioRegion &rc, bool enable_ssc) noexcept {
    if (!enable_ssc) {
        return;
    }

    if (!mdio_write(rc, 0u, MDIO_SET_ADDR, MDIO_SSC_REGS_ADDR)) {
        klog("[PI5-PCIE] can't enable SSC\n");
        return;
    }

    uint32_t reg = 0u;
    if (!mdio_read(rc, 0u, MDIO_SSC_CNTL, reg)) {
        klog("[PI5-PCIE] can't enable SSC\n");
        return;
    }
    reg |= MDIO_SSC_CNTL_OVRD_VAL | MDIO_SSC_CNTL_OVRD_EN;
    if (!mdio_write(rc, 0u, MDIO_SSC_CNTL, reg)) {
        klog("[PI5-PCIE] can't enable SSC\n");
        return;
    }
    kpi_IOSleep(1u);

    if (!mdio_read(rc, 0u, MDIO_SSC_STATUS, reg)) {
        klog("[PI5-PCIE] can't enable SSC\n");
        return;
    }

    if (((reg & MDIO_SSC_STATUS_SSC) == 0u) || ((reg & MDIO_SSC_STATUS_PLL_LOCK) == 0u)) {
        klog("[PI5-PCIE] can't enable SSC\n");
    }
}

// STEP outbound_window0
/* OpenBSD: bcmpcie_setup_outbound(); INTERFACE.md: CPU 0x1B00000000 -> PCIe 0, size 1 GiB */
static void step_outbound_window0(MmioRegion &rc) noexcept {
    const uint64_t cpu_base = OUTBOUND_WIN0_CPU_BASE;
    const uint64_t cpu_limit = OUTBOUND_WIN0_CPU_BASE + OUTBOUND_WIN0_SIZE - 1ULL;
    const uint64_t pci_base = OUTBOUND_WIN0_PCI_BASE;

    rc.wr32(PCIE_MISC_CPU_2_PCIE_MEM_WIN0_LO, static_cast<uint32_t>(pci_base));
    rc.wr32(PCIE_MISC_CPU_2_PCIE_MEM_WIN0_HI, static_cast<uint32_t>(pci_base >> 32));
    rc.wr32(PCIE_MISC_CPU_2_PCIE_MEM_WIN0_BASE_LIMIT, bridge_memory_window(cpu_base, cpu_limit));
    rc.wr32(PCIE_MISC_CPU_2_PCIE_MEM_WIN0_BASE_HI, static_cast<uint32_t>(cpu_base >> 32));
    rc.wr32(PCIE_MISC_CPU_2_PCIE_MEM_WIN0_LIMIT_HI, static_cast<uint32_t>(cpu_limit >> 32));
}

// STEP configure_endpoint
/* INTERFACE.md: configure_endpoint() must return true */
static bool step_configure_endpoint(MmioRegion &rc) noexcept {
    if (!configure_endpoint(rc)) {
        klog("[PI5-PCIE] configure_endpoint failed\n");
        return false;
    }
    return true;
}

// STEP log_link_up
/* INTERFACE.md: log speed/width from 32-bit word at 0xbc; edk2: PcieWaitForLinkUp() + Bcm2712Pcie.h */
static void step_log_link_up(MmioRegion &rc) noexcept {
    const uint32_t word = rc.rd32(PCIE_LINK_STATUS_WORD_OFF);
    const uint32_t link_status = word >> 16;
    const uint32_t speed = link_status & PCIE_LINK_STATUS_LINK_SPEED_MASK;
    const uint32_t width =
        (link_status & PCIE_LINK_STATUS_LINK_WIDTH_MASK) >> PCIE_LINK_STATUS_LINK_WIDTH_SHIFT;
    klog("[PI5-PCIE] PCIe1 link up: Gen%u x%u\n", speed, width);
}

bool bring_up_pcie1_with(MmioRegion &rc, const Pcie1Blocks &blocks, uint8_t max_gen) noexcept {
    // STEP 1: rescal
    step_rescal(blocks.rescal);

    // STEP 2: assert_perst
    step_perst(rc, true);

    // STEP 3: bridge_reset
    step_bridge_reset(blocks);

    // STEP 4: clear_serdes_iddq
    step_clear_serdes_iddq(rc);

    // STEP 5: misc_ctrl
    step_misc_ctrl(rc);

    // STEP 6: ubus_errors_and_timeouts
    step_ubus_errors_and_timeouts(rc);

    // STEP 7: disable_msi_and_bar_windows
    step_disable_msi_and_bar_windows(rc);

    // STEP 8: class_code
    step_class_code(rc);

    // STEP 9: endian_mode
    step_endian_mode(rc);

    // STEP 10: setup_bcm2712
    const bool refclk_ok = step_setup_bcm2712(rc);

    // STEP 11: speed_limit
    step_speed_limit(rc, max_gen);

    // STEP 12: deassert_perst
    step_perst(rc, false);

    // STEP 13: wait_link_up
    if (!step_wait_link_up(rc)) {
        return false;
    }

    if (!refclk_ok) {
        /* OpenBSD bcmpcie_attach() goes on here; we don't, asked for by the integrator
         * (WISHES.md point 4), since nobody has checked that clock. */
        klog("[PI5-PCIE] Link came up with reference clock not set up\n");
        return false;
    }

    // STEP 14: post_link_wait
    if (!step_post_link_wait(rc)) {
        return false;
    }

    // STEP 15: setup_ssc
    step_setup_ssc(rc, blocks.enable_ssc);

    // STEP 16: outbound_window0
    step_outbound_window0(rc);

    // STEP 17: configure_endpoint
    if (!step_configure_endpoint(rc)) {
        return false;
    }

    // STEP 18: log_link_up
    step_log_link_up(rc);
    return true;
}

bool bring_up_pcie1(MmioRegion &rc, uint8_t max_gen) noexcept {
    return bring_up_pcie1_with(rc, Pcie1Blocks{}, max_gen);
}

/* OpenBSD: bcmpcie_conf_read() + bcmpcie_make_tag(). INTERFACE.md: all ones without an answer,
 * never a bus error, so nothing is sent while the link is down (bcmpcie_link_up()). */
uint32_t ep_rd32(MmioRegion &rc, uint16_t off) noexcept {
    if (off > 0xfffu || !link_up(rc)) {
        return 0xffffffffu;
    }
    const uint32_t reg = static_cast<uint32_t>(off) & 0xffcu;
    rc.wr32(PCIE_EXT_CFG_INDEX, EP_CFG_TAG);
    return rc.rd32(PCIE_EXT_CFG_DATA + reg);
}

/* OpenBSD: bcmpcie_conf_write() + bcmpcie_make_tag();
 * read back PCIE_EXT_CFG_INDEX to flush the write (as bcmpcie_mdio_write()). */
void ep_wr32(MmioRegion &rc, uint16_t off, uint32_t val) noexcept {
    if (off > 0xfffu || !link_up(rc)) {
        return;
    }
    const uint32_t reg = static_cast<uint32_t>(off) & 0xffcu;
    rc.wr32(PCIE_EXT_CFG_INDEX, EP_CFG_TAG);
    rc.wr32(PCIE_EXT_CFG_DATA + reg, val);
    (void)rc.rd32(PCIE_EXT_CFG_INDEX);
}

} // namespace malum::pcie
