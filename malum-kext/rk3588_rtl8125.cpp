/* Clean-room Radxa ROCK 5B (RK3588 pcie@fe190000) Realtek RTL8125B 2.5GbE (en0) Driver
 * for Project Malum (macOS 27.2.1 vma2).
 *
 * Architecture:
 *   - U-Boot `pci enum` brings up RK3588 pcie@fe190000 clocks, CombPHY, PERST#, and LTSSM link.
 *   - Driver verifies LTSSM L0 link, reads PCI config space via unrolled DWC iATU CFG0, confirms
 *     Realtek RTL8125 (10ec:8125), enables Memory Space + Bus Master (INTx disabled), maps BAR2.
 *   - Uses 256-slot RX/TX uncached 16-byte 64-bit DMA descriptor rings (RSS/desc-v3 disabled),
 *     zero-copy RX mbufs, scatter-gather TX with page-boundary splitting + 8x2KiB bounce pool,
 *     and an adaptive real-time NAPI polling thread (mirroring Malum's proven Pi 5 en0 pattern).
 *   - Registers native BSD ifnet `en0` + IORegistry `IOEthernetInterface` so macOS configd/DHCP,
 *     ifconfig, BPF/tcpdump, and sshd work out of the box.
 */

#include "rk3588_rtl8125_proto.hpp"
#include "eth_tx.hpp"
#include "link_state.hpp"
#include "vma2_kpi.hpp"

namespace malum::rk3588_rtl8125 {

void register_io_ethernet_registry(const uint8_t mac[6], bool up, uint32_t speed_mbps) noexcept;
void update_registry_link(bool up, uint32_t speed_mbps) noexcept;
void update_registry_mac(const uint8_t mac[6]) noexcept;

namespace {

/* Darwin BSD networking constants (verified against macOS SDK <net/if_media.h> & XNU). */
inline constexpr uint32_t kIftEther = 6u;
inline constexpr uint32_t kIfnetFamilyEther = 2u;
inline constexpr uint32_t kDltEn10mb = 1u;
inline constexpr uint8_t kAfLink = 18u;
inline constexpr uint16_t kIffUp = 0x0001u;
inline constexpr uint16_t kIffBroadcast = 0x0002u;
inline constexpr uint16_t kIffRunning = 0x0040u;
inline constexpr uint16_t kIffPromisc = 0x0100u;
inline constexpr uint16_t kIffSimplex = 0x0800u;
inline constexpr uint16_t kIffMulticast = 0x8000u;
inline constexpr uint32_t kMbufDontWait = 1u;

inline constexpr unsigned long kSiocSifFlags = 0x80206910UL;
inline constexpr unsigned long kSiocAddMulti = 0x80206931UL;
inline constexpr unsigned long kSiocDelMulti = 0x80206932UL;
inline constexpr unsigned long kSiocSifMtu = 0x80206934UL;
inline constexpr unsigned long kSiocSifMedia = 0xC0206937UL;
inline constexpr unsigned long kSiocGifMedia = 0xC02C6938UL;  /* Darwin ARM64 packed struct ifmediareq (44 B) */
inline constexpr unsigned long kSiocGifXMedia = 0xC02C6948UL;
inline constexpr unsigned long kSiocGifMedia64 = 0xC0306938UL;
inline constexpr unsigned long kSiocGifMedia32 = 0xC0286938UL;
inline constexpr unsigned long kSiocGifXMedia64 = 0xC0306948UL;
inline constexpr unsigned long kSiocSifLladdr = 0x8020693CUL;

inline constexpr int kIfmEther = 0x00000020;
inline constexpr int kIfmAuto = 0;
inline constexpr int kIfm10T = 3;
inline constexpr int kIfm100Tx = 6;
inline constexpr int kIfm1000T = 16;
inline constexpr int kIfm2500T = 22;
inline constexpr int kIfmFdx = 0x00100000;
inline constexpr int kIfmHdx = 0x00200000;
inline constexpr int kIfmFlow = 0x00400000;
inline constexpr int kIfmAvalid = 0x00000001;
inline constexpr int kIfmActive = 0x00000002;

struct IfMediaReq64 {
    char ifm_name[16];
    int ifm_current;
    int ifm_mask;
    int ifm_status;
    int ifm_active;
    int ifm_count;
    int _pad;
    int *ifm_ulist;
};

struct IfReqMtu {
    char ifr_name[16];
    int ifr_mtu;
};

struct IfReqLladdr {
    char ifr_name[16];
    uint8_t sa_len;
    uint8_t sa_family;
    uint8_t sa_data[14];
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
        for (uint32_t i = 0u; i < count; ++i) {
            kpi_mbuf_freem(items[i]);
        }
        count = 0u;
    }
};

struct DriverState {
    MmioRegion mmio;
    IOLock *tx_lock;
    ifnet_t ifp;

