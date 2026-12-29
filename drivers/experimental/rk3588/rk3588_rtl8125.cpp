// SPDX-License-Identifier: MIT
/* RK3588 PCIe (pcie@fe190000) Realtek RTL8125B 2.5GbE (en0) driver for macOS 27.2.1.
 *
 * Architecture:
 *   - Expects U-Boot `pci enum` to have enabled pcie@fe190000 clocks, CombPHY, PERST#, and LTSSM.
 *   - Verifies LTSSM L0 link, reads PCI config space via unrolled Synopsys DWC iATU CFG0, confirms
 *     Realtek RTL8125 (10ec:8125), enables Memory Space + Bus Master (INTx disabled), maps BAR2.
 *   - Uses 256-slot RX/TX uncached 16-byte 64-bit DMA descriptor rings (RSS/desc-v3 disabled),
 *     zero-copy RX mbufs, scatter-gather TX with page-boundary splitting + 8x2 KiB bounce pool,
 *     and a 1 ms polling worker thread (safe on single-core RK3588 bring-up).
 *   - Shares BSD ifnet en0 attachment and IORegistry IOEthernetInterface via rk3588_eth.hpp.
 *   - Register layout verified against OpenBSD sys/dev/pci/if_rgereg.h (ISC, Copyright Kevin Lo).
 */

#include "ethernet_link.hpp"
#include "rk3588_eth.hpp"
#include "rk3588_rtl8125.hpp"
#include "rk3588_rtl8125_proto.hpp"
#include "vma2_kpi.hpp"

namespace malum::rk3588_rtl8125 {
namespace {

using namespace malum::rk3588_eth;

inline void dmb_ld() noexcept {
    __asm__ volatile("dmb ld" ::: "memory");
}
inline void dsb_ld() noexcept {
    __asm__ volatile("dsb ld" ::: "memory");
}
inline void dsb_st() noexcept {
    __asm__ volatile("dsb st" ::: "memory");
}
inline void dsb_sy() noexcept {
    __asm__ volatile("dsb sy" ::: "memory");
}

class ScopedIoLock {
  public:
    explicit ScopedIoLock(IOLock *lock) noexcept : lock_(lock) {
        if (lock_) kpi_IOLockLock(lock_);
    }
    ~ScopedIoLock() noexcept {
        if (lock_) kpi_IOLockUnlock(lock_);
    }
    ScopedIoLock(const ScopedIoLock &) = delete;
    ScopedIoLock &operator=(const ScopedIoLock &) = delete;

  private:
    IOLock *lock_;
};

struct UncachedDmaRegion {
    IOBufferMemoryDescriptor *md = nullptr;
    uintptr_t va = 0u;
    uint64_t phys = 0ULL;
    size_t size = 0u;

    bool alloc(size_t bytes, size_t alignment) noexcept {
        md = kpi_IOBufferMemoryDescriptor_withOptions(kIODirectionInOut, bytes, alignment);
        if (!md) return false;
        auto *base_md = reinterpret_cast<IOMemoryDescriptor *>(md);
        if (kpi_IOGeneralMemoryDescriptor_prepare(base_md, kIODirectionInOut) != kIOReturnSuccess) {
            kpi_OSObject_release(reinterpret_cast<const OSObject *>(md));
            md = nullptr;
            return false;
        }
        IOByteCount seg_len = 0u;
        phys = kpi_IOGeneralMemoryDescriptor_getPhysicalSegment(base_md, 0u, &seg_len, 0u);
        if (phys == 0ULL || seg_len < bytes) {
            release();
            return false;
        }
        void *cached = kpi_IOBufferMemoryDescriptor_getBytesNoCopy(md);
        if (cached) {
            mem_zero(cached, bytes);
            cpu_cache_clean_inv(cached, bytes);
        }
        va = kpi_ml_io_map(phys, bytes);
        if (va == 0u) {
            release();
            return false;
        }
        size = bytes;
        return true;
    }

    void release() noexcept {
        if (md) {
            kpi_IOGeneralMemoryDescriptor_complete(reinterpret_cast<IOMemoryDescriptor *>(md),
                                                   kIODirectionInOut);
            kpi_OSObject_release(reinterpret_cast<const OSObject *>(md));
            md = nullptr;
        }
        va = 0u;
        phys = 0ULL;
        size = 0u;
    }

    template <typename T> T *as() const noexcept { return reinterpret_cast<T *>(va); }
};

struct TxSlotMeta {
    mbuf_t mbuf;
    uint16_t desc_count;
    uint16_t byte_len;
    uint8_t tx_lin_slot;
};

struct TxFreeBatch {
    static constexpr uint32_t kCap = 64u;
    mbuf_t items[kCap];
    uint32_t count = 0u;

    void flush() noexcept {
        for (uint32_t i = 0u; i < count; ++i)
            kpi_mbuf_freem(items[i]);
        count = 0u;
    }
};

struct DriverState {
    MmioRegion mmio;
    IOLock *tx_lock;
    ifnet_t ifp;

    UncachedDmaRegion rx_ring_dma;
    UncachedDmaRegion tx_ring_dma;
    IOBufferMemoryDescriptor *tx_lin_md;

    RtlDesc *rx_ring;
    RtlDesc *tx_ring;
    uint8_t *tx_lin_va;
    uint64_t rx_ring_pa;
    uint64_t tx_ring_pa;
    uint64_t tx_lin_pa;
    TxBouncePool tx_lin_pool;

    mbuf_t rx_mbufs[kRxRingSize];
    TxSlotMeta tx_meta[kTxRingSize];
    uint32_t rx_tail;
    uint32_t tx_head;
    uint32_t tx_tail;

