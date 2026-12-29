// SPDX-License-Identifier: MIT
/* Host unit tests for drivers/experimental/rk3588/rk3588_rtl8125_proto.hpp.
 * Uses always-active runtime checks (never NDEBUG-stripped assert()). */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "rk3588_rtl8125_proto.hpp"

#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                                  \
            exit(1);                                                                                         \
        }                                                                                                    \
    } while (0)

int main() {
    using namespace malum::rk3588_rtl8125;

    /* 1. PCIe LTSSM, iATU CFG0, VID:DID, BAR2 decoding & CPU PA translation */
    CHECK(ltssm_link_up(kPcieLtssmLinkUpMask | kPcieLtssmStateL0));
    CHECK(!ltssm_link_up(kPcieLtssmStateL0));
    CHECK(!ltssm_link_up(kPcieLtssmLinkUpMask | 0x02u));
    CHECK(atu_cfg0_target(0x41u, 0u, 0u) == 0x41000000u);
    CHECK(is_supported_rtl8125_id(0x812510ECu));
    CHECK(!is_supported_rtl8125_id(0x816810ECu));

    uint64_t bar = 0ULL;
    CHECK(decode_pci_mem_bar(0xF4200004u, 0u, bar) && bar == 0xF4200000ULL);
    CHECK(decode_pci_mem_bar(0x40000004u, 0x00000000u, bar) && bar == 0x40000000ULL);
    CHECK(!decode_pci_mem_bar(0x00000001u, 0u, bar)); /* I/O BAR rejected */
    CHECK(!decode_pci_mem_bar(0x00000000u, 0u, bar)); /* zero BAR rejected */
    CHECK(!decode_pci_mem_bar(0xFFFFFFFFu, 0u, bar));

    CHECK(pci_bar_to_cpu_pa(0xF4200000ULL, kRtl8125MmioSize) == 0x00F4200000ULL);
    CHECK(pci_bar_to_cpu_pa(0x40000000ULL, kRtl8125MmioSize) == 0x0A00000000ULL);
    CHECK(pci_bar_to_cpu_pa(0x10000000ULL, kRtl8125MmioSize) == 0ULL);
    CHECK(pci_bar_to_cpu_pa(UINT64_MAX - 16ULL, 64ULL) == 0ULL);

    /* 2. RGE_PHYSTAT decoding (2.5G / 1G / 100M / 10M / down / PCIe fault) */
    {
        const PhyLink p2500 = decode_phy_status(kPhyStatLink | kPhyStat2500Mbps | kPhyStatFdx);
        CHECK(p2500.up && p2500.speed_mbps == 2500u && p2500.full_duplex && !p2500.hw_fault);
        const PhyLink p1000 = decode_phy_status(kPhyStatLink | kPhyStat1000Mbps | kPhyStatFdx);
        CHECK(p1000.up && p1000.speed_mbps == 1000u && p1000.full_duplex);
        const PhyLink p100 = decode_phy_status(kPhyStatLink | kPhyStat100Mbps);
        CHECK(p100.up && p100.speed_mbps == 100u && !p100.full_duplex);
        const PhyLink pdown = decode_phy_status(0u);
        CHECK(!pdown.up && pdown.speed_mbps == 0u && !pdown.hw_fault);
        const PhyLink pfault = decode_phy_status(0xFFFFu);
        CHECK(!pfault.up && pfault.hw_fault);
    }

    /* 2b. RTL8125B RGE_RXCFG bitmask (RGE_RXCFG_CONFIG_8125B without RGE_RXCFG_ENBDESCV1 + filters) */
    CHECK(kRxCfgConfig8125b == 0x41000C00u);
    CHECK((kRxCfgConfig8125b & ~kRxCfgEnbDescV1) == 0x40000C00u);
    CHECK(build_rx_config(false) == 0x40000C0Eu);
    CHECK(build_rx_config(true) == 0x40000C0Fu);
    CHECK((build_rx_config(false) & kRxCfgEnbDescV1) == 0u);
    CHECK((build_rx_config(true) & kRxCfgAllPhys) == kRxCfgAllPhys);

    /* 3. RX/TX descriptors & RGE_PHYOCP encoding */
    CHECK(encode_rx_desc_cmdsts(2048u, true) == (kDescOwn | kDescEor | 2048u));
    uint32_t flen = 0u;
    CHECK(decode_rx_desc(kDescSof | kDescEof | 64u, 2044u, flen) && flen == 60u);
    CHECK(!decode_rx_desc(kDescOwn | kDescSof | kDescEof | 64u, 2044u, flen));
    CHECK(!decode_rx_desc(kDescSof | kDescEof | kRxDescErrSum | 64u, 2044u, flen));
    CHECK(!decode_rx_desc(kDescSof | kDescEof | 16u, 2044u, flen)); /* < hdr+fcs */

    CHECK(encode_tx_desc_cmdsts(1514u, true, true, false) == (kDescOwn | kDescSof | kDescEof | 1514u));
    CHECK(is_valid_ocp_reg(kOcpPhyBmcr) && !is_valid_ocp_reg(0u) && !is_valid_ocp_reg(0xA401u));
    CHECK(encode_phy_ocp_read(kOcpPhyBmcr) == (static_cast<uint32_t>(kOcpPhyBmcr >> 1) << kPhyOcpAddrShift));
    CHECK(encode_phy_ocp_write(kOcpPhyBmcr, 0x1200u) ==
          (kPhyOcpBusy | (static_cast<uint32_t>(kOcpPhyBmcr >> 1) << kPhyOcpAddrShift) | 0x1200u));

    /* 4. MAC validation & fallback */
    uint8_t mac[6] = {};
    CHECK(!is_valid_unicast_mac(mac));
    const uint8_t bcast[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    CHECK(!is_valid_unicast_mac(bcast));
    fill_fallback_mac(mac);
    CHECK(is_valid_unicast_mac(mac) && (mac[0] & 0x03u) == 0x02u);

    /* 5. TxBouncePool (exact 8-slot 16 KiB page bound) & page-boundary chunk splitter */
    TxBouncePool pool{};
    for (uint8_t i = 0u; i < kTxLinSlots; ++i) {
        CHECK(pool.has_free());
        CHECK(pool.alloc() == i);
    }
    CHECK(!pool.has_free());
    CHECK(pool.alloc() == kTxLinNoSlot);
    CHECK(check_submit(0u, 0u, 1u, true, pool) == SubmitBlock::LinBusy);
    pool.free(3u);
    CHECK(pool.has_free() && pool.alloc() == 3u);

    uintptr_t vas[4] = {};
    uint32_t lens[4] = {};
    uint32_t n = 0u;
    CHECK(split_page_chunks(0x3F00u, 0x200u, 0x4000u, vas, lens, 4u, n) && n == 2u);
    CHECK(vas[0] == 0x3F00u && lens[0] == 0x100u && vas[1] == 0x4000u && lens[1] == 0x100u);
    CHECK(!split_page_chunks(0x3F00u, 0x200u, 0x4000u, vas, lens, 1u, n));

    return 0;
}