    IOBufferMemoryDescriptor *rx_ring_md;
    IOBufferMemoryDescriptor *tx_ring_md;
    IOBufferMemoryDescriptor *tx_lin_md;

    RtlDesc *rx_ring;
    RtlDesc *tx_ring;
    uint8_t *tx_lin_va;
    uint64_t rx_ring_pa;
    uint64_t tx_ring_pa;
    uint64_t tx_lin_pa;
    eth_tx::BouncePool tx_lin_pool;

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
    bool online;
    volatile uint64_t last_activity_us;

    uint64_t rx_packets;
    uint64_t tx_packets;
    uint64_t rx_drops;
    uint64_t tx_drops;
};

DriverState *g_drv = nullptr;

/* 8-bit MMIO helpers (vma2_kpi.hpp MmioRegion exposes 16/32-bit only). */
inline uint8_t mmio_rd8(const MmioRegion &r, uint32_t off) noexcept {
    const uint8_t v = *(r.raw() + off);
#if defined(__aarch64__)
    __asm__ volatile("dmb ld" ::: "memory");
#else
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
#endif
    return v;
}

inline void mmio_wr8(const MmioRegion &r, uint32_t off, uint8_t val) noexcept {
#if defined(__aarch64__)
    __asm__ volatile("dmb st" ::: "memory");
    *(r.raw() + off) = val;
    __asm__ volatile("dsb sy" ::: "memory");
#else
    __atomic_thread_fence(__ATOMIC_RELEASE);
    *(r.raw() + off) = val;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
}

/* Program an unrolled Synopsys DWC outbound iATU window (caller provides DBI_ATU mapping). */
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

/* Discover RTL8125B BAR2 CPU physical address on RK3588 pcie@fe190000. */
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

    /* Program outbound iATU region 0 for Type 0 config access to Bus=probe_bus Dev=0 Fn=0. */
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
        /* If bootloader did not assign BAR2 yet, place it at the start of the 32-bit MMIO window. */
        bar2_pci = kPcieMmio32Pci;
        cfg.wr32(kPciRegBar2Lo, static_cast<uint32_t>(bar2_pci));
        cfg.wr32(kPciRegBar2Hi, 0u);
    }

    const uint64_t cpu_pa = pci_bar_to_cpu_pa(bar2_pci, kRtl8125MmioSize);
    if (cpu_pa == 0ULL) {
        klog("[RK3588-ETH] BAR2 PCI 0x%llx outside pcie@fe190000 DTB ranges\n",
             static_cast<unsigned long long>(bar2_pci));
        return 0ULL;
    }

    /* Ensure an outbound MEM iATU window covers [cpu_pa, cpu_pa + kRtl8125MmioSize) -> bar2_pci.
     * U-Boot pcie_dw_common leaves region 1 covering MEM32 (0xf4200000); check regions 1..3 first. */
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
    if (!covered) {
        if (!program_atu_outbound(atu, 1u, kAtuTypeMem, cpu_pa, bar2_pci, 0x10000ULL)) {
            klog("[RK3588-ETH] outbound iATU1 MEM enable timeout\n");
            return 0ULL;
        }
    }

    /* Enable Memory Space + Bus Master and mask legacy INTx (driver uses adaptive NAPI polling). */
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

void write_mac_hw(const uint8_t mac[6]) noexcept {
    const uint32_t lo = static_cast<uint32_t>(mac[0]) | (static_cast<uint32_t>(mac[1]) << 8) |
                        (static_cast<uint32_t>(mac[2]) << 16) | (static_cast<uint32_t>(mac[3]) << 24);
    const uint32_t hi = static_cast<uint32_t>(mac[4]) | (static_cast<uint32_t>(mac[5]) << 8);
    mmio_wr8(g_drv->mmio, kRegCfg9346, kCfg9346Unlock);
    g_drv->mmio.wr32(kRegMac0, lo);
    g_drv->mmio.wr32(kRegMac4, hi);
    mmio_wr8(g_drv->mmio, kRegCfg9346, kCfg9346Lock);
}

bool phy_ocp_read(uint16_t reg, uint16_t &out_val) noexcept {
    if (!is_valid_ocp_reg(reg)) return false;
    g_drv->mmio.wr32(kRegGphyOcp, encode_gphy_ocp_read(reg));
    for (uint32_t i = 0u; i < 50u; ++i) {
        const uint32_t v = g_drv->mmio.rd32(kRegGphyOcp);
        if ((v & kOcpArFlag) != 0u) {
            out_val = static_cast<uint16_t>(v & 0xFFFFu);
            return true;
        }
        udelay(10u);
    }
    return false;
}

bool phy_ocp_write(uint16_t reg, uint16_t val) noexcept {
    if (!is_valid_ocp_reg(reg)) return false;
    g_drv->mmio.wr32(kRegGphyOcp, encode_gphy_ocp_write(reg, val));
    for (uint32_t i = 0u; i < 50u; ++i) {
        if ((g_drv->mmio.rd32(kRegGphyOcp) & kOcpArFlag) == 0u) return true;
        udelay(10u);
    }
    return false;
}