    uint8_t mac[6];
    uint32_t mtu;
    uint32_t speed_mbps;
    bool full_duplex;
    bool link_up;
    bool hw_fault;
    bool promisc;
    bool running;
    bool rx_polling;
    bool online;
    uint64_t rx_packets;
    uint64_t tx_packets;
    uint64_t rx_drops;
    uint64_t tx_drops;
};

DriverState *g_drv = nullptr;
/* Worker touches no allocated state until startup transitions from Pending to Ready. */
enum Startup : unsigned { Pending, Ready, Aborted };
unsigned g_startup = Pending;
bool g_halting = false;
bool g_worker_gone = false;

inline uint8_t mmio_rd8(const MmioRegion &r, uint32_t off) noexcept {
    const uint8_t v = *(r.raw() + off);
    dmb_ld();
    return v;
}

inline void mmio_wr8(const MmioRegion &r, uint32_t off, uint8_t val) noexcept {
    dsb_st();
    *(r.raw() + off) = val;
    dsb_sy();
}

bool program_atu_outbound(const MmioRegion &atu, uint32_t index, uint32_t type, uint64_t cpu_base,
                          uint64_t pci_target, uint64_t size) noexcept {
    if (size == 0ULL) return false;
    const uint32_t off = index * kAtuRegionStride;
    const uint64_t limit = cpu_base + size - 1ULL;
    atu.wr32(off + kAtuLowerBase, static_cast<uint32_t>(cpu_base & 0xFFFFFFFFULL));
    atu.wr32(off + kAtuUpperBase, static_cast<uint32_t>(cpu_base >> 32));
    atu.wr32(off + kAtuLowerLimit, static_cast<uint32_t>(limit & 0xFFFFFFFFULL));
    atu.wr32(off + kAtuUpperLimit, static_cast<uint32_t>(limit >> 32));
    atu.wr32(off + kAtuLowerTarget, static_cast<uint32_t>(pci_target & 0xFFFFFFFFULL));
    atu.wr32(off + kAtuUpperTarget, static_cast<uint32_t>(pci_target >> 32));
    atu.wr32(off + kAtuCtrl1, type);
    atu.wr32(off + kAtuCtrl2, kAtuEnable);
    for (uint32_t i = 0u; i < 1000u; ++i) {
        if ((atu.rd32(off + kAtuCtrl2) & kAtuEnable) != 0u) return true;
        udelay(5u);
    }
    return false;
}

uint64_t discover_rtl8125_mmio() noexcept {
    MmioRegion apb{}, dbi{}, atu{}, cfg{};
    if (!apb.map(kPcieApbPhys, 0x1000u) || !dbi.map(kPcieDbiPhys, 0x1000u) ||
        !atu.map(kPcieAtuPhys, 0x1000u) || !cfg.map(kPcieCfgPhys, kPcieCfgSize)) {
        klog("[RK3588-ETH] failed to map pcie@fe190000 regions\n");
        return 0ULL;
    }

    const uint32_t ltssm = apb.rd32(kPcieClientLtssmStatus);
    if (!ltssm_link_up(ltssm)) {
        klog("[RK3588-ETH] pcie@fe190000 link not up (LTSSM=0x%08x; ensure U-Boot runs `pci enum`)\n", ltssm);
        return 0ULL;
    }

    const uint32_t rc_vid = dbi.rd32(kPciRegVidDid);
    const uint32_t rc_cmd = dbi.rd32(kPciRegCmd);
    const uint32_t rc_bus = dbi.rd32(kPciRegPrimaryBus);
    if ((rc_cmd & (kPciCmdMemEnable | kPciCmdBusMaster)) != (kPciCmdMemEnable | kPciCmdBusMaster)) {
        dbi.wr32(kPciRegCmd, rc_cmd | kPciCmdMemEnable | kPciCmdBusMaster);
    }
    const uint8_t sec_bus = static_cast<uint8_t>((rc_bus >> 8) & 0xFFu);
    const uint8_t probe_bus = (sec_bus != 0u) ? sec_bus : 0x41u;

    if (!program_atu_outbound(atu, 0u, kAtuTypeCfg0, kPcieCfgPhys, atu_cfg0_target(probe_bus, 0u, 0u),
                              kPcieCfgSize)) {
        klog("[RK3588-ETH] outbound iATU0 CFG0 enable timeout\n");
        return 0ULL;
    }

    const uint32_t ep_vid = cfg.rd32(kPciRegVidDid);
    const uint32_t ep_cmd = cfg.rd32(kPciRegCmd);
    const uint32_t bar2_lo = cfg.rd32(kPciRegBar2Lo);
    const uint32_t bar2_hi = cfg.rd32(kPciRegBar2Hi);
    klog("[RK3588-ETH] pcie@fe190000 LTSSM=0x%08x RC=%08x bus=%08x EP=%08x cmd=0x%04x BAR2=%08x:%08x\n",
         ltssm, rc_vid, rc_bus, ep_vid, ep_cmd & 0xFFFFu, bar2_hi, bar2_lo);

    if (!is_supported_rtl8125_id(ep_vid)) {
        klog("[RK3588-ETH] unsupported/missing PCIe NIC at bus 0x%02x (VID:DID=0x%08x)\n", probe_bus, ep_vid);
        return 0ULL;
    }

    uint64_t bar2_pci = 0ULL;
    if (!decode_pci_mem_bar(bar2_lo, bar2_hi, bar2_pci)) {
        bar2_pci = kPcieMmio32Pci;
        cfg.wr32(kPciRegBar2Lo, static_cast<uint32_t>(bar2_pci));
        cfg.wr32(kPciRegBar2Hi, 0u);
    }

    const uint64_t cpu_pa = pci_bar_to_cpu_pa(bar2_pci, kRtl8125MmioSize);
    if (cpu_pa == 0ULL) {
        klog("[RK3588-ETH] BAR2 PCI 0x%llx outside pcie@fe190000 ranges\n",
             static_cast<unsigned long long>(bar2_pci));
        return 0ULL;
    }

    bool covered = false;
    for (uint32_t idx = 1u; idx <= 3u; ++idx) {
        const uint32_t off = idx * kAtuRegionStride;
        const uint32_t c1 = atu.rd32(off + kAtuCtrl1);
        const uint32_t c2 = atu.rd32(off + kAtuCtrl2);
        if ((c2 & kAtuEnable) == 0u || (c1 & 0x1Fu) != kAtuTypeMem) continue;
        const uint64_t base =
            (static_cast<uint64_t>(atu.rd32(off + kAtuUpperBase)) << 32) | atu.rd32(off + kAtuLowerBase);
        const uint64_t limit =
            (static_cast<uint64_t>(atu.rd32(off + kAtuUpperLimit)) << 32) | atu.rd32(off + kAtuLowerLimit);
        const uint64_t tgt =
            (static_cast<uint64_t>(atu.rd32(off + kAtuUpperTarget)) << 32) | atu.rd32(off + kAtuLowerTarget);
        if (cpu_pa >= base && (cpu_pa + kRtl8125MmioSize - 1ULL) <= limit &&
            tgt + (cpu_pa - base) == bar2_pci) {
            covered = true;
            break;
        }
    }
    if (!covered && !program_atu_outbound(atu, 1u, kAtuTypeMem, cpu_pa, bar2_pci, 0x10000ULL)) {
        klog("[RK3588-ETH] outbound iATU1 MEM enable timeout\n");
        return 0ULL;
    }

    const uint32_t new_cmd = (ep_cmd & 0xFFFF0000u) | (ep_cmd & 0xFFFFu) | kPciCmdMemEnable |
                             kPciCmdBusMaster | kPciCmdIntxDisable;
    cfg.wr32(kPciRegCmd, new_cmd);
    return cpu_pa;
}

void read_mac_hw(uint8_t out_mac[6], uint32_t reg_lo, uint32_t reg_hi) noexcept {
    const uint32_t lo = g_drv->mmio.rd32(reg_lo);
    const uint32_t hi = g_drv->mmio.rd32(reg_hi);
    out_mac[0] = static_cast<uint8_t>(lo & 0xFFu);
    out_mac[1] = static_cast<uint8_t>((lo >> 8) & 0xFFu);
    out_mac[2] = static_cast<uint8_t>((lo >> 16) & 0xFFu);
    out_mac[3] = static_cast<uint8_t>((lo >> 24) & 0xFFu);
    out_mac[4] = static_cast<uint8_t>(hi & 0xFFu);
    out_mac[5] = static_cast<uint8_t>((hi >> 8) & 0xFFu);
}

void write_mac_hw(const uint8_t mac[6]) noexcept { /* rge_set_macaddr() */
    const uint32_t lo = static_cast<uint32_t>(mac[0]) | (static_cast<uint32_t>(mac[1]) << 8) |
                        (static_cast<uint32_t>(mac[2]) << 16) | (static_cast<uint32_t>(mac[3]) << 24);
    const uint32_t hi = static_cast<uint32_t>(mac[4]) | (static_cast<uint32_t>(mac[5]) << 8);
    mmio_wr8(g_drv->mmio, kRegEeCmd, mmio_rd8(g_drv->mmio, kRegEeCmd) | kEeCmdWriteCfg);
    g_drv->mmio.wr32(kRegMac0, lo);
    g_drv->mmio.wr32(kRegMac4, hi);
    mmio_wr8(g_drv->mmio, kRegEeCmd, mmio_rd8(g_drv->mmio, kRegEeCmd) & ~kEeCmdWriteCfg);
}

bool phy_ocp_read(uint16_t reg, uint16_t &out_val) noexcept { /* rge_read_phy_ocp() */
    if (!is_valid_ocp_reg(reg)) return false;
    g_drv->mmio.wr32(kRegPhyOcp, encode_phy_ocp_read(reg));
    for (uint32_t i = 0u; i < 50u; ++i) {
        const uint32_t v = g_drv->mmio.rd32(kRegPhyOcp);
        if ((v & kPhyOcpBusy) != 0u) {
            out_val = static_cast<uint16_t>(v & kPhyOcpDataMask);
            return true;
        }
        udelay(10u);
    }
    return false;
}

bool phy_ocp_write(uint16_t reg, uint16_t val) noexcept { /* rge_write_phy_ocp() */
    if (!is_valid_ocp_reg(reg)) return false;
    g_drv->mmio.wr32(kRegPhyOcp, encode_phy_ocp_write(reg, val));
    for (uint32_t i = 0u; i < 50u; ++i) {
        if ((g_drv->mmio.rd32(kRegPhyOcp) & kPhyOcpBusy) == 0u) return true;
        udelay(10u);
    }
    return false;
}

/* Cold-boot RTL8125B can remain in 100M WoL power-save until 1000/2500Base-T advertisement is
 * enabled and auto-negotiation is restarted asynchronously via RGE_PHYOCP (0xB8). */
void configure_phy_full_speed() noexcept { /* rge_ifmedia_upd() */
    uint16_t id1 = 0u, id2 = 0u, bmcr = 0u, adv = 0u, ctrl1000 = 0u, adv2500 = 0u;
    const bool ok = phy_ocp_read(kOcpPhyId1, id1) && phy_ocp_read(kOcpPhyId2, id2) &&
                    phy_ocp_read(kOcpPhyBmcr, bmcr) && phy_ocp_read(kOcpPhyAdv, adv) &&
                    phy_ocp_read(kOcpPhyCtrl1000, ctrl1000) && phy_ocp_read(kOcpPhy2500Adv, adv2500);
    if (!ok) {
        klog("[RK3588-ETH] PHYOCP read timeout; leaving bootloader PHY speed as-is\n");
        return;
    }
    klog("[RK3588-ETH] PHY ID=%04x:%04x pre(BMCR=0x%04x ADV=0x%04x CTRL1000=0x%04x ADV2500=0x%04x)\n", id1,
         id2, bmcr, adv, ctrl1000, adv2500);

    const uint16_t new_ctrl1000 = static_cast<uint16_t>((ctrl1000 & ~kAdv1000FullHalf) | kAdv1000FullHalf);
    const uint16_t new_adv2500 = static_cast<uint16_t>(adv2500 | kAdv2500Full);
    const uint16_t new_bmcr =
        static_cast<uint16_t>((bmcr & ~kBmcrPowerDown) | kBmcrAnEnable | kBmcrAnRestart);

    (void)phy_ocp_write(kOcpPhyAdv, kAdv10_100FullPause);
    (void)phy_ocp_write(kOcpPhyCtrl1000, new_ctrl1000);
    (void)phy_ocp_write(kOcpPhy2500Adv, new_adv2500);
    (void)phy_ocp_write(kOcpPhyBmcr, new_bmcr);
    klog("[RK3588-ETH] PHY auto-neg restarted (10/100/1000/2500Base-T advertised)\n");
}

bool csi_rw(uint32_t off, bool write, uint32_t &val) noexcept { /* rge_read_csi() / rge_write_csi() */
    if (write) g_drv->mmio.wr32(kRegCsiDr, val);
    const uint32_t cmd =
        (off & kCsiArAddrMask) | (kCsiArByteEn << kCsiArByteEnShift) | (write ? kCsiArBusy : 0u);
    g_drv->mmio.wr32(kRegCsiAr, cmd);
    for (uint32_t i = 0u; i < 100u; ++i) {
        const uint32_t st = g_drv->mmio.rd32(kRegCsiAr);
        if (write ? ((st & kCsiArBusy) == 0u) : ((st & kCsiArBusy) != 0u)) {
            if (!write) val = g_drv->mmio.rd32(kRegCsiDr);
            return true;
        }
        udelay(10u);
    }
    return false;
}

/* Disable PCIe Relaxed Ordering & No-Snoop so RX descriptor status cannot overtake frame writes. */
void keep_writes_in_order() noexcept {
    uint32_t before = 0u, after = 0u, next = 0u;
    if (csi_rw(kPciDevCtl, false, before) &&
        ((next = (before & 0xFFFFu) & ~(kPciDevCtlRelaxedOrder | kPciDevCtlNoSnoop)),
         csi_rw(kPciDevCtl, true, next)) &&
        csi_rw(kPciDevCtl, false, after) && (after & (kPciDevCtlRelaxedOrder | kPciDevCtlNoSnoop)) == 0u) {
        klog("[RK3588-ETH] PCIe writes ordered (DevCtl=0x%04x, was 0x%04x)\n", after & 0xFFFFu,
             before & 0xFFFFu);
    } else {
        klog("[RK3588-ETH] WARN: PCIe DevCtl RelaxedOrdering/NoSnoop clear failed (0x%04x)\n",
             after & 0xFFFFu);
    }
}

bool reset_nic() noexcept { /* rge_hw_reset() / rge_reset() */
    g_drv->mmio.wr32(kRegImr, 0u);
    g_drv->mmio.wr32(kRegIsr, g_drv->mmio.rd32(kRegIsr));
    mmio_wr8(g_drv->mmio, kRegCmd, kCmdReset);
    for (uint32_t i = 0u; i < 1000u; ++i) {
        if ((mmio_rd8(g_drv->mmio, kRegCmd) & kCmdReset) == 0u) return true;
        udelay(100u);
    }
    return false;
}

mbuf_t alloc_rx_mbuf(uint64_t *out_pa) noexcept {
    mbuf_t m = nullptr;
    unsigned int one_chunk = 1u;
    if (kpi_mbuf_allocpacket(kMbufDontWait, kRxBufSize, &one_chunk, &m) != 0 || !m) return nullptr;
    void *data = kpi_mbuf_data(m);
    if (!data) {
        kpi_mbuf_freem(m);
        return nullptr;
    }
    const uint64_t pa = kpi_mbuf_data_to_physical(data);
    if (!pa) {
        kpi_mbuf_freem(m);
        return nullptr;
    }
    cpu_cache_clean_inv(data, kRxBufSize);
    *out_pa = pa;
    return m;
}

void arm_rx_desc(uint32_t idx, uint64_t dma_pa) noexcept {
    RtlDesc &d = g_drv->rx_ring[idx];
    d.extsts = 0u;
    d.addr_lo = static_cast<uint32_t>(dma_pa & 0xFFFFFFFFULL);
    d.addr_hi = static_cast<uint32_t>(dma_pa >> 32);
    dsb_st();
    d.cmdsts = encode_rx_desc_cmdsts(kRxBufSize, idx == (kRxRingSize - 1u));
    dsb_st();
}

void release_rings() noexcept {
    for (uint32_t i = 0u; i < kRxRingSize; ++i) {
        if (g_drv->rx_mbufs[i]) {
            kpi_mbuf_freem(g_drv->rx_mbufs[i]);
            g_drv->rx_mbufs[i] = nullptr;
        }
    }
    if (g_drv->tx_lin_md) {
        kpi_IOGeneralMemoryDescriptor_complete(reinterpret_cast<IOMemoryDescriptor *>(g_drv->tx_lin_md),
                                               kIODirectionInOut);
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(g_drv->tx_lin_md));
        g_drv->tx_lin_md = nullptr;
    }
    g_drv->rx_ring_dma.release();
    g_drv->tx_ring_dma.release();
}

bool init_rings() noexcept {
    if (!g_drv->rx_ring_dma.alloc(kHostPageSize, kHostPageSize) ||
        !g_drv->tx_ring_dma.alloc(kHostPageSize, kHostPageSize)) {
        release_rings();
        return false;
    }
    g_drv->tx_lin_md =
        kpi_IOBufferMemoryDescriptor_withOptions(kIODirectionInOut, kHostPageSize, kHostPageSize);
    if (!g_drv->tx_lin_md) {
        release_rings();
        return false;
    }
    auto *md = reinterpret_cast<IOMemoryDescriptor *>(g_drv->tx_lin_md);
    if (kpi_IOGeneralMemoryDescriptor_prepare(md, kIODirectionInOut) != kIOReturnSuccess) {
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(g_drv->tx_lin_md));
        g_drv->tx_lin_md = nullptr;
        release_rings();
        return false;
    }
    IOByteCount seg_len = 0u;
    g_drv->tx_lin_pa = kpi_IOGeneralMemoryDescriptor_getPhysicalSegment(md, 0u, &seg_len, 0u);
    g_drv->tx_lin_va = static_cast<uint8_t *>(kpi_IOBufferMemoryDescriptor_getBytesNoCopy(g_drv->tx_lin_md));
    if (!g_drv->tx_lin_pa || seg_len < kHostPageSize || !g_drv->tx_lin_va) {
        release_rings();
        return false;
    }

    g_drv->rx_ring = g_drv->rx_ring_dma.as<RtlDesc>();
    g_drv->rx_ring_pa = g_drv->rx_ring_dma.phys;
    g_drv->tx_ring = g_drv->tx_ring_dma.as<RtlDesc>();
    g_drv->tx_ring_pa = g_drv->tx_ring_dma.phys;

    for (uint32_t i = 0u; i < kTxRingSize; ++i) {
        g_drv->tx_ring[i] = {(i == (kTxRingSize - 1u)) ? kDescEor : 0u, 0u, 0u, 0u};
        g_drv->tx_meta[i] = {nullptr, 0u, 0u, kTxLinNoSlot};
    }
    g_drv->tx_lin_pool = {};
    dsb_sy();
    for (uint32_t i = 0u; i < kRxRingSize; ++i) {
        uint64_t pa = 0ULL;
        mbuf_t m = alloc_rx_mbuf(&pa);
        if (!m) {
            release_rings();
            return false;
        }
        g_drv->rx_mbufs[i] = m;
        arm_rx_desc(i, pa);
    }
    g_drv->rx_tail = g_drv->tx_head = g_drv->tx_tail = 0u;
    return true;
}

bool poll_phy_link(bool log_changes) noexcept {
    const uint16_t raw = g_drv->mmio.rd16(kRegPhyStat);
    const PhyLink cur = decode_phy_status(raw);
    const bool changed = (cur.up != g_drv->link_up) || (cur.speed_mbps != g_drv->speed_mbps) ||
                         (cur.full_duplex != g_drv->full_duplex) || (cur.hw_fault != g_drv->hw_fault);
    g_drv->link_up = cur.up;
    g_drv->speed_mbps = cur.speed_mbps;
    g_drv->full_duplex = cur.full_duplex;
    g_drv->hw_fault = cur.hw_fault;
    if (changed) {
        if (g_drv->ifp) {
            kpi_ifnet_set_baudrate(g_drv->ifp,
                                   cur.up ? static_cast<uint64_t>(cur.speed_mbps) * 1000000ULL : 0ULL);
        }
        update_registry_link(cur.up, cur.speed_mbps);
        if (log_changes) {
            if (cur.hw_fault) {
                klog("[RK3588-ETH] Link DOWN (PCIe read fault PHYstatus=0x%04x)\n", raw);
            } else {
                klog("[RK3588-ETH] Link %s: %u Mbps %s-duplex (PHYstatus=0x%04x)\n", cur.up ? "UP" : "DOWN",
                     cur.speed_mbps, cur.full_duplex ? "full" : "half", raw);
            }
        }
    }
    return cur.up;
}