/* Cold-boot RTL8125B often stays in 100M WoL power-save mode until 1000/2500Base-T advertisement
 * is enabled and auto-negotiation is restarted asynchronously via GPHY_OCP (0xB8). */
void configure_phy_full_speed() noexcept {
    uint16_t id1 = 0u, id2 = 0u, bmcr = 0u, adv = 0u, ctrl1000 = 0u, adv2500 = 0u;
    const bool ok = phy_ocp_read(kOcpPhyId1, id1) && phy_ocp_read(kOcpPhyId2, id2) &&
                    phy_ocp_read(kOcpPhyBmcr, bmcr) && phy_ocp_read(kOcpPhyAdv, adv) &&
                    phy_ocp_read(kOcpPhyCtrl1000, ctrl1000) && phy_ocp_read(kOcpPhy2500Adv, adv2500);
    if (!ok) {
        klog("[RK3588-ETH] GPHY_OCP read timeout; leaving bootloader PHY speed as-is\n");
        return;
    }
    klog("[RK3588-ETH] PHY ID=%04x:%04x pre(BMCR=0x%04x ADV=0x%04x CTRL1000=0x%04x ADV2500=0x%04x)\n",
         id1, id2, bmcr, adv, ctrl1000, adv2500);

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

bool csi_rw(uint32_t off, bool write, uint32_t &val) noexcept {
    if (write) g_drv->mmio.wr32(kRegCsiData, val);
    g_drv->mmio.wr32(kRegCsiAccess, (write ? kCsiFlag : 0u) | kCsiBytes | off);
    for (uint32_t i = 0u; i < 100u; ++i) {
        const uint32_t st = g_drv->mmio.rd32(kRegCsiAccess);
        if (write ? ((st & kCsiFlag) == 0u) : ((st & kCsiFlag) != 0u)) {
            if (!write) val = g_drv->mmio.rd32(kRegCsiData);
            return true;
        }
        udelay(10u);
    }
    return false;
}

/* Disable PCIe Relaxed Ordering & No-Snoop so RX descriptor status cannot overtake frame tail writes. */
void keep_writes_in_order() noexcept {
    uint32_t before = 0u, after = 0u;
    uint32_t next = 0u;
    if (csi_rw(kPciDevCtl, false, before) &&
        ((next = (before & 0xFFFFu) & ~(kPciDevCtlRelaxedOrder | kPciDevCtlNoSnoop)), csi_rw(kPciDevCtl, true, next)) &&
        csi_rw(kPciDevCtl, false, after) && (after & (kPciDevCtlRelaxedOrder | kPciDevCtlNoSnoop)) == 0u) {
        klog("[RK3588-ETH] PCIe writes ordered (DevCtl=0x%04x, was 0x%04x)\n", after & 0xFFFFu, before & 0xFFFFu);
    } else {
        klog("[RK3588-ETH] WARN: PCIe DevCtl RelaxedOrdering/NoSnoop clear failed (0x%04x)\n", after & 0xFFFFu);
    }
}

bool reset_nic() noexcept {
    g_drv->mmio.wr32(kRegIntrMask8125, 0u);
    g_drv->mmio.wr32(kRegIntrStatus8125, 0xFFFFFFFFu);
    mmio_wr8(g_drv->mmio, kRegChipCmd, kCmdReset);
    for (uint32_t i = 0u; i < 1000u; ++i) {
        if ((mmio_rd8(g_drv->mmio, kRegChipCmd) & kCmdReset) == 0u) return true;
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
    d.opts2 = 0u;
    d.addr_lo = static_cast<uint32_t>(dma_pa & 0xFFFFFFFFULL);
    d.addr_hi = static_cast<uint32_t>(dma_pa >> 32);
    __asm__ volatile("dsb st" ::: "memory");
    d.opts1 = encode_rx_desc_opts1(kRxBufSize, idx == (kRxRingSize - 1u));
    __asm__ volatile("dsb st" ::: "memory");
}

bool init_rings() noexcept {
    g_drv->rx_ring_md = kpi_IOBufferMemoryDescriptor_withOptions(kIODirectionInOut, kHostPageSize, kHostPageSize);
    g_drv->tx_ring_md = kpi_IOBufferMemoryDescriptor_withOptions(kIODirectionInOut, kHostPageSize, kHostPageSize);
    g_drv->tx_lin_md = kpi_IOBufferMemoryDescriptor_withOptions(kIODirectionInOut, kHostPageSize, kHostPageSize);
    if (!g_drv->rx_ring_md || !g_drv->tx_ring_md || !g_drv->tx_lin_md) return false;

    auto prep_uncached = [](IOBufferMemoryDescriptor *bmd, uint64_t *out_pa) noexcept -> void * {
        auto *md = reinterpret_cast<IOMemoryDescriptor *>(bmd);
        if (kpi_IOGeneralMemoryDescriptor_prepare(md, kIODirectionInOut) != kIOReturnSuccess) return nullptr;
        IOByteCount seg_len = 0;
        const uint64_t pa = kpi_IOGeneralMemoryDescriptor_getPhysicalSegment(md, 0u, &seg_len, 0u);
        if (!pa || seg_len < kHostPageSize) return nullptr;
        void *cached = kpi_IOBufferMemoryDescriptor_getBytesNoCopy(bmd);
        if (!cached) return nullptr;
        mem_zero(cached, kHostPageSize);
        cpu_cache_clean_inv(cached, kHostPageSize);
        const uintptr_t nc_va = kpi_ml_io_map(pa, kHostPageSize);
        if (!nc_va) return nullptr;
        *out_pa = pa;
        return reinterpret_cast<void *>(nc_va);
    };
    auto prep_cached = [](IOBufferMemoryDescriptor *bmd, uint64_t *out_pa) noexcept -> void * {
        auto *md = reinterpret_cast<IOMemoryDescriptor *>(bmd);
        if (kpi_IOGeneralMemoryDescriptor_prepare(md, kIODirectionInOut) != kIOReturnSuccess) return nullptr;
        IOByteCount seg_len = 0;
        const uint64_t pa = kpi_IOGeneralMemoryDescriptor_getPhysicalSegment(md, 0u, &seg_len, 0u);
        if (!pa || seg_len < kHostPageSize) return nullptr;
        *out_pa = pa;
        return kpi_IOBufferMemoryDescriptor_getBytesNoCopy(bmd);
    };

    g_drv->rx_ring = static_cast<RtlDesc *>(prep_uncached(g_drv->rx_ring_md, &g_drv->rx_ring_pa));
    g_drv->tx_ring = static_cast<RtlDesc *>(prep_uncached(g_drv->tx_ring_md, &g_drv->tx_ring_pa));
    g_drv->tx_lin_va = static_cast<uint8_t *>(prep_cached(g_drv->tx_lin_md, &g_drv->tx_lin_pa));
    if (!g_drv->rx_ring || !g_drv->tx_ring || !g_drv->tx_lin_va) return false;
    for (uint32_t i = 0u; i < kTxRingSize; ++i) {
        g_drv->tx_ring[i] = {(i == (kTxRingSize - 1u)) ? kDescRingEnd : 0u, 0u, 0u, 0u};
        g_drv->tx_meta[i] = {nullptr, 0u, 0u, eth_tx::kTxLinNoSlot};
    }
    g_drv->tx_lin_pool = {};
    __asm__ volatile("dsb sy" ::: "memory");
    for (uint32_t i = 0u; i < kRxRingSize; ++i) {
        uint64_t pa = 0ULL;
        mbuf_t m = alloc_rx_mbuf(&pa);
        if (!m) {
            for (uint32_t j = 0u; j < i; ++j) {
                kpi_mbuf_freem(g_drv->rx_mbufs[j]);
                g_drv->rx_mbufs[j] = nullptr;
            }
            return false;
        }
        g_drv->rx_mbufs[i] = m;
        arm_rx_desc(i, pa);
    }
    g_drv->rx_tail = g_drv->tx_head = g_drv->tx_tail = 0u;
    return true;
}

bool poll_phy_link(bool log_changes) noexcept {
    const uint16_t raw = g_drv->mmio.rd16(kRegPhyStatus);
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
                klog("[RK3588-ETH] Link %s: %u Mbps %s-duplex (PHYstatus=0x%04x)\n",
                     cur.up ? "UP" : "DOWN", cur.speed_mbps, cur.full_duplex ? "full" : "half", raw);
            }
        }
    }
    return cur.up;
}