uint32_t reclaim_tx_locked(TxFreeBatch &free_batch) noexcept {
    uint32_t reclaimed = 0u;
    dsb_ld();
    while (g_drv->tx_tail != g_drv->tx_head && free_batch.count < TxFreeBatch::kCap) {
        const uint32_t idx = g_drv->tx_tail;
        const TxSlotMeta meta = g_drv->tx_meta[idx];
        const uint32_t n = meta.desc_count ? meta.desc_count : 1u;
        const uint32_t last_di = (idx + n - 1u) & (kTxRingSize - 1u);
        if ((g_drv->tx_ring[last_di].cmdsts & kDescOwn) != 0u) break;

        g_drv->tx_meta[idx] = {nullptr, 0u, 0u, kTxLinNoSlot};
        g_drv->tx_lin_pool.free(meta.tx_lin_slot);
        for (uint32_t k = 0u; k < n; ++k) {
            const uint32_t di = (idx + k) & (kTxRingSize - 1u);
            g_drv->tx_ring[di].cmdsts = (di == (kTxRingSize - 1u)) ? kDescEor : 0u;
        }
        g_drv->tx_tail = (idx + n) & (kTxRingSize - 1u);
        if (meta.mbuf) free_batch.items[free_batch.count++] = meta.mbuf;
        reclaimed++;
    }
    if (reclaimed > 0u) dsb_st();
    return reclaimed;
}

uint32_t poll_rx_batch() noexcept {
    __atomic_store_n(&g_drv->rx_polling, true, __ATOMIC_SEQ_CST);
    if (!__atomic_load_n(&g_drv->running, __ATOMIC_SEQ_CST) || !g_drv->ifp) {
        __atomic_store_n(&g_drv->rx_polling, false, __ATOMIC_RELEASE);
        return 0u;
    }

    mbuf_t head = nullptr;
    mbuf_t tail = nullptr;
    ifnet_stat_increment_param stats{};
    uint32_t processed = 0u;

    dsb_ld();
    if ((g_drv->rx_ring[g_drv->rx_tail].cmdsts & kDescOwn) != 0u) {
        __atomic_store_n(&g_drv->rx_polling, false, __ATOMIC_RELEASE);
        return 0u;
    }
    /* MMIO read drains posted PCIe RX payload writes before CPU reads frame tail bytes. */
    dsb_sy();
    (void)g_drv->mmio.rd32(kRegIsr);
    dsb_sy();
    while (processed < kRxPollBatchMax) {
        const uint32_t idx = g_drv->rx_tail;
        const uint32_t cmdsts = g_drv->rx_ring[idx].cmdsts;
        if ((cmdsts & kDescOwn) != 0u) break;

        mbuf_t m = g_drv->rx_mbufs[idx];
        g_drv->rx_tail = (idx + 1u) & (kRxRingSize - 1u);
        processed++;

        uint32_t frame_len = 0u;
        const bool valid = decode_rx_desc(cmdsts, kRxBufSize - kEthFcsLen, frame_len);

        uint64_t new_pa = 0ULL;
        mbuf_t repl = valid ? alloc_rx_mbuf(&new_pa) : nullptr;
        if (!repl) {
            if (valid) {
                g_drv->rx_drops++;
                stats.dropped++;
            } else {
                stats.errors_in++;
            }
            void *old_data = kpi_mbuf_data(m);
            cpu_cache_clean_inv(old_data, kRxBufSize);
            arm_rx_desc(idx, kpi_mbuf_data_to_physical(old_data));
            continue;
        }

        g_drv->rx_mbufs[idx] = repl;
        arm_rx_desc(idx, new_pa);

        auto *eth_hdr = static_cast<uint8_t *>(kpi_mbuf_data(m));
        cpu_cache_clean_inv(eth_hdr, frame_len);
        kpi_mbuf_pkthdr_setheader(m, eth_hdr);
        kpi_mbuf_setdata(m, eth_hdr + kEthHdrLen, frame_len - kEthHdrLen);
        kpi_mbuf_pkthdr_setlen(m, frame_len - kEthHdrLen);
        kpi_mbuf_pkthdr_setrcvif(m, g_drv->ifp);
        kpi_mbuf_setnextpkt(m, nullptr);

        kpi_bpf_tap_in(g_drv->ifp, kDltEn10mb, m, eth_hdr, kEthHdrLen);

        if (!head) {
            head = tail = m;
        } else {
            kpi_mbuf_setnextpkt(tail, m);
            tail = m;
        }
        stats.packets_in++;
        stats.bytes_in += frame_len;
        g_drv->rx_packets++;
    }

    const uint32_t isr = g_drv->mmio.rd32(kRegIsr);
    if (isr != 0u) g_drv->mmio.wr32(kRegIsr, isr);
    __atomic_store_n(&g_drv->rx_polling, false, __ATOMIC_RELEASE);

    if (head) kpi_ifnet_input_extended(g_drv->ifp, head, tail, &stats);
    return processed;
}