uint32_t reclaim_tx_locked(TxFreeBatch &free_batch) noexcept {
    uint32_t reclaimed = 0u;
    __asm__ volatile("dsb ld" ::: "memory");
    while (g_drv->tx_tail != g_drv->tx_head && free_batch.count < TxFreeBatch::kCap) {
        const uint32_t idx = g_drv->tx_tail;
        const TxSlotMeta meta = g_drv->tx_meta[idx];
        const uint32_t n = meta.desc_count ? meta.desc_count : 1u;
        const uint32_t last_di = (idx + n - 1u) & (kTxRingSize - 1u);
        if ((g_drv->tx_ring[last_di].opts1 & kDescOwn) != 0u) break;

        g_drv->tx_meta[idx] = {nullptr, 0u, 0u, eth_tx::kTxLinNoSlot};
        g_drv->tx_lin_pool.free(meta.tx_lin_slot);
        for (uint32_t k = 0u; k < n; ++k) {
            const uint32_t di = (idx + k) & (kTxRingSize - 1u);
            g_drv->tx_ring[di].opts1 = (di == (kTxRingSize - 1u)) ? kDescRingEnd : 0u;
        }
        g_drv->tx_tail = (idx + n) & (kTxRingSize - 1u);
        if (meta.mbuf) free_batch.items[free_batch.count++] = meta.mbuf;
        reclaimed++;
    }
    if (reclaimed > 0u) __asm__ volatile("dsb st" ::: "memory");
    return reclaimed;
}