errno_t rtl_output(ifnet_t ifp, mbuf_t m) noexcept {
    if (!m) return 0;
    if (!g_drv || !__atomic_load_n(&g_drv->running, __ATOMIC_ACQUIRE)) {
        kpi_mbuf_freem(m);
        return 0;
    }

    const size_t total_len = kpi_mbuf_pkthdr_len(m);
    if (total_len < kEthHdrLen || total_len > kEthMaxFrameLen) {
        {
            ScopedIoLock guard(g_drv->tx_lock);
            g_drv->tx_drops++;
        }
        kpi_mbuf_freem(m);
        kpi_ifnet_stat_increment_out(ifp, 0u, 0u, 1u);
        return 0;
    }

    kpi_bpf_tap_out(ifp, kDltEn10mb, m, nullptr, 0u);

    uint64_t seg_pa[kTxMaxSegs];
    uint32_t seg_len[kTxMaxSegs];
    uint32_t nsegs = 0u;
    bool need_linear = false;

    for (mbuf_t cur = m; cur != nullptr; cur = kpi_mbuf_next(cur)) {
        const size_t sl = kpi_mbuf_len(cur);
        if (sl == 0u) continue;
        void *sd = kpi_mbuf_data(cur);
        if (!sd) {
            need_linear = true;
            break;
        }
        uintptr_t chunk_vas[kTxMaxSegs];
        uint32_t chunk_lens[kTxMaxSegs];
        uint32_t chunk_n = 0u;
        const uint32_t room = (nsegs < kTxMaxSegs) ? (kTxMaxSegs - nsegs) : 0u;
        if (!split_page_chunks(reinterpret_cast<uintptr_t>(sd), sl, kHostPageSize, chunk_vas, chunk_lens,
                               room, chunk_n)) {
            need_linear = true;
            break;
        }
        for (uint32_t c = 0u; c < chunk_n; ++c) {
            auto *chunk_ptr = reinterpret_cast<void *>(chunk_vas[c]);
            const uint64_t pa = kpi_mbuf_data_to_physical(chunk_ptr);
            if (!pa) {
                need_linear = true;
                break;
            }
            cpu_cache_clean_inv(chunk_ptr, chunk_lens[c]);
            seg_pa[nsegs] = pa;
            seg_len[nsegs] = chunk_lens[c];
            nsegs++;
        }
        if (need_linear) break;
    }

    const uint32_t need_descs = need_linear ? 1u : nsegs;
    TxFreeBatch free_batch{};

    kpi_IOLockLock(g_drv->tx_lock);
    reclaim_tx_locked(free_batch);
    SubmitBlock blk = check_submit(g_drv->tx_head, g_drv->tx_tail, need_descs, need_linear,
                                   g_drv->tx_lin_pool, kTxRingSize);

    if (blk == SubmitBlock::RingFull || blk == SubmitBlock::LinBusy) {
        for (uint32_t spin = 0u; spin < 250u; ++spin) {
            g_drv->mmio.wr16(kRegTxStart, kTxStartStart);
            kpi_IOLockUnlock(g_drv->tx_lock);
            free_batch.flush();
            udelay(2u);
            kpi_IOLockLock(g_drv->tx_lock);
            if (!__atomic_load_n(&g_drv->running, __ATOMIC_ACQUIRE)) {
                kpi_IOLockUnlock(g_drv->tx_lock);
                kpi_mbuf_freem(m);
                return 0;
            }
            reclaim_tx_locked(free_batch);
            blk = check_submit(g_drv->tx_head, g_drv->tx_tail, need_descs, need_linear, g_drv->tx_lin_pool,
                               kTxRingSize);
            if (blk == SubmitBlock::Ready) break;
        }
    }

    if (blk != SubmitBlock::Ready) {
        g_drv->tx_drops++;
        kpi_IOLockUnlock(g_drv->tx_lock);
        free_batch.flush();
        kpi_mbuf_freem(m);
        kpi_ifnet_stat_increment_out(ifp, 0u, 0u, 1u);
        return 55; /* ENOBUFS */
    }

    const uint32_t head0 = g_drv->tx_head;
    if (need_linear) {
        const uint8_t slot = g_drv->tx_lin_pool.alloc();
        const uint32_t slot_off = static_cast<uint32_t>(slot) * kTxLinSlotSize;
        uint8_t *dst = g_drv->tx_lin_va + slot_off;
        kpi_mbuf_copydata(m, 0u, total_len, dst);
        cpu_cache_clean_inv(dst, total_len);
        const uint64_t dma = g_drv->tx_lin_pa + slot_off;
        RtlDesc &d = g_drv->tx_ring[head0];
        d.extsts = 0u;
        d.addr_lo = static_cast<uint32_t>(dma & 0xFFFFFFFFULL);
        d.addr_hi = static_cast<uint32_t>(dma >> 32);
        dsb_st();
        d.cmdsts =
            encode_tx_desc_cmdsts(static_cast<uint32_t>(total_len), true, true, head0 == (kTxRingSize - 1u));
        dsb_st();
        g_drv->tx_meta[head0] = {m, 1u, static_cast<uint16_t>(total_len), slot};
        g_drv->tx_head = (head0 + 1u) & (kTxRingSize - 1u);
    } else {
        /* Populate tail descriptors first, first descriptor (OWN) LAST. */
        for (uint32_t s = nsegs; s-- > 0u;) {
            const uint32_t di = (head0 + s) & (kTxRingSize - 1u);
            RtlDesc &d = g_drv->tx_ring[di];
            d.extsts = 0u;
            d.addr_lo = static_cast<uint32_t>(seg_pa[s] & 0xFFFFFFFFULL);
            d.addr_hi = static_cast<uint32_t>(seg_pa[s] >> 32);
            if (s == 0u) dsb_st();
            d.cmdsts =
                encode_tx_desc_cmdsts(seg_len[s], s == 0u, s == (nsegs - 1u), di == (kTxRingSize - 1u));
        }
        dsb_st();
        g_drv->tx_meta[head0] = {m, static_cast<uint16_t>(nsegs), static_cast<uint16_t>(total_len),
                                 kTxLinNoSlot};
        g_drv->tx_head = (head0 + nsegs) & (kTxRingSize - 1u);
    }

    g_drv->mmio.wr16(kRegTxStart, kTxStartStart);
    (void)g_drv->mmio.rd16(kRegTxStart);
    g_drv->tx_packets++;

    kpi_IOLockUnlock(g_drv->tx_lock);
    free_batch.flush();
    kpi_ifnet_stat_increment_out(ifp, 1u, total_len, 0u);
    return 0;
}

void wait_rx_idle() noexcept {
    for (uint32_t i = 0u; i < 5000u && __atomic_load_n(&g_drv->rx_polling, __ATOMIC_ACQUIRE); ++i)
        udelay(10u);
}

/* Program RTL8125B single-queue 16-byte 64-bit DMA mode (OpenBSD rge_init() ordering). */
void program_nic_hw(bool promisc) noexcept {
    auto &mmio = g_drv->mmio;
    write_mac_hw(g_drv->mac);                                              /* rge_set_macaddr() */
    mmio_wr8(mmio, kRegEeCmd, mmio_rd8(mmio, kRegEeCmd) | kEeCmdWriteCfg); /* rge_init(): unlock */
    mmio.wr32(kRegRxDescAddrLo, static_cast<uint32_t>(g_drv->rx_ring_pa)); /* rge_fill_rx_desc_addr() */
    mmio.wr32(kRegRxDescAddrHi, static_cast<uint32_t>(g_drv->rx_ring_pa >> 32));
    mmio.wr32(kRegTxDescAddrLo, static_cast<uint32_t>(g_drv->tx_ring_pa)); /* rge_fill_tx_desc_addr() */
    mmio.wr32(kRegTxDescAddrHi, static_cast<uint32_t>(g_drv->tx_ring_pa >> 32));
    mmio.wr32(kRegRxCfg, kRxCfgConfig8125b & ~kRxCfgEnbDescV1); /* rge_init(): RGE_RXCFG */
    mmio.wr32(kRegTxCfg, kTxCfgConfig);                         /* rge_init(): RGE_TXCFG_CONFIG */
    mmio.wr32(kRegRssCtrl, 0u);                                 /* rge_init(): single-queue, RSS off */
    mmio.wr16(kRegCPlusCmd, static_cast<uint16_t>(mmio.rd16(kRegCPlusCmd) & ~kCPlusCmdRxCsum));
    (void)mmio.rd16(kRegCPlusCmd);                               /* rge_init(): RGE_CPLUSCMD readback */
    mmio.wr16(kRegRxMaxSize, static_cast<uint16_t>(kRxBufSize)); /* rge_init(): RGE_RXMAXSIZE */
    mmio_wr8(mmio, kRegPpsw, mmio_rd8(mmio, kRegPpsw) & ~kPpswRxDvGate); /* rge_init(): RXDV gate off */
    mmio.wr32(kRegRxCfg, build_rx_config(promisc));                      /* rge_iff(): RX accept filters */
    mmio.wr32(kRegMar0, 0xFFFFFFFFu);                                    /* rge_iff(): accept all multicast */
    mmio.wr32(kRegMar4, 0xFFFFFFFFu);
    mmio_wr8(mmio, kRegEeCmd, mmio_rd8(mmio, kRegEeCmd) & ~kEeCmdWriteCfg); /* rge_init(): lock */
    udelay(10u);
    keep_writes_in_order(); /* rge_read_csi() / rge_write_csi() */
    mmio.wr32(kRegImr, 0u); /* polling mode: keep IRQs masked */
    mmio.wr32(kRegIsr, 0xFFFFFFFFu);
    mmio_wr8(mmio, kRegCmd, kCmdTxEnb | kCmdRxEnb); /* rge_init(): enable TX/RX last */
}

bool drain_tx_batch_locked(TxFreeBatch &free_batch) noexcept {
    bool more = false;
    for (uint32_t i = 0u; i < kTxRingSize; ++i) {
        if (!g_drv->tx_meta[i].mbuf) continue;
        if (free_batch.count < TxFreeBatch::kCap) {
            free_batch.items[free_batch.count++] = g_drv->tx_meta[i].mbuf;
            g_drv->tx_meta[i].mbuf = nullptr;
        } else {
            more = true;
        }
    }
    return more;
}

void reset_rings_locked() noexcept {
    for (uint32_t i = 0u; i < kTxRingSize; ++i) {
        g_drv->tx_meta[i] = {nullptr, 0u, 0u, kTxLinNoSlot};
        g_drv->tx_ring[i] = {(i == (kTxRingSize - 1u)) ? kDescEor : 0u, 0u, 0u, 0u};
    }
    g_drv->tx_lin_pool = {};
    g_drv->tx_head = g_drv->tx_tail = 0u;
    for (uint32_t i = 0u; i < kRxRingSize; ++i) {
        if (g_drv->rx_mbufs[i]) {
            void *data = kpi_mbuf_data(g_drv->rx_mbufs[i]);
            cpu_cache_clean_inv(data, kRxBufSize);
            arm_rx_desc(i, kpi_mbuf_data_to_physical(data));
        }
    }
    g_drv->rx_tail = 0u;
    dsb_sy();
}

void drain_all_tx_mbufs() noexcept {
    for (;;) {
        TxFreeBatch free_batch{};
        bool more = false;
        {
            ScopedIoLock guard(g_drv->tx_lock);
            more = drain_tx_batch_locked(free_batch);
        }
        free_batch.flush();
        if (!more) break;
    }
}

errno_t rtl_ioctl(ifnet_t ifp, unsigned long cmd, void *data) noexcept {
    if (!g_drv) return 19; /* ENODEV */
    switch (cmd) {
    case kSiocSifFlags: {
        const uint16_t fl = kpi_ifnet_flags(ifp);
        const bool want_up = (fl & kIffUp) != 0u;
        const bool want_promisc = (fl & kIffPromisc) != 0u;
        int flag_action = 0; /* 1 = set running, -1 = clear running */
        bool need_drain = false;
        bool need_up = false;
        {
            ScopedIoLock guard(g_drv->tx_lock);
            const bool cur_run = __atomic_load_n(&g_drv->running, __ATOMIC_ACQUIRE);
            if (want_promisc != g_drv->promisc) {
                g_drv->promisc = want_promisc;
                if (cur_run) g_drv->mmio.wr32(kRegRxCfg, build_rx_config(g_drv->promisc));
            }
            if (!want_up && cur_run) {
                __atomic_store_n(&g_drv->running, false, __ATOMIC_SEQ_CST);
                mmio_wr8(g_drv->mmio, kRegCmd, 0u);
                g_drv->mmio.wr32(kRegImr, 0u);
                udelay(100u);
                (void)reset_nic();
                wait_rx_idle();
                flag_action = -1;
                need_drain = true;
            } else if (want_up && !cur_run) {
                need_up = true;
            }
        }
        if (need_drain) {
            drain_all_tx_mbufs();
            ScopedIoLock guard(g_drv->tx_lock);
            if (!__atomic_load_n(&g_drv->running, __ATOMIC_ACQUIRE)) reset_rings_locked();
        }
        if (need_up) {
            drain_all_tx_mbufs();
            ScopedIoLock guard(g_drv->tx_lock);
            if (!__atomic_load_n(&g_drv->running, __ATOMIC_ACQUIRE)) {
                wait_rx_idle();
                if (!reset_nic()) return 5; /* EIO */
                reset_rings_locked();
                program_nic_hw(g_drv->promisc);
                __atomic_store_n(&g_drv->running, true, __ATOMIC_RELEASE);
                flag_action = 1;
            }
        }
        if (flag_action > 0)
            kpi_ifnet_set_flags(ifp, kIffRunning, kIffRunning);
        else if (flag_action < 0)
            kpi_ifnet_set_flags(ifp, 0u, kIffRunning);
        return 0;
    }
    case kSiocAddMulti:
    case kSiocDelMulti:
        return 0; /* MAR0/MAR4 = 0xFFFFFFFF accepts all multicast; BSD stack filters cleanly. */
    case kSiocSifMtu: {
        if (!data) return 22;
        const auto *req = static_cast<const IfReqMtu *>(data);
        if (req->ifr_mtu < 68 || req->ifr_mtu > 1500) return 22;
        g_drv->mtu = static_cast<uint32_t>(req->ifr_mtu);
        kpi_ifnet_set_mtu(ifp, g_drv->mtu);
        return 0;
    }
    case kSiocSifLladdr: {
        if (!data) return 22;
        const auto *req = static_cast<const IfReqLladdr *>(data);
        if (!is_valid_unicast_mac(req->sa_data)) return 22;
        {
            ScopedIoLock guard(g_drv->tx_lock);
            mem_copy(g_drv->mac, req->sa_data, 6u);
            write_mac_hw(g_drv->mac);
        }
        kpi_ifnet_set_lladdr(ifp, g_drv->mac, 6u);
        update_registry_mac(g_drv->mac);
        return 0;
    }
    case kSiocSifMedia:
        return set_media(data);
    case kSiocGifMedia:
    case kSiocGifXMedia:
    case kSiocGifMedia64:
    case kSiocGifMedia32:
    case kSiocGifXMedia32:
    case kSiocGifXMedia64:
        return fill_media(cmd, data, g_drv->link_up, g_drv->speed_mbps, g_drv->full_duplex, true);
    default:
        return kpi_ether_ioctl(ifp, static_cast<uint32_t>(cmd), data);
    }
}

void worker_thread(void *) {
    while (__atomic_load_n(&g_startup, __ATOMIC_ACQUIRE) == Pending) {
        kpi_IOSleep(1u);
    }
    if (__atomic_load_n(&g_startup, __ATOMIC_ACQUIRE) != Ready) {
        __atomic_store_n(&g_worker_gone, true, __ATOMIC_RELEASE);
        kpi_IOExitThread();
        return;
    }

    uint64_t last_phy_us = now_usec();
    while (!__atomic_load_n(&g_halting, __ATOMIC_ACQUIRE)) {
        if (__atomic_load_n(&g_drv->online, __ATOMIC_ACQUIRE)) {
            (void)poll_rx_batch();

            if (g_drv->tx_tail != g_drv->tx_head) {
                TxFreeBatch free_batch{};
                {
                    ScopedIoLock guard(g_drv->tx_lock);
                    (void)reclaim_tx_locked(free_batch);
                }
                free_batch.flush();
            }

            const uint64_t now = now_usec();
            if (now - last_phy_us >= malum::link::poll_interval_us(g_drv->link_up)) {
                last_phy_us = now;
                (void)poll_phy_link(true);
            }
        }

        /* Always yield with a 1 ms sleep: on single-core RK3588 bring-up spinning would starve XNU. */
        kpi_IOSleep(1u);
    }
    __atomic_store_n(&g_worker_gone, true, __ATOMIC_RELEASE);
    kpi_IOExitThread();
}