uint32_t poll_rx_batch() noexcept {
    if (!g_drv->running || !g_drv->ifp) return 0u;

    mbuf_t head = nullptr;
    mbuf_t tail = nullptr;
    ifnet_stat_increment_param stats{};
    uint32_t processed = 0u;

    __asm__ volatile("dsb ld" ::: "memory");
    if ((g_drv->rx_ring[g_drv->rx_tail].opts1 & kDescOwn) != 0u) return 0u;
    /* MMIO read drains posted PCIe RX payload writes before CPU reads frame tail bytes. */
    __asm__ volatile("dsb sy" ::: "memory");
    (void)g_drv->mmio.rd32(kRegIntrStatus8125);
    __asm__ volatile("dsb sy" ::: "memory");
    while (processed < kNapiBatchMax) {
        const uint32_t idx = g_drv->rx_tail;
        const uint32_t opts1 = g_drv->rx_ring[idx].opts1;
        if ((opts1 & kDescOwn) != 0u) break;

        mbuf_t m = g_drv->rx_mbufs[idx];
        g_drv->rx_tail = (idx + 1u) & (kRxRingSize - 1u);
        processed++;

        uint32_t frame_len = 0u;
        const bool valid = decode_rx_desc(opts1, kRxBufSize - kEthFcsLen, frame_len);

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

    const uint32_t isr = g_drv->mmio.rd32(kRegIntrStatus8125);
    if (isr != 0u) g_drv->mmio.wr32(kRegIntrStatus8125, isr);

    if (head) kpi_ifnet_input_extended(g_drv->ifp, head, tail, &stats);
    return processed;
}

errno_t rtl_output(ifnet_t ifp, mbuf_t m) noexcept {
    if (!m) return 0;
    if (!g_drv || !g_drv->running) {
        kpi_mbuf_freem(m);
        return 0;
    }

    const size_t total_len = kpi_mbuf_pkthdr_len(m);
    if (total_len < kEthHdrLen || total_len > kEthMaxFrameLen) {
        kpi_IOLockLock(g_drv->tx_lock);
        g_drv->tx_drops++;
        kpi_IOLockUnlock(g_drv->tx_lock);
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
        bool crossed_page = false;
        const uint32_t room = (nsegs < kTxMaxSegs) ? (kTxMaxSegs - nsegs) : 0u;
        if (!eth_tx::split_page_chunks(reinterpret_cast<uintptr_t>(sd), sl, kHostPageSize, chunk_vas,
                                       chunk_lens, room, chunk_n, crossed_page)) {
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
    eth_tx::SubmitBlock blk =
        eth_tx::check_submit(g_drv->tx_head, g_drv->tx_tail, need_descs, need_linear, g_drv->tx_lin_pool,
                             kTxRingSize);

    if (blk == eth_tx::SubmitBlock::RingFull || blk == eth_tx::SubmitBlock::LinBusy) {
        for (uint32_t spin = 0u; spin < 250u; ++spin) {
            g_drv->mmio.wr16(kRegTxPoll8125, kTxPollNpq);
            kpi_IOLockUnlock(g_drv->tx_lock);
            free_batch.flush();
            udelay(2u);
            kpi_IOLockLock(g_drv->tx_lock);
            if (!g_drv->running) {
                kpi_IOLockUnlock(g_drv->tx_lock);
                kpi_mbuf_freem(m);
                return 0;
            }
            reclaim_tx_locked(free_batch);
            blk = eth_tx::check_submit(g_drv->tx_head, g_drv->tx_tail, need_descs, need_linear,
                                       g_drv->tx_lin_pool, kTxRingSize);
            if (blk == eth_tx::SubmitBlock::Ready) break;
        }
    }

    if (blk != eth_tx::SubmitBlock::Ready) {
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
        const uint32_t slot_off = static_cast<uint32_t>(slot) * eth_tx::kTxLinSlotSize;
        uint8_t *dst = g_drv->tx_lin_va + slot_off;
        kpi_mbuf_copydata(m, 0u, total_len, dst);
        cpu_cache_clean_inv(dst, total_len);
        const uint64_t dma = g_drv->tx_lin_pa + slot_off;
        RtlDesc &d = g_drv->tx_ring[head0];
        d.opts2 = 0u;
        d.addr_lo = static_cast<uint32_t>(dma & 0xFFFFFFFFULL);
        d.addr_hi = static_cast<uint32_t>(dma >> 32);
        __asm__ volatile("dsb st" ::: "memory");
        d.opts1 = encode_tx_desc_opts1(static_cast<uint32_t>(total_len), true, true,
                                       head0 == (kTxRingSize - 1u));
        __asm__ volatile("dsb st" ::: "memory");
        g_drv->tx_meta[head0] = {m, 1u, static_cast<uint16_t>(total_len), slot};
        g_drv->tx_head = (head0 + 1u) & (kTxRingSize - 1u);
    } else {
        /* Populate tail descriptors first, first descriptor (OWN) LAST. */
        for (uint32_t s = nsegs; s-- > 0u;) {
            const uint32_t di = (head0 + s) & (kTxRingSize - 1u);
            RtlDesc &d = g_drv->tx_ring[di];
            d.opts2 = 0u;
            d.addr_lo = static_cast<uint32_t>(seg_pa[s] & 0xFFFFFFFFULL);
            d.addr_hi = static_cast<uint32_t>(seg_pa[s] >> 32);
            if (s == 0u) __asm__ volatile("dsb st" ::: "memory");
            d.opts1 = encode_tx_desc_opts1(seg_len[s], s == 0u, s == (nsegs - 1u),
                                           di == (kTxRingSize - 1u));
        }
        __asm__ volatile("dsb st" ::: "memory");
        g_drv->tx_meta[head0] = {m, static_cast<uint16_t>(nsegs), static_cast<uint16_t>(total_len),
                                 eth_tx::kTxLinNoSlot};
        g_drv->tx_head = (head0 + nsegs) & (kTxRingSize - 1u);
    }

    /* Ring RTL8125 TX Normal Priority Queue doorbell (0x90 bit 0) and flush posted PCIe write. */
    g_drv->mmio.wr16(kRegTxPoll8125, kTxPollNpq);
    (void)g_drv->mmio.rd16(kRegTxPoll8125);
    g_drv->tx_packets++;
    g_drv->last_activity_us = now_usec();

    kpi_IOLockUnlock(g_drv->tx_lock);
    free_batch.flush();
    kpi_ifnet_stat_increment_out(ifp, 1u, total_len, 0u);
    return 0;
}

errno_t rtl_ioctl(ifnet_t ifp, unsigned long cmd, void *data) noexcept {
    if (!g_drv) return 19; /* ENODEV */
    switch (cmd) {
    case kSiocSifFlags: {
        const uint16_t fl = kpi_ifnet_flags(ifp);
        const bool want_up = (fl & kIffUp) != 0u;
        const bool want_promisc = (fl & kIffPromisc) != 0u;
        if (want_promisc != g_drv->promisc) {
            g_drv->promisc = want_promisc;
            g_drv->mmio.wr32(kRegRxConfig, build_rx_config(g_drv->promisc));
        }
        if (want_up && !g_drv->running) {
            g_drv->running = true;
            mmio_wr8(g_drv->mmio, kRegChipCmd, kCmdTxEnb | kCmdRxEnb);
            kpi_ifnet_set_flags(ifp, kIffRunning, kIffRunning);
        } else if (!want_up && g_drv->running) {
            g_drv->running = false;
            mmio_wr8(g_drv->mmio, kRegChipCmd, 0u);
            kpi_ifnet_set_flags(ifp, 0u, kIffRunning);
        }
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
        mem_copy(g_drv->mac, req->sa_data, 6u);
        write_mac_hw(g_drv->mac);
        kpi_ifnet_set_lladdr(ifp, g_drv->mac, 6u);
        update_registry_mac(g_drv->mac);
        return 0;
    }
    case kSiocSifMedia:
        return 0;
    case kSiocGifMedia:
    case kSiocGifXMedia:
    case kSiocGifMedia64:
    case kSiocGifMedia32:
    case kSiocGifXMedia64: {
        if (!data) return 22;
        auto *ifmr = static_cast<IfMediaReq64 *>(data);
        ifmr->ifm_current = kIfmEther | kIfmAuto;
        ifmr->ifm_mask = 0;
        ifmr->ifm_status = kIfmAvalid | (g_drv->link_up ? kIfmActive : 0);
        int active = kIfmEther;
        if (g_drv->link_up) {
            if (g_drv->speed_mbps == 2500u) active |= kIfm2500T;
            else if (g_drv->speed_mbps == 1000u) active |= kIfm1000T;
            else if (g_drv->speed_mbps == 100u) active |= kIfm100Tx;
            else active |= kIfm10T;
            active |= g_drv->full_duplex ? (kIfmFdx | kIfmFlow) : kIfmHdx;
        }
        ifmr->ifm_active = active;
        ifmr->ifm_count = 0;
        return 0;
    }
    default:
        return kpi_ether_ioctl(ifp, static_cast<uint32_t>(cmd), data);
    }
}

void napi_worker_thread(void *) {
    const int rt = make_current_thread_realtime(2000u, 500u);
    klog("[RK3588-ETH] napi worker real-time policy %s (kr=%d)\n", rt == 0 ? "on" : "FAILED", rt);
    uint64_t last_phy_us = now_usec();
    for (;;) {
        const uint32_t rx_n = poll_rx_batch();

        uint32_t tx_n = 0u;
        if (g_drv->tx_tail != g_drv->tx_head) {
            TxFreeBatch free_batch{};
            kpi_IOLockLock(g_drv->tx_lock);
            tx_n = reclaim_tx_locked(free_batch);
            kpi_IOLockUnlock(g_drv->tx_lock);
            free_batch.flush();
        }

        const uint64_t now = now_usec();
        if (rx_n > 0u || tx_n > 0u) {
            g_drv->last_activity_us = now;
            if (rx_n >= kNapiBatchMax) continue;
            __asm__ volatile("yield");
            continue;
        }

        if (now - last_phy_us >= link::poll_interval_us(g_drv->link_up)) {
            last_phy_us = now;
            poll_phy_link(true);
        }

        const uint64_t idle_us = now - g_drv->last_activity_us;
        if (idle_us < 500ULL) {
            __asm__ volatile("yield");
        } else if (idle_us < 10000ULL) {
            udelay(5u);
        } else {
            kpi_IOSleep(1u);
        }
    }
}

} // namespace

void *get_ifnet() noexcept {
    return (g_drv && g_drv->online) ? static_cast<void *>(g_drv->ifp) : nullptr;
}

bool register_ethernet() noexcept {
    if (g_drv && g_drv->online) return true;

    const uint64_t mmio_pa = discover_rtl8125_mmio();
    if (mmio_pa == 0ULL) return false;

    g_drv = static_cast<DriverState *>(kpi_IOMallocData(sizeof(DriverState)));
    if (!g_drv) return false;
    mem_zero(g_drv, sizeof(DriverState));

    g_drv->tx_lock = kpi_IOLockAlloc();
    if (!g_drv->tx_lock) return false;

    if (!g_drv->mmio.map(mmio_pa, kRtl8125MmioSize)) {
        klog("[RK3588-ETH] failed to map RTL8125B MMIO @ 0x%llx\n",
             static_cast<unsigned long long>(mmio_pa));
        return false;
    }

    const uint32_t txcfg_raw = g_drv->mmio.rd32(kRegTxConfig);
    if (txcfg_raw == 0xFFFFFFFFu) {
        klog("[RK3588-ETH] RTL8125B MMIO @ 0x%llx returned 0xFFFFFFFF\n",
             static_cast<unsigned long long>(mmio_pa));
        return false;
    }

    read_mac_hw(g_drv->mac, kRegMac0, kRegMac4);
    if (!is_valid_unicast_mac(g_drv->mac)) {
        read_mac_hw(g_drv->mac, kRegMac0Bkp, kRegMac0Bkp + 4u);
    }
    if (!is_valid_unicast_mac(g_drv->mac)) {
        fill_fallback_mac(g_drv->mac);
        klog("[RK3588-ETH] WARNING: blank RTL8125B eFuse; using locally-administered MAC "
             "%02x:%02x:%02x:%02x:%02x:%02x (override with ifconfig en0 ether)\n",
             g_drv->mac[0], g_drv->mac[1], g_drv->mac[2], g_drv->mac[3], g_drv->mac[4], g_drv->mac[5]);
    }

    if (!reset_nic()) {
        klog("[RK3588-ETH] RTL8125B software reset timed out\n");
        return false;
    }

    if (!init_rings()) {
        klog("[RK3588-ETH] DMA ring allocation failed\n");
        return false;
    }

    /* Program RTL8125B single-queue 16-byte 64-bit DMA mode. */
    mmio_wr8(g_drv->mmio, kRegCfg9346, kCfg9346Unlock);
    g_drv->mmio.wr32(kRegIntrMask8125, 0u);
    g_drv->mmio.wr32(kRegIntrStatus8125, 0xFFFFFFFFu);
    g_drv->mmio.wr32(kRegRssCtrl8125, 0u);
    const uint16_t cplus = static_cast<uint16_t>(g_drv->mmio.rd16(kRegCPlusCmd) & ~(kCPlusRxChkSum | kCPlusRxVlan));
    g_drv->mmio.wr16(kRegCPlusCmd, cplus);
    g_drv->mmio.wr16(kRegRxMaxSize, static_cast<uint16_t>(kRxBufSize));
    mmio_wr8(g_drv->mmio, kRegMaxTxPktSize, kMaxTxPktSizeDefault);

    const uint32_t mac_lo = static_cast<uint32_t>(g_drv->mac[0]) | (static_cast<uint32_t>(g_drv->mac[1]) << 8) |
                            (static_cast<uint32_t>(g_drv->mac[2]) << 16) |
                            (static_cast<uint32_t>(g_drv->mac[3]) << 24);
    const uint32_t mac_hi = static_cast<uint32_t>(g_drv->mac[4]) | (static_cast<uint32_t>(g_drv->mac[5]) << 8);
    g_drv->mmio.wr32(kRegMac0, mac_lo);
    g_drv->mmio.wr32(kRegMac4, mac_hi);
    g_drv->mmio.wr32(kRegMar0, 0xFFFFFFFFu);
    g_drv->mmio.wr32(kRegMar4, 0xFFFFFFFFu);
    g_drv->mmio.wr32(kRegTxDescHi, static_cast<uint32_t>(g_drv->tx_ring_pa >> 32));
    g_drv->mmio.wr32(kRegTxDescLo, static_cast<uint32_t>(g_drv->tx_ring_pa & 0xFFFFFFFFULL));
    g_drv->mmio.wr32(kRegRxDescHi, static_cast<uint32_t>(g_drv->rx_ring_pa >> 32));
    g_drv->mmio.wr32(kRegRxDescLo, static_cast<uint32_t>(g_drv->rx_ring_pa & 0xFFFFFFFFULL));
    mmio_wr8(g_drv->mmio, kRegChipCmd, kCmdTxEnb | kCmdRxEnb);
    g_drv->mmio.wr32(kRegTxConfig, kTxConfigDefault);
    g_drv->mmio.wr32(kRegRxConfig, build_rx_config(false));
    mmio_wr8(g_drv->mmio, kRegCfg9346, kCfg9346Lock);
    keep_writes_in_order();
    configure_phy_full_speed();
    g_drv->mtu = 1500u;
    (void)poll_phy_link(false);

    static constexpr uint8_t kBroadcast[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    ifnet_init_params init{};
    init.uniqueid = "rk3588-rtl8125-en0";
    init.uniqueid_len = 18u;
    init.name = "en";
    init.unit = 0u;
    init.family = kIfnetFamilyEther;
    init.type = kIftEther;
    init.output = rtl_output;
    init.demux = kpi_ether_demux;
    init.add_proto = kpi_ether_add_proto;
    init.del_proto = kpi_ether_del_proto;
    init.check_multi = kpi_ether_check_multi;
    init.framer = kpi_ether_frameout;
    init.softc = g_drv;
    init.ioctl = rtl_ioctl;
    init.broadcast_addr = kBroadcast;
    init.broadcast_len = 6u;
    errno_t err = kpi_ifnet_allocate(&init, &g_drv->ifp);
    if (err != 0 || !g_drv->ifp) {
        klog("[RK3588-ETH] ifnet_allocate(en0) failed: err=%d\n", err);
        return false;
    }
    kpi_ifnet_set_mtu(g_drv->ifp, g_drv->mtu);
    kpi_ifnet_set_addrlen(g_drv->ifp, 6u);
    kpi_ifnet_set_hdrlen(g_drv->ifp, kEthHdrLen);
    kpi_ifnet_set_baudrate(g_drv->ifp,
                           g_drv->link_up ? static_cast<uint64_t>(g_drv->speed_mbps) * 1000000ULL : 0ULL);
    kpi_ifnet_set_flags(g_drv->ifp, kIffBroadcast | kIffSimplex | kIffMulticast | kIffRunning, 0xFFFFu);
    kpi_ifnet_set_offload(g_drv->ifp, 0u);
    sockaddr_dl sdl{};
    sdl.sdl_len = sizeof(sockaddr_dl);
    sdl.sdl_family = kAfLink;
    sdl.sdl_type = kIftEther;
    sdl.sdl_alen = 6u;
    mem_copy(sdl.sdl_data, g_drv->mac, 6u);
    err = kpi_ifnet_attach(g_drv->ifp, &sdl);
    if (err != 0) {
        klog("[RK3588-ETH] ifnet_attach(en0) failed: err=%d\n", err);
        return false;
    }
    kpi_bpfattach(g_drv->ifp, kDltEn10mb, kEthHdrLen);
    g_drv->running = g_drv->online = true;
    register_io_ethernet_registry(g_drv->mac, g_drv->link_up, g_drv->speed_mbps);
    g_drv->last_activity_us = now_usec();
    kpi_IOCreateThread(napi_worker_thread, nullptr);

    klog("[RK3588-ETH] ONLINE! en0 RTL8125B (XID=0x%08x MMIO=0x%llx MAC=%02x:%02x:%02x:%02x:%02x:%02x "
         "rx=0x%llx tx=0x%llx) link=%s %uMbps %s\n",
         txcfg_raw & kTxConfigXidMask, static_cast<unsigned long long>(mmio_pa), g_drv->mac[0], g_drv->mac[1],
         g_drv->mac[2], g_drv->mac[3], g_drv->mac[4], g_drv->mac[5],
         static_cast<unsigned long long>(g_drv->rx_ring_pa), static_cast<unsigned long long>(g_drv->tx_ring_pa),
         g_drv->link_up ? "UP" : "DOWN", g_drv->speed_mbps, g_drv->full_duplex ? "FD" : "HD");
    return true;
}

} // namespace malum::rk3588_rtl8125