void cleanup_failed_init(bool release_dma = true) noexcept {
    if (!g_drv) return;
    if (release_dma) release_rings();
    if (g_drv->tx_lock) {
        kpi_IOLockFree(g_drv->tx_lock);
        g_drv->tx_lock = nullptr;
    }
    kpi_IOFreeData(g_drv, sizeof(DriverState));
    g_drv = nullptr;
}

} // namespace

bool register_ethernet() noexcept {
    if (g_drv && __atomic_load_n(&g_drv->online, __ATOMIC_ACQUIRE)) return true;

    const uint64_t mmio_pa = discover_rtl8125_mmio();
    if (mmio_pa == 0ULL) return false;

    g_drv = static_cast<DriverState *>(kpi_IOMallocData(sizeof(DriverState)));
    if (!g_drv) return false;
    mem_zero(g_drv, sizeof(DriverState));

    g_drv->tx_lock = kpi_IOLockAlloc();
    if (!g_drv->tx_lock) {
        cleanup_failed_init();
        return false;
    }

    if (!g_drv->mmio.map(mmio_pa, kRtl8125MmioSize)) {
        klog("[RK3588-ETH] failed to map RTL8125B MMIO @ 0x%llx\n", static_cast<unsigned long long>(mmio_pa));
        cleanup_failed_init();
        return false;
    }

    const uint32_t txcfg_raw = g_drv->mmio.rd32(kRegTxCfg); /* rge_attach(): RGE_TXCFG_HWREV */
    if (txcfg_raw == 0xFFFFFFFFu) {
        klog("[RK3588-ETH] RTL8125B MMIO @ 0x%llx returned 0xFFFFFFFF\n",
             static_cast<unsigned long long>(mmio_pa));
        cleanup_failed_init();
        return false;
    }

    read_mac_hw(g_drv->mac, kRegMac0, kRegMac4); /* rge_get_macaddr() */
    if (!is_valid_unicast_mac(g_drv->mac)) read_mac_hw(g_drv->mac, kRegAddr0, kRegAddr1);
    if (!is_valid_unicast_mac(g_drv->mac)) {
        fill_fallback_mac(g_drv->mac);
        klog("[RK3588-ETH] WARNING: blank RTL8125B eFuse; using locally-administered MAC "
             "%02x:%02x:%02x:%02x:%02x:%02x (override with ifconfig en0 ether)\n",
             g_drv->mac[0], g_drv->mac[1], g_drv->mac[2], g_drv->mac[3], g_drv->mac[4], g_drv->mac[5]);
    }

    if (!reset_nic()) { /* rge_hw_reset() / rge_reset() */
        klog("[RK3588-ETH] RTL8125B software reset timed out\n");
        cleanup_failed_init();
        return false;
    }

    if (!init_rings()) {
        klog("[RK3588-ETH] DMA ring allocation failed\n");
        cleanup_failed_init();
        return false;
    }

    program_nic_hw(false);
    configure_phy_full_speed(); /* rge_ifmedia_upd() */
    g_drv->mtu = 1500u;
    (void)poll_phy_link(false);

    const uint64_t baud = g_drv->link_up ? static_cast<uint64_t>(g_drv->speed_mbps) * 1000000ULL : 0ULL;
    const Interface en0{"rk3588-rtl8125-en0", g_drv, rtl_output, rtl_ioctl, g_drv->mac, g_drv->mtu, baud};
    __atomic_store_n(&g_startup, Pending, __ATOMIC_RELEASE);
    __atomic_store_n(&g_halting, false, __ATOMIC_RELEASE);
    __atomic_store_n(&g_worker_gone, false, __ATOMIC_RELEASE);
    const bool started = kpi_IOCreateThread(worker_thread, nullptr) != nullptr;
    if (!started || !attach_en0(en0, g_drv->ifp)) {
        klog("[RK3588-ETH] %s failed\n", started ? "attach_en0(en0)" : "IOCreateThread");
        /* Worker never dereferences g_drv until Ready, so transitioning Pending -> Aborted
         * guarantees it will exit without touching DriverState or its rings/lock. */
        __atomic_store_n(&g_startup, Aborted, __ATOMIC_RELEASE);
        __atomic_store_n(&g_halting, true, __ATOMIC_RELEASE);
        mmio_wr8(g_drv->mmio, kRegCmd, 0u);
        g_drv->mmio.wr32(kRegImr, 0u);
        const bool stopped = reset_nic();
        udelay(100u);
        if (!stopped) klog("[RK3588-ETH] WARN: NIC reset timed out on teardown; keeping DMA rings pinned\n");
        cleanup_failed_init(stopped);
        return false;
    }
    __atomic_store_n(&g_drv->running, true, __ATOMIC_RELEASE);
    __atomic_store_n(&g_drv->online, true, __ATOMIC_RELEASE);
    __atomic_store_n(&g_startup, Ready, __ATOMIC_RELEASE);
    if (!register_io_ethernet_registry(g_drv->ifp, g_drv->mac)) {
        klog("[RK3588-ETH] en0 is not in the IORegistry: no DHCP, set its address by hand\n");
    } else if (g_drv->link_up) {
        update_registry_link(true, g_drv->speed_mbps);
    }

    klog("[RK3588-ETH] ONLINE! en0 RTL8125B (hwrev=0x%08x MMIO=0x%llx MAC=%02x:%02x:%02x:%02x:%02x:%02x "
         "rx=0x%llx tx=0x%llx) link=%s %uMbps %s\n",
         txcfg_raw & kTxCfgHwRev, static_cast<unsigned long long>(mmio_pa), g_drv->mac[0], g_drv->mac[1],
         g_drv->mac[2], g_drv->mac[3], g_drv->mac[4], g_drv->mac[5],
         static_cast<unsigned long long>(g_drv->rx_ring_pa),
         static_cast<unsigned long long>(g_drv->tx_ring_pa), g_drv->link_up ? "UP" : "DOWN",
         g_drv->speed_mbps, g_drv->full_duplex ? "FD" : "HD");
    return true;
}

void quiesce() noexcept {
    __atomic_store_n(&g_halting, true, __ATOMIC_RELEASE);
    if (__atomic_load_n(&g_startup, __ATOMIC_ACQUIRE) != Ready || !g_drv ||
        !__atomic_load_n(&g_drv->online, __ATOMIC_ACQUIRE))
        return;
    __atomic_store_n(&g_drv->running, false, __ATOMIC_RELEASE);
    __atomic_store_n(&g_drv->online, false, __ATOMIC_RELEASE);
    for (uint32_t i = 0u; i < 200u && !__atomic_load_n(&g_worker_gone, __ATOMIC_ACQUIRE); ++i)
        kpi_IOSleep(1u);
    if (g_drv->tx_lock) {
        ScopedIoLock guard(g_drv->tx_lock);
        mmio_wr8(g_drv->mmio, kRegCmd, 0u);
        g_drv->mmio.wr32(kRegImr, 0u);
    }
    udelay(100u);
}

} // namespace malum::rk3588_rtl8125
