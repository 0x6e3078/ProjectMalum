/* Clean-room Production-Grade RP1 Cadence GEM Gigabit Ethernet (en0) Driver
 * for Project Malum (macOS 27.2.1 on Raspberry Pi 5 / BCM2712 + RP1 + BCM54213PE).
 *
 * Architecture:
 *   - Direct RP1 Cadence GEM (rev 0x00070109 @ 0x1f00100000) 64-bit Scatter-Gather DMA
 *   - 256-slot RX ring (512 KiB pre-armed 2 KiB XNU mbuf clusters) + 256-slot TX ring
 *   - True zero-copy RX & scatter-gather TX directly via mbuf_data_to_physical()
 *   - Hardware IPv4/TCP/UDP/IPv6 TX & RX checksum offload (TXCOEN + RXCOEN + RBOF=2)
 *   - Line-rate RP1 AXI pipelining (GEM_AMP = 0x00010808: ar2r=8, aw2w=8, aw2b_fill=1)
 *   - IEEE 802.3x PAUSE hardware flow control + 16-beat AXI bursts + full packet SRAM
 *   - BCM54213PE RGMII-ID PHY MDIO management (1000/100/10 Mbps Full/Half Duplex)
 *   - Interrupts through RP1's MSI-X (malum_eth_irq=0, or a failed test at start: the worker polls), with
 *     moderation that follows the packet rate
 *   - TCP segmentation in the driver (eth_gso.hpp; malum_eth_tso=0 turns it off)
 *   - Full BSD ifnet (en0), BPF (tcpdump), & SIOCGIFMEDIA support
 */

#include "eth_rp1_macb.hpp"
#include "boot_device.hpp"
#include "eth_gso.hpp"
#include "eth_tx.hpp"
#include "link_state.hpp"
#include "malum_platform.hpp"
#include "netdisk.hpp"
#include "rp1_msi.hpp"
#include "vc_mailbox.hpp"
#include "vma2_kpi.hpp"

namespace malum::eth {

namespace {

inline constexpr uint64_t kPcie2Phys = 0x1000120000ULL;
inline constexpr uint64_t kRp1GemPhys = 0x1f00100000ULL;
inline constexpr uint32_t kRxRingSize = 512u;                /* 512 * 16B = 8 KiB (uncached ml_io_map ring) */
inline constexpr uint32_t kTxRingSize = eth_tx::kTxRingSize; /* 1024 * 16B = 16 KiB (full 16 KiB page) */
inline constexpr uint32_t kRxBufSize = 2048u;
inline constexpr uint32_t kRxBufOffset = 2u; /* 2-byte RBOF -> 4-byte aligned IP header */
inline constexpr uint32_t kNapiBatchMax = 128u;
inline constexpr uint32_t kTxMaxSegs = eth_tx::kTxMaxSegs;

/* Cadence GEM register offsets */
inline constexpr uint32_t kRegNcr = 0x0000u;        /* Network Control */
inline constexpr uint32_t kRegNcfgr = 0x0004u;      /* Network Config */
inline constexpr uint32_t kRegNsr = 0x0008u;        /* Network Status */
inline constexpr uint32_t kRegUsrio = 0x000Cu;      /* User IO (RGMII) */
inline constexpr uint32_t kRegDmacfg = 0x0010u;     /* DMA Config */
inline constexpr uint32_t kRegTsr = 0x0014u;        /* Transmit Status */
inline constexpr uint32_t kRegRbqp = 0x0018u;       /* RX Queue Base Lo */
inline constexpr uint32_t kRegTbqp = 0x001Cu;       /* TX Queue Base Lo */
inline constexpr uint32_t kRegRsr = 0x0020u;        /* Receive Status */
inline constexpr uint32_t kRegIsr = 0x0024u;        /* Interrupt Status */
inline constexpr uint32_t kRegIer = 0x0028u;        /* Interrupt Enable */
inline constexpr uint32_t kRegIdr = 0x002Cu;        /* Interrupt Disable */
inline constexpr uint32_t kRegMan = 0x0034u;        /* PHY Maintenance (MDIO) */
inline constexpr uint32_t kRegAmp = 0x0054u;        /* AXI Max Pipeline */
inline constexpr uint32_t kRegIntmod = 0x005Cu;     /* Interrupt moderation: RX in bits 7:0, 800 ns units */
inline constexpr uint32_t kRegHrb = 0x0080u;        /* Multicast Hash Bottom */
inline constexpr uint32_t kRegHrt = 0x0084u;        /* Multicast Hash Top */
inline constexpr uint32_t kRegSa1b = 0x0088u;       /* Specific Addr 1 Bottom */
inline constexpr uint32_t kRegSa1t = 0x008Cu;       /* Specific Addr 1 Top */
inline constexpr uint32_t kRegMid = 0x00FCu;        /* Module ID */
inline constexpr uint32_t kRegRxResource = 0x01A0u; /* Frames lost for want of a buffer; cleared by reading */
inline constexpr uint32_t kRegRxOverrun = 0x01A4u;  /* Frames lost in the GEM; cleared by reading */
inline constexpr uint32_t kRegDcfg1 = 0x0280u;      /* Design Config 1 */
inline constexpr uint32_t kRegDcfg6 = 0x0294u;      /* Design Config 6 */
inline constexpr uint32_t kRegTbqpQ = 0x0440u;      /* Secondary TX Queue Bases */
inline constexpr uint32_t kRegRbqpQ = 0x0480u;      /* Secondary RX Queue Bases */
inline constexpr uint32_t kRegTbqph = 0x04C8u;      /* TX Queue Base Hi */
inline constexpr uint32_t kRegRbqph = 0x04D4u;      /* RX Queue Base Hi */
inline constexpr uint32_t kRegIdrQ = 0x0620u;       /* Secondary Queue IDR */

/* NCR bits */
inline constexpr uint32_t kNcrRe = (1u << 2);
inline constexpr uint32_t kNcrTe = (1u << 3);
inline constexpr uint32_t kNcrMpe = (1u << 4);
inline constexpr uint32_t kNcrClrstat = (1u << 5);
inline constexpr uint32_t kNcrTstart = (1u << 9);
inline constexpr uint32_t kNcrThalt = (1u << 10);

/* Interrupt bits (ISR, IER, IDR) */
inline constexpr uint32_t kIntMdioDone = 1u << 0, kIntRxDone = 1u << 1, kIntRxNoBuffer = 1u << 2,
                          kIntTxIdle = 1u << 3, kIntTxRetry = 1u << 5, kIntTxCorrupt = 1u << 6,
                          kIntRxOverrun = 1u << 10, kIntBusError = 1u << 11;
inline constexpr uint32_t kIntTxError = kIntTxRetry | kIntTxCorrupt | kIntBusError;
inline constexpr uint32_t kIntRxError = kIntRxNoBuffer | kIntRxOverrun | kIntBusError;
/* No interrupt per transmitted frame: kIntTxIdle comes when the GEM has run out of frames, and senders reclaim. */
inline constexpr uint32_t kIntWanted = kIntRxDone | kIntTxIdle | kIntTxError | kIntRxError;
inline constexpr uint32_t kDcfg1IrqReadClear = 1u << 23;

/* RP1 interrupt 6 (bcm2712-rpi-5-b.dtb, ethernet@100000, level), on MIP0 vector 6. The same number is its index
 * in the interrupts of /arm-io/rp1-msi, see malum_pack.py. */
inline constexpr unsigned kMsiLine = 6u;

/* NCFGR bits */
inline constexpr uint32_t kNcfgrSpd = (1u << 0);
inline constexpr uint32_t kNcfgrFd = (1u << 1);
inline constexpr uint32_t kNcfgrCaf = (1u << 4);
inline constexpr uint32_t kNcfgrMti = (1u << 6);
inline constexpr uint32_t kNcfgrBig = (1u << 8);
inline constexpr uint32_t kNcfgrGbe = (1u << 10);
inline constexpr uint32_t kNcfgrPae = (1u << 13);
inline constexpr uint32_t kNcfgrRbof2 = (2u << 14);
inline constexpr uint32_t kNcfgrDrfcs = (1u << 17);
inline constexpr uint32_t kNcfgrClkDiv128 = (6u << 18); /* 200MHz / 128 = 1.56MHz MDC */
inline constexpr uint32_t kNcfgrDbw128 = (2u << 21);    /* 128-bit RP1 AXI bus width (DCFG1.DBWDEF=4) */
inline constexpr uint32_t kNcfgrDcpf = (1u << 23);      /* Disable copy of pause frames */
inline constexpr uint32_t kNcfgrRxcoen = (1u << 24);

/* DMACFG bits */
inline constexpr uint32_t kDmacfgFbldo16 = 16u;
inline constexpr uint32_t kDmacfgRxbms3 = (3u << 8);
inline constexpr uint32_t kDmacfgTxpbms = (1u << 10);
inline constexpr uint32_t kDmacfgTxcoen = (1u << 11);
inline constexpr uint32_t kDmacfgRxbs2k = ((kRxBufSize / 64u) << 16);
inline constexpr uint32_t kDmacfgAddr64 = (1u << 30);

/* RX/TX descriptor bits */
inline constexpr uint32_t kRxAddrUsed = (1u << 0);
inline constexpr uint32_t kRxAddrWrap = (1u << 1);
inline constexpr uint32_t kRxCtrlSof = (1u << 14);
inline constexpr uint32_t kRxCtrlEof = (1u << 15);
inline constexpr uint32_t kTxCtrlLast = eth_tx::kTxCtrlLast;
inline constexpr uint32_t kTxCtrlWrap = eth_tx::kTxCtrlWrap;
inline constexpr uint32_t kTxCtrlUsed = eth_tx::kTxCtrlUsed;

/* RP1 GPIO/RIO/PAD bank offsets relative to RP1 BAR1. */
inline constexpr uint32_t kRp1IoBank0 = 0x000D0000u;
inline constexpr uint32_t kRp1RioBank0 = 0x000E0000u;
inline constexpr uint32_t kRp1PadBank0 = 0x000F0000u;
inline constexpr uint32_t kRp1BankStride = 0x4000u;
inline constexpr uint32_t kPhyResetBank = 1u; /* GPIO 28..33 live in bank 1 */
inline constexpr uint32_t kPhyResetIdx = 4u;  /* GPIO 32 - 28 */

/* Darwin BSD networking constants (verified against xnu-11215.1.10) */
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
inline constexpr uint32_t kIfnetCsumIp = 0x00000001u;
inline constexpr uint32_t kIfnetCsumTcp = 0x00000002u;
inline constexpr uint32_t kIfnetCsumUdp = 0x00000004u;
inline constexpr uint32_t kIfnetCsumTcp6 = 0x00000020u;
inline constexpr uint32_t kIfnetCsumUdp6 = 0x00000040u;
inline constexpr uint32_t kIfnetVlanMtu = 0x00020000u;
inline constexpr uint32_t kIfnetTso4 = 0x00200000u;
inline constexpr uint32_t kIfnetTso6 = 0x00400000u;
inline constexpr uint32_t kMbufTso4 = 0x00100000u;
inline constexpr uint32_t kMbufTso6 = 0x00200000u;
inline constexpr uint32_t kAfInet = 2u, kAfInet6 = 30u;
inline constexpr uint32_t kIfnetRxCsum = 0x20000000u;
inline constexpr uint32_t kMbufCsumDidIp = 0x0100u;
inline constexpr uint32_t kMbufCsumIpGood = 0x0200u;
inline constexpr uint32_t kMbufCsumDidData = 0x0400u;
inline constexpr uint32_t kMbufCsumPseudoHdr = 0x0800u;

/* Darwin ARM64 SIOC* ioctl codes */
inline constexpr unsigned long kSiocSifFlags = 0x80206910UL;    /* _IOW('i', 16, ifreq[32]) */
inline constexpr unsigned long kSiocAddMulti = 0x80206931UL;    /* _IOW('i', 49, ifreq[32]) */
inline constexpr unsigned long kSiocDelMulti = 0x80206932UL;    /* _IOW('i', 50, ifreq[32]) */
inline constexpr unsigned long kSiocSifMtu = 0x80206934UL;      /* _IOW('i', 52, ifreq[32]) */
inline constexpr unsigned long kSiocSifMedia = 0xc0206937UL;    /* _IOWR('i', 55, ifreq[32]) */
inline constexpr unsigned long kSiocGifMedia64 = 0xc0306938UL;  /* _IOWR('i', 56, ifmediareq[48]) */
inline constexpr unsigned long kSiocGifMedia32 = 0xc0286938UL;  /* _IOWR('i', 56, ifmediareq[40]) */
inline constexpr unsigned long kSiocGifXMedia64 = 0xc0306948UL; /* _IOWR('i', 72, ifmediareq[48]) */
inline constexpr unsigned long kSiocSifLladdr = 0x8020693cUL;   /* _IOW('i', 60, ifreq[32]) */

/* IFM media bits */
inline constexpr int kIfmEther = 0x00000020;
inline constexpr int kIfmAuto = 0;
inline constexpr int kIfm10T = 3;
inline constexpr int kIfm100Tx = 6;
inline constexpr int kIfm1000T = 16;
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

/* Cadence GEM 64-bit DMA descriptor (16 bytes when ADDR64=1, PTP_EXT=0) */
struct alignas(16) GemDesc64 {
    volatile uint32_t addr;
    volatile uint32_t ctrl;
    volatile uint32_t addrh;
    volatile uint32_t resvd;
};
static_assert(sizeof(GemDesc64) == 16u, "GEM 64-bit DMA descriptor must be 16 bytes");
static_assert(kTxRingSize * sizeof(GemDesc64) <= kHostPageSize, "TX ring must fit in one 16 KiB page");
static_assert((kTxRingSize & (kTxRingSize - 1u)) == 0u, "TX ring size must be a power of two");
inline constexpr size_t kTxLinBytes = static_cast<size_t>(eth_tx::kTxLinSlots) * eth_tx::kTxLinSlotSize;
static_assert((kTxLinBytes % kHostPageSize) == 0u, "TX bounce pool must be a whole number of 16 KiB pages");
static_assert(eth_tx::kTxMaxFrameLen <= eth_tx::kTxLinSlotSize,
              "TX bounce slot must hold a maximum Ethernet frame");

/* kern_event_msg with net_event_data, for ifnet_event() */
struct LinkEvent {
    uint32_t total_size, vendor, event_class, subclass, id, code;
    uint32_t family, unit;
    char name[16];
};
inline constexpr uint32_t kEvLinkOff = 12u, kEvLinkOn = 13u;

struct TxSlotMeta {
    mbuf_t mbuf;
    uint16_t desc_count;
    uint16_t byte_len;
    uint8_t tx_lin_slot; /* eth_tx::kTxLinNoSlot when zero-copy, else 0..kTxLinSlots-1 */
};

struct TxFreeBatch {
    static constexpr uint32_t kCap = 256u;
    mbuf_t items[kCap];
    uint32_t count = 0u;

    void flush() noexcept {
        for (uint32_t i = 0; i < count; ++i) {
            kpi_mbuf_freem(items[i]);
        }
        count = 0u;
    }
};

/* Heap-allocated driver state to keep static .bss tiny */
struct DriverState {
    MmioRegion mmio;
    IOLock *tx_lock;
    IOLock *mdio_lock;
    uint32_t phy_addr; /* set by find_phy() */
    ifnet_t ifp;

    /* 64-bit physically contiguous descriptor rings (each 256 * 16B = 4 KiB) */
    IOBufferMemoryDescriptor *rx_ring_md;
    IOBufferMemoryDescriptor *tx_ring_md;
    IOBufferMemoryDescriptor *dummy_md;
    IOBufferMemoryDescriptor *tx_lin_md;

    GemDesc64 *rx_ring;
    GemDesc64 *tx_ring;
    GemDesc64 *dummy_desc;
    uint8_t *tx_lin_va;

    uint64_t rx_ring_pa;
    uint64_t tx_ring_pa;
    uint64_t dummy_pa;
    uint64_t tx_lin_pa;
    eth_tx::BouncePool tx_lin_pool; /* 8 x 2 KiB bounce slots inside the 16 KiB tx_lin page */
    uint64_t dma_hi_mask;           /* 0x10_0000_0000ULL (64 GiB hole-free RC_BAR4) */
    uint64_t rp1_bar1_pa;           /* Live RP1 BAR1 CPU physical base (0x1c_0000_0000 or 0x1f_0000_0000) */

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
    bool mdio_fault;
    bool promisc;
    bool running;
    bool stopped; /* by quiesce(), until the restart (tx_lock) */
    bool online;
    bool tx_kick;                /* malum_eth_txkick: restart a transmitter that stopped with frames queued */
    uint32_t tx_bytes;           /* queued by macOS and not sent yet (tx_lock) */
    uint64_t tx_queued, tx_done; /* frames put into and taken out of the ring (tx_lock) */
    uint32_t tx_wait;            /* senders sleep on its address */
    uint32_t tx_waiters;         /* atomic count of senders sleeping on tx_wait */
    platform::DeviceDmaRegion gso_headers; /* one slot of kMaxHeader for each descriptor */

    bool irq_on;
    bool irq_routed; /* RP1's line is set up, which works only once */
    bool isr_read_clears;
    uint32_t irq_hits; /* the worker sleeps on its address */
    uint32_t irq_status;
    uint32_t irq_empty; /* interrupts without a cause */
    uint32_t irq_late;  /* work that only the time limit found */
    uint32_t irq_moderation;
    uint32_t rate_packets;
    uint64_t rate_start_us;
    uint64_t wakeups, rx_no_buffer, rx_overruns;
    uint64_t published_us, published_packets;
    volatile uint64_t last_activity_us;

    platform::DeviceDmaRegion raw_frames; /* kTxRawFrames slots of kTxLinSlotSize */
    uint32_t raw_next;
    uint32_t raw_used;   /* under tx_lock */
    bool raw_on;         /* the network disk uses the port: RX/TX stay on without en0 */
    bool worker_asleep;  /* raw_kick() must wake the worker */
    bool stub_link_told; /* the TimeSync stub has seen link up */

    uint64_t rx_packets;
    uint64_t tx_packets;
    uint64_t rx_drops;
    uint64_t tx_drops;
    eth_tx::Counters tx_counters;
};

DriverState *g_drv = nullptr;

inline uint64_t to_rp1_dma(uint64_t host_pa) noexcept {
    return host_pa | g_drv->dma_hi_mask;
}

/* =========================================================================
 * BCM54213PE MDIO PHY Access (Clause 22 via MACB_MAN)
 * ========================================================================= */
bool mdio_wait_idle() noexcept {
    for (uint32_t i = 0; i < 10000u; ++i) {
        if ((g_drv->mmio.rd32(kRegNsr) & 0x04u) != 0u) return true;
        udelay(2u);
    }
    return false;
}

int mdio_read(uint32_t phy, uint32_t reg) noexcept {
    kpi_IOLockLock(g_drv->mdio_lock);
    if (!mdio_wait_idle()) {
        kpi_IOLockUnlock(g_drv->mdio_lock);
        return -1;
    }
    const uint32_t cmd = (1u << 30) | (2u << 28) | ((phy & 0x1Fu) << 23) | ((reg & 0x1Fu) << 18) | (2u << 16);
    g_drv->mmio.wr32(kRegMan, cmd);
    if (!mdio_wait_idle()) {
        kpi_IOLockUnlock(g_drv->mdio_lock);
        return -1;
    }
    const int val = static_cast<int>(g_drv->mmio.rd32(kRegMan) & 0xFFFFu);
    kpi_IOLockUnlock(g_drv->mdio_lock);
    return val;
}

bool mdio_write(uint32_t phy, uint32_t reg, uint16_t val) noexcept {
    kpi_IOLockLock(g_drv->mdio_lock);
    if (!mdio_wait_idle()) {
        kpi_IOLockUnlock(g_drv->mdio_lock);
        return false;
    }
    const uint32_t cmd =
        (1u << 30) | (1u << 28) | ((phy & 0x1Fu) << 23) | ((reg & 0x1Fu) << 18) | (2u << 16) | val;
    g_drv->mmio.wr32(kRegMan, cmd);
    const bool ok = mdio_wait_idle();
    kpi_IOLockUnlock(g_drv->mdio_lock);
    return ok;
}

/* The PHY answers at address 1 on the Pi 5 and Pi 500 (bcm2712-rpi-5-b.dts: ethernet-phy@1) and at 0 on the CM5
 * (bcm2712-rpi-cm5-cm5io.dts: ethernet-phy@0). */
bool find_phy(int &id1, int &id2) noexcept {
    static constexpr uint32_t kAddrs[] = {1u, 0u};
    for (const uint32_t addr : kAddrs) {
        id1 = mdio_read(addr, 2u);
        id2 = mdio_read(addr, 3u);
        if (id1 >= 0 && id2 >= 0 && (id1 != 0xFFFF || id2 != 0xFFFF)) {
            g_drv->phy_addr = addr;
            return true;
        }
    }
    return false;
}

bool reset_phy_via_rp1_gpio() noexcept {
    MmioRegion gpio{};
    const uint64_t base = g_drv->rp1_bar1_pa + kRp1IoBank0;
    if (!gpio.map(base, 0x30000u)) {
        klog("[MALUM-ETH] failed to map RP1 GPIO banks @ 0x%llx\n", static_cast<unsigned long long>(base));
        return false;
    }

    const uint32_t bank_off = kPhyResetBank * kRp1BankStride;
    const uint32_t io_ctrl = bank_off + kPhyResetIdx * 8u + 0x04u; /* GPIO<x>_CTRL */
    const uint32_t pad_off =
        (kRp1PadBank0 - kRp1IoBank0) + bank_off + kPhyResetIdx * 4u + 0x04u; /* PADS_GPIO<x> */
    const uint32_t rio_off = (kRp1RioBank0 - kRp1IoBank0) + bank_off;
    const uint32_t mask = 1u << kPhyResetIdx;

    /* Mux pin 32 to GPIO function 5 (bank 1), input enabled (PAD.IE = bit 6). */
    gpio.wr32(io_ctrl, 5u);
    gpio.wr32(pad_off, 1u << 6u);
    gpio.wr32(rio_off + 0x2004u, mask); /* RIO_OE_SET */

    /* BCM54213PE PHY reset is active-low on GPIO 32: assert 5 ms, then deassert.
     * Sleep cooperatively so concurrent IOKit/APFS/IOMFB boot threads can progress. */
    gpio.wr32(rio_off + 0x3000u, mask); /* RIO_OUT_CLR */
    kpi_IOSleep(5u);
    gpio.wr32(rio_off + 0x2000u, mask); /* RIO_OUT_SET */
    kpi_IOSleep(150u);
    return true;
}

void write_mac_hw(const uint8_t mac[6]) noexcept {
    const uint32_t bot = static_cast<uint32_t>(mac[0]) | (static_cast<uint32_t>(mac[1]) << 8) |
                         (static_cast<uint32_t>(mac[2]) << 16) | (static_cast<uint32_t>(mac[3]) << 24);
    const uint32_t top = static_cast<uint32_t>(mac[4]) | (static_cast<uint32_t>(mac[5]) << 8);
    g_drv->mmio.wr32(kRegSa1b, bot);
    g_drv->mmio.wr32(kRegSa1t, top);
}

void apply_mac_link_config(uint32_t speed_mbps, bool fdx, bool promisc) noexcept {
    uint32_t ncfgr = kNcfgrPae | kNcfgrDrfcs | kNcfgrClkDiv128 | kNcfgrDbw128 | kNcfgrDcpf | kNcfgrRxcoen |
                     kNcfgrRbof2 | kNcfgrMti | kNcfgrBig;
    if (speed_mbps == 1000u) {
        ncfgr |= kNcfgrGbe;
    } else if (speed_mbps == 100u) {
        ncfgr |= kNcfgrSpd;
    }
    if (fdx) ncfgr |= kNcfgrFd;
    if (promisc) ncfgr |= kNcfgrCaf;
    g_drv->mmio.wr32(kRegNcfgr, ncfgr);
}

/* Tells macOS about the cable. Without it configd keeps the old address and routes when the cable is moved. */
void post_link_event(bool up) noexcept {
    LinkEvent ev{sizeof(LinkEvent), 1u, 1u, 2u, 0u, up ? kEvLinkOn : kEvLinkOff, kIfnetFamilyEther, 0u, "en"};
    (void)kpi_ifnet_event(g_drv->ifp, &ev);
}

bool poll_phy_link(bool log_changes) noexcept {
    /* Read BMSR twice (link-down bit is latch-low per IEEE 802.3) */
    (void)mdio_read(g_drv->phy_addr, 1u);
    const int bmsr = mdio_read(g_drv->phy_addr, 1u);
    int aux = -1;
    if (bmsr >= 0 && (bmsr & 0xFFFF) != 0xFFFF && (bmsr & 0x0004) != 0) {
        aux = mdio_read(g_drv->phy_addr, 0x19u);
    }
    const link::State prev{g_drv->link_up, g_drv->speed_mbps, g_drv->full_duplex, g_drv->mdio_fault};
    const link::Step next = link::step(prev, bmsr, aux);
    g_drv->link_up = next.state.up;
    g_drv->speed_mbps = next.state.speed_mbps;
    g_drv->full_duplex = next.state.full_duplex;
    g_drv->mdio_fault = next.state.mdio_fault;

    if (next.changed) {
        apply_mac_link_config(g_drv->speed_mbps, g_drv->full_duplex, g_drv->promisc);
        if (g_drv->ifp) {
            kpi_ifnet_set_baudrate(
                g_drv->ifp, next.state.up ? static_cast<uint64_t>(g_drv->speed_mbps) * 1000000ULL : 0ULL);
        }
        /* This allocates memory. With a disk behind this port that could wait for a write which
         * waits for this thread, so then only the first link up is reported. */
        if (!g_drv->raw_on || (next.state.up && !g_drv->stub_link_told)) {
            update_ethernet_stub_link(next.state.up, g_drv->speed_mbps);
            if (g_drv->online && next.state.up != prev.up) post_link_event(next.state.up);
            g_drv->stub_link_told = next.state.up;
        }
        if (log_changes && next.log) {
            if (next.fault)
                klog(
                    "[MALUM-ETH] Link DOWN (MDIO fault): %u Mbps %s-duplex preserved (BCM54213PE RGMII-ID)\n",
                    g_drv->speed_mbps, g_drv->full_duplex ? "full" : "half");
            else
                klog("[MALUM-ETH] Link %s: %u Mbps %s-duplex (BCM54213PE RGMII-ID)\n",
                     next.state.up ? "UP" : "DOWN", g_drv->speed_mbps, g_drv->full_duplex ? "full" : "half");
        }
    }
    return next.state.up;
}

/* =========================================================================
 * RX & TX Ring Allocation, Arming, Zero-Copy Reclaim, and NAPI Processing
 * ========================================================================= */
mbuf_t alloc_rx_mbuf(uint64_t *out_pa) noexcept {
    mbuf_t m = nullptr;
    unsigned int one_chunk = 1u;
    if (kpi_mbuf_allocpacket(kMbufDontWait, kRxBufSize, &one_chunk, &m) != 0 || !m) {
        return nullptr;
    }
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
    /* Invalidate cache BEFORE giving buffer to non-coherent RP1 DMA */
    cpu_cache_clean_inv(data, kRxBufSize);
    *out_pa = to_rp1_dma(pa);
    return m;
}

void arm_rx_desc(uint32_t idx, uint64_t dma_pa) noexcept {
    /* rx_ring is mapped uncached via ml_io_map(): zero 64-byte cache-line false sharing! */
    GemDesc64 &d = g_drv->rx_ring[idx];
    const uint32_t wrap = (idx == kRxRingSize - 1u) ? kRxAddrWrap : 0u;
    d.ctrl = 0u;
    d.addrh = static_cast<uint32_t>(dma_pa >> 32);
    d.resvd = 0u;
    __asm__ volatile("dsb st" ::: "memory");
    /* Clear USED (bit 0) LAST so GEM only sees fully populated descriptor */
    d.addr = (static_cast<uint32_t>(dma_pa) & ~3u) | wrap;
    __asm__ volatile("dsb st" ::: "memory");
}

bool init_rings() noexcept {
    g_drv->rx_ring_md =
        kpi_IOBufferMemoryDescriptor_withOptions(kIODirectionInOut, kHostPageSize, kHostPageSize);
    g_drv->tx_ring_md =
        kpi_IOBufferMemoryDescriptor_withOptions(kIODirectionInOut, kHostPageSize, kHostPageSize);
    g_drv->dummy_md =
        kpi_IOBufferMemoryDescriptor_withOptions(kIODirectionInOut, kHostPageSize, kHostPageSize);
    g_drv->tx_lin_md = kpi_IOBufferMemoryDescriptor_withOptions(
        kIODirectionInOut | 0x00000010u /* kIOMemoryPhysicallyContiguous */, kTxLinBytes, kHostPageSize);
    if (!g_drv->rx_ring_md || !g_drv->tx_ring_md || !g_drv->dummy_md || !g_drv->tx_lin_md) {
        return false;
    }
    auto prep_uncached = [](IOBufferMemoryDescriptor *bmd, uint64_t *out_pa) noexcept -> void * {
        auto *md = reinterpret_cast<IOMemoryDescriptor *>(bmd);
        if (kpi_IOGeneralMemoryDescriptor_prepare(md, kIODirectionInOut) != kIOReturnSuccess) return nullptr;
        IOByteCount seg_len = 0;
        const uint64_t pa = kpi_IOGeneralMemoryDescriptor_getPhysicalSegment(md, 0u, &seg_len, 0u);
        if (!pa || seg_len < kHostPageSize) return nullptr;
        void *cached = kpi_IOBufferMemoryDescriptor_getBytesNoCopy(bmd);
        if (!cached) return nullptr;
        /* Zero & flush cached alias ONCE so zero stale cache lines ever evict over uncached DMA ring! */
        mem_zero(cached, kHostPageSize);
        cpu_cache_clean_inv(cached, kHostPageSize);
        const uintptr_t nc_va = kpi_ml_io_map(pa, kHostPageSize);
        if (!nc_va) return nullptr;
        *out_pa = pa;
        return reinterpret_cast<void *>(nc_va);
    };
    auto prep_cached = [](IOBufferMemoryDescriptor *bmd, size_t min_bytes,
                          uint64_t *out_pa) noexcept -> void * {
        auto *md = reinterpret_cast<IOMemoryDescriptor *>(bmd);
        if (kpi_IOGeneralMemoryDescriptor_prepare(md, kIODirectionInOut) != kIOReturnSuccess) return nullptr;
        IOByteCount seg_len = 0;
        const uint64_t pa = kpi_IOGeneralMemoryDescriptor_getPhysicalSegment(md, 0u, &seg_len, 0u);
        if (!pa || seg_len < min_bytes) return nullptr;
        *out_pa = pa;
        return kpi_IOBufferMemoryDescriptor_getBytesNoCopy(bmd);
    };

    g_drv->rx_ring = static_cast<GemDesc64 *>(prep_uncached(g_drv->rx_ring_md, &g_drv->rx_ring_pa));
    g_drv->tx_ring = static_cast<GemDesc64 *>(prep_uncached(g_drv->tx_ring_md, &g_drv->tx_ring_pa));
    g_drv->dummy_desc = static_cast<GemDesc64 *>(prep_uncached(g_drv->dummy_md, &g_drv->dummy_pa));
    g_drv->tx_lin_va = static_cast<uint8_t *>(prep_cached(g_drv->tx_lin_md, kTxLinBytes, &g_drv->tx_lin_pa));
    if (!g_drv->rx_ring || !g_drv->tx_ring || !g_drv->dummy_desc || !g_drv->tx_lin_va) {
        return false;
    }

    /* Parked dummy descriptors for unused secondary GEM hardware queues */
    g_drv->dummy_desc[0].addr = kRxAddrUsed | kRxAddrWrap;
    g_drv->dummy_desc[0].ctrl = 0u;
    g_drv->dummy_desc[1].addr = 0u;
    g_drv->dummy_desc[1].ctrl = kTxCtrlUsed | kTxCtrlWrap;

    /* Initialize TX ring as all USED (owned by host) */
    for (uint32_t i = 0; i < kTxRingSize; ++i) {
        g_drv->tx_ring[i].addr = 0u;
        g_drv->tx_ring[i].addrh = 0u;
        g_drv->tx_ring[i].resvd = 0u;
        g_drv->tx_ring[i].ctrl = kTxCtrlUsed | ((i == kTxRingSize - 1u) ? kTxCtrlWrap : 0u);
        g_drv->tx_meta[i] = {nullptr, 0u, 0u, eth_tx::kTxLinNoSlot};
    }
    g_drv->tx_lin_pool = {};
    __asm__ volatile("dsb sy" ::: "memory");

    /* Pre-arm all 512 RX descriptors with fresh zero-copy XNU mbuf clusters */
    for (uint32_t i = 0; i < kRxRingSize; ++i) {
        uint64_t dma_pa = 0;
        mbuf_t m = alloc_rx_mbuf(&dma_pa);
        if (!m) {
            klog("[MALUM-ETH] failed to allocate RX mbuf #%u\n", i);
            return false;
        }
        g_drv->rx_mbufs[i] = m;
        arm_rx_desc(i, dma_pa);
    }
    g_drv->rx_tail = 0u;
    g_drv->tx_head = 0u;
    g_drv->tx_tail = 0u;
    return true;
}

/* Read and clear GEM TSR (including HRESP bit 8), recording per-reason hardware errors. */
uint32_t poll_tsr_locked() noexcept {
    const uint32_t tsr = g_drv->mmio.rd32(kRegTsr);
    if ((tsr & eth_tx::kTsrClearMask) != 0u) {
        g_drv->mmio.wr32(kRegTsr, tsr & eth_tx::kTsrClearMask);
        if ((tsr & eth_tx::kTsrErrorMask) != 0u) {
            eth_tx::record_tsr(g_drv->tx_counters, tsr);
            const uint64_t errs = g_drv->tx_counters.total_hw_errors();
            if (eth_tx::should_log_event(errs)) {
                klog("[MALUM-ETH] TX TSR error=0x%08x (und=%llu tfc=%llu hresp=%llu rle=%llu col=%llu)\n",
                     tsr, static_cast<unsigned long long>(g_drv->tx_counters.hw_tsr_und),
                     static_cast<unsigned long long>(g_drv->tx_counters.hw_tsr_tfc),
                     static_cast<unsigned long long>(g_drv->tx_counters.hw_tsr_hresp),
                     static_cast<unsigned long long>(g_drv->tx_counters.hw_tsr_rle),
                     static_cast<unsigned long long>(g_drv->tx_counters.hw_tsr_col));
            }
        }
    }
    return tsr;
}

/* TX doorbell (caller holds tx_lock). NCR always holds these bits while the port runs, so nothing has to be read
 * over PCIe. The GEM ignores a doorbell that arrives while it is stopping; restart_stalled_tx_locked() finds
 * that, and the interrupt for the empty queue wakes the worker to look. */
void ring_tx_doorbell_locked() noexcept {
    if (!g_drv->running && !g_drv->raw_on) return;
    g_drv->mmio.wr32(kRegNcr, kNcrMpe | kNcrRe | kNcrTe | kNcrTstart);
}

/* Reclaim hardware-completed TX descriptors (caller MUST hold tx_lock).
 * Completed mbufs are queued in free_batch so kpi_mbuf_freem() runs outside tx_lock. */
uint32_t reclaim_tx_locked(TxFreeBatch &free_batch) noexcept {
    uint32_t reclaimed = 0u;
    __asm__ volatile("dsb ld" ::: "memory");
    while (g_drv->tx_tail != g_drv->tx_head && free_batch.count < TxFreeBatch::kCap) {
        const uint32_t idx = g_drv->tx_tail;
        GemDesc64 &d0 = g_drv->tx_ring[idx];
        const uint32_t ctrl = d0.ctrl;
        if ((ctrl & kTxCtrlUsed) == 0u) break;

        if (eth_tx::record_desc_status(g_drv->tx_counters, ctrl)) {
            const uint64_t errs = g_drv->tx_counters.hw_desc_err;
            if (eth_tx::should_log_event(errs)) {
                klog("[MALUM-ETH] TX desc error ctrl=0x%08x idx=%u (desc_errs=%llu)\n", ctrl, idx,
                     static_cast<unsigned long long>(errs));
            }
        }

        TxSlotMeta meta = g_drv->tx_meta[idx];
        g_drv->tx_meta[idx] = {nullptr, 0u, 0u, eth_tx::kTxLinNoSlot};
        g_drv->tx_lin_pool.free(meta.tx_lin_slot);
        if (meta.tx_lin_slot == eth_tx::kTxRawSlot)
            g_drv->raw_used--;
        else
            g_drv->tx_bytes -= meta.byte_len;
        g_drv->tx_done++;
        const uint32_t n = meta.desc_count ? meta.desc_count : 1u;
        for (uint32_t k = 0; k < n; ++k) {
            const uint32_t di = (idx + k) & (kTxRingSize - 1u);
            g_drv->tx_ring[di].ctrl = kTxCtrlUsed | ((di == kTxRingSize - 1u) ? kTxCtrlWrap : 0u);
        }
        g_drv->tx_tail = (idx + n) & (kTxRingSize - 1u);
        g_drv->tx_counters.reclaim_frames++;
        g_drv->tx_counters.reclaim_descs += n;
        if (meta.mbuf) free_batch.items[free_batch.count++] = meta.mbuf;
        reclaimed++;
    }
    if (reclaimed > 0u) {
        __asm__ volatile("dsb st" ::: "memory");
        if (__atomic_load_n(&g_drv->tx_waiters, __ATOMIC_ACQUIRE) != 0u) {
            kpi_IOLockWakeup(g_drv->tx_lock, &g_drv->tx_wait, false);
        }
    }
    return reclaimed;
}

/* Called after a reclaim pass (caller holds tx_lock): restart a GEM that went idle with frames
 * still queued (eth_tx::tx_needs_restart). The cheap ring checks run first so the TSR read only
 * happens when the ring has not moved. Counted in EthTxRestarts. quiesce() stops the GEM for good and
 * leaves the frames in the ring: those are no stall. */
void restart_stalled_tx_locked(uint32_t reclaimed) noexcept {
    if (!g_drv->running && !g_drv->raw_on) return;
    if (g_drv->tx_tail == g_drv->tx_head || reclaimed != 0u) return;
    __asm__ volatile("dsb ld" ::: "memory");
    if ((g_drv->tx_ring[g_drv->tx_tail].ctrl & kTxCtrlUsed) != 0u) return;
    const uint32_t tsr = g_drv->mmio.rd32(kRegTsr);
    /* Look at the oldest descriptor again after the TSR read: the GEM may have finished it and
     * gone idle in between, and its used-bit write is visible once the TSR read has completed.
     * Without this second look a just-finished ring would be counted as a stall. */
    __asm__ volatile("dsb ld" ::: "memory");
    const uint32_t tail_ctrl = g_drv->tx_ring[g_drv->tx_tail].ctrl;
    if (!eth_tx::tx_needs_restart(tsr, g_drv->tx_head, g_drv->tx_tail, tail_ctrl, reclaimed)) return;
    ring_tx_doorbell_locked();
    const uint64_t n = ++g_drv->tx_counters.tx_restarts;
    if (eth_tx::should_log_event(n)) {
        klog("[MALUM-ETH] TX restart #%llu: GEM idle with %u descriptors queued (TSR=0x%08x)\n",
             static_cast<unsigned long long>(n), eth_tx::ring_used(g_drv->tx_head, g_drv->tx_tail), tsr);
    }
}

/* Stops the transmitter and empties its ring (caller holds tx_lock). Clearing TE takes the GEM back to the
 * first descriptor, so the ring must start there again too: with head and tail left where they were, the GEM
 * waits at descriptor 0 for a frame that the driver queues somewhere else. */
void stop_tx_locked() noexcept {
    g_drv->mmio.wr32(kRegNcr, g_drv->mmio.rd32(kRegNcr) | kNcrThalt); /* finish the frame on the wire */
    (void)platform::wait_us_until(
        2000u, 10u, []() noexcept { return (g_drv->mmio.rd32(kRegTsr) & eth_tx::kTsrTgo) == 0u; });
    g_drv->mmio.wr32(kRegNcr, kNcrMpe);
    (void)g_drv->mmio.rd32(kRegNcr); /* TE is off once this returns: no more reads of the ring */

    TxFreeBatch free_batch{};
    for (uint32_t i = 0; i < kTxRingSize; ++i) {
        TxSlotMeta &meta = g_drv->tx_meta[i];
        g_drv->tx_lin_pool.free(meta.tx_lin_slot);
        if (meta.tx_lin_slot == eth_tx::kTxRawSlot) g_drv->raw_used--;
        if (meta.mbuf) free_batch.items[free_batch.count++] = meta.mbuf;
        if (free_batch.count == TxFreeBatch::kCap) free_batch.flush();
        meta = {nullptr, 0u, 0u, eth_tx::kTxLinNoSlot};
        g_drv->tx_ring[i].ctrl = kTxCtrlUsed | ((i == kTxRingSize - 1u) ? kTxCtrlWrap : 0u);
    }
    free_batch.flush();
    g_drv->tx_head = 0u;
    g_drv->tx_tail = 0u;
    g_drv->tx_bytes = 0u;
    g_drv->tx_done = g_drv->tx_queued;
    const uint64_t tx_dma = to_rp1_dma(g_drv->tx_ring_pa);
    g_drv->mmio.wr32(kRegTbqp, static_cast<uint32_t>(tx_dma & 0xFFFFFFFFULL));
    g_drv->mmio.wr32(kRegTbqph, static_cast<uint32_t>(tx_dma >> 32));
}

/* en0 up or down. The network disk keeps the port running without en0. */
void set_running(bool up) noexcept {
    platform::ScopedIoLock guard(g_drv->tx_lock);
    if (g_drv->stopped) return;
    g_drv->running = up;
    if (up)
        g_drv->mmio.wr32(kRegNcr, kNcrMpe | kNcrRe | kNcrTe);
    else if (!g_drv->raw_on)
        stop_tx_locked();
}

/* Drain up to kNapiBatchMax ready RX frames in ONE batched ifnet_input_extended() call!
 * causes: what the interrupt has reported since the last call. */
uint32_t poll_rx_batch(uint32_t causes) noexcept {
    if (!(g_drv->running || g_drv->raw_on) || !g_drv->ifp) return 0u;

    mbuf_t head = nullptr;
    mbuf_t tail = nullptr;
    ifnet_stat_increment_param stats{};
    uint32_t processed = 0u;

    __asm__ volatile("dsb ld" ::: "memory");
    while (processed < kNapiBatchMax) {
        const uint32_t idx = g_drv->rx_tail;
        GemDesc64 &d = g_drv->rx_ring[idx];
        const uint32_t addr = d.addr;
        if ((addr & kRxAddrUsed) == 0u) break;
        __asm__ volatile("dsb ld" ::: "memory");
        const uint32_t ctrl = d.ctrl;
        mbuf_t m = g_drv->rx_mbufs[idx];
        g_drv->rx_tail = (idx + 1u) & (kRxRingSize - 1u);
        processed++;

        const bool valid_frame = ((ctrl & (kRxCtrlSof | kRxCtrlEof)) == (kRxCtrlSof | kRxCtrlEof));
        const uint32_t flen = ctrl & 0x1FFFu;

        uint64_t new_pa = 0;
        const bool good = valid_frame && flen >= 14u && flen <= (kRxBufSize - kRxBufOffset);
        /* Disk frames are copied out and their buffer goes straight back into the ring: this path
         * must work when there is no memory for a new mbuf. */
        bool taken = false;
        if (g_drv->raw_on) {
            if (good) {
                auto *raw = static_cast<uint8_t *>(kpi_mbuf_data(m));
                cpu_cache_clean_inv(raw, flen + kRxBufOffset);
                taken = netdisk::receive(raw + kRxBufOffset, flen);
            }
            taken = taken || !g_drv->running;
        }
        mbuf_t repl = good && !taken ? alloc_rx_mbuf(&new_pa) : nullptr;
        if (!repl) {
            if (taken) {
                /* not for macOS */
            } else if (valid_frame) {
                g_drv->rx_drops++;
                stats.dropped++;
            } else {
                stats.errors_in++;
            }
            void *old_data = kpi_mbuf_data(m);
            cpu_cache_clean_inv(old_data, kRxBufSize);
            arm_rx_desc(idx, to_rp1_dma(kpi_mbuf_data_to_physical(old_data)));
            continue;
        }

        /* Swap in replacement mbuf immediately so GEM DMA ring stays 100% full */
        g_drv->rx_mbufs[idx] = repl;
        arm_rx_desc(idx, new_pa);

        /* Prepare completed mbuf: invalidate cache, skip 2-byte RBOF alignment pad.
         * XNU ether_demux() expects mbuf_pkthdr_header(m) -> 14-byte Ethernet header,
         * and mbuf_data(m) / mbuf_len(m) / mbuf_pkthdr_len(m) -> L3 payload AFTER header! */
        auto *raw = static_cast<uint8_t *>(kpi_mbuf_data(m));
        cpu_cache_clean_inv(raw, flen + kRxBufOffset);
        uint8_t *eth_hdr = raw + kRxBufOffset;
        kpi_mbuf_pkthdr_setheader(m, eth_hdr);
        kpi_mbuf_setdata(m, eth_hdr + 14u, flen - 14u);
        kpi_mbuf_pkthdr_setlen(m, flen - 14u);
        kpi_mbuf_pkthdr_setrcvif(m, g_drv->ifp);
        kpi_mbuf_setnextpkt(m, nullptr);

        /* Hardware RX checksum verification offload (GEM_NCFGR.RXCOEN=1) */
        const uint32_t csum_type = (ctrl >> 22) & 0x3u;
        if (csum_type == 2u || csum_type == 3u) {
            kpi_mbuf_set_csum_performed(
                m, kMbufCsumDidIp | kMbufCsumIpGood | kMbufCsumDidData | kMbufCsumPseudoHdr, 0xFFFFu);
        } else if (csum_type == 1u) {
            kpi_mbuf_set_csum_performed(m, kMbufCsumDidIp | kMbufCsumIpGood, 0u);
        }

        kpi_bpf_tap_in(g_drv->ifp, kDltEn10mb, m, eth_hdr, 14u);

        if (!head) {
            head = tail = m;
        } else {
            kpi_mbuf_setnextpkt(tail, m);
            tail = m;
        }
        stats.packets_in++;
        stats.bytes_in += flen;
        g_drv->rx_packets++;
    }

    /* Clear RSR AFTER refilling descriptors so BNA/RXOVR resumes immediately */
    const bool look = !g_drv->irq_on || (causes & kIntRxError);
    const uint32_t rsr = look ? g_drv->mmio.rd32(kRegRsr) : 0u;
    if ((rsr & 0x0Fu) != 0u) {
        g_drv->mmio.wr32(kRegRsr, rsr & 0x0Fu);
        if ((rsr & 0x08u) != 0u) {
            klog("[MALUM-ETH] RX HRESP error! RSR=0x%08x RBQP=0x%08x tail=%u\n", rsr,
                 g_drv->mmio.rd32(kRegRbqp), g_drv->rx_tail);
        }
    }

    if (head) {
        kpi_ifnet_input_extended(g_drv->ifp, head, tail, &stats);
    }
    return processed;
}

/* =========================================================================
 * BSD ifnet Callbacks (output, ioctl)
 * ========================================================================= */
/* Room for a frame of `size` bytes in `need` descriptors (caller holds tx_lock, which is released while waiting).
 * When the queue is full the sender sleeps: spinning would burn a core, and a dropped frame costs TCP far more
 * than half a millisecond. */
eth_tx::SubmitBlock reserve_locked(uint32_t need, bool linear, uint32_t size, TxFreeBatch &batch) noexcept {
    const auto check = [&]() noexcept {
        const auto block =
            eth_tx::check_submit(g_drv->tx_head, g_drv->tx_tail, need, linear, g_drv->tx_lin_pool);
        if (block != eth_tx::SubmitBlock::Ready) return block;
        return eth_tx::queue_long(g_drv->tx_bytes, size, eth_tx::queue_limit(g_drv->speed_mbps))
                   ? eth_tx::SubmitBlock::QueueLong
                   : block;
    };
    auto block = check();
    if (block == eth_tx::SubmitBlock::Ready &&
        eth_tx::ring_used(g_drv->tx_head, g_drv->tx_tail) < eth_tx::kTxLazyReclaim)
        return block;
    reclaim_tx_locked(batch);
    block = check();
    for (uint32_t i = 0; i < eth_tx::kTxWaitRounds; ++i) {
        if (block == eth_tx::SubmitBlock::Ready || block == eth_tx::SubmitBlock::ZeroSegs) return block;
        ring_tx_doorbell_locked();
        g_drv->tx_counters.submit_waits++;
        if (batch.count) {
            kpi_IOLockUnlock(g_drv->tx_lock);
            batch.flush();
            kpi_IOLockLock(g_drv->tx_lock);
        }
        uint64_t at = 0u, delta = 0u;
        kpi_clock_get_uptime(&at);
        kpi_nanoseconds_to_absolutetime(eth_tx::kTxWaitUs * 1000ULL, &delta);
        __atomic_fetch_add(&g_drv->tx_waiters, 1u, __ATOMIC_RELAXED);
        (void)kpi_IOLockSleepDeadline(g_drv->tx_lock, &g_drv->tx_wait, at + delta, kThreadUnint);
        __atomic_fetch_sub(&g_drv->tx_waiters, 1u, __ATOMIC_RELEASE);
        if (!g_drv->running) return eth_tx::SubmitBlock::Down;
        reclaim_tx_locked(batch);
        block = check();
        if (block == eth_tx::SubmitBlock::Ready) g_drv->tx_counters.submit_wait_ok++;
    }
    return block;
}

/* Gives up on a frame that found no room. Releases tx_lock, and frees m unless it is null. */
errno_t drop_blocked(ifnet_t ifp, mbuf_t m, eth_tx::SubmitBlock block, uint32_t need,
                     TxFreeBatch &batch) noexcept {
    auto &count = g_drv->tx_counters;
    const bool down = block == eth_tx::SubmitBlock::Down;
    if (down) {
        count.drop_not_running++;
    } else {
        if (block == eth_tx::SubmitBlock::ZeroSegs)
            count.drop_zero_segs++;
        else if (block == eth_tx::SubmitBlock::LinBusy)
            count.drop_lin_busy++;
        else
            count.drop_ring_full++;
        g_drv->tx_drops++;
    }
    const uint64_t drops = count.total_drops();
    const uint32_t used = eth_tx::ring_used(g_drv->tx_head, g_drv->tx_tail), bytes = g_drv->tx_bytes;
    kpi_IOLockUnlock(g_drv->tx_lock);
    batch.flush();
    if (m) kpi_mbuf_freem(m);
    if (down) return 0;
    if (eth_tx::should_log_event(drops))
        klog("[MALUM-ETH] TX drop: reason=%u need=%u used=%u bytes=%u total_drops=%llu\n",
             static_cast<unsigned>(block), need, used, bytes, static_cast<unsigned long long>(drops));
    kpi_ifnet_stat_increment_out(ifp, 0u, 0u, 1u);
    return 55; /* ENOBUFS */
}

/* Hands descriptors to the GEM: the first one last, so that it never sees half a frame. */
void write_descriptors_locked(uint32_t head, const uint64_t *pa, const uint32_t *len, uint32_t n) noexcept {
    for (uint32_t s = n; s-- > 0u;) {
        const uint32_t di = (head + s) & (kTxRingSize - 1u);
        GemDesc64 &d = g_drv->tx_ring[di];
        d.addr = static_cast<uint32_t>(pa[s]);
        d.addrh = static_cast<uint32_t>(pa[s] >> 32);
        d.resvd = 0u;
        if (s == 0u) __asm__ volatile("dsb st" ::: "memory");
        d.ctrl = (len[s] & 0x3FFFu) | (s == n - 1u ? kTxCtrlLast : 0u) |
                 (di == kTxRingSize - 1u ? kTxCtrlWrap : 0u);
    }
}

struct MbufCursor {
    mbuf_t m;
    size_t off;

    void skip(size_t n) noexcept {
        while (m && n >= kpi_mbuf_len(m) - off) {
            n -= kpi_mbuf_len(m) - off;
            m = kpi_mbuf_next(m);
            off = 0u;
        }
        off += n;
    }
    /* The next piece of at most `max` bytes that lies in one page. Zero at the end of the chain. */
    uint32_t next(uint32_t max, uint8_t *&at) noexcept {
        skip(0u); /* over empty buffers */
        if (!m) return 0u;
        at = static_cast<uint8_t *>(kpi_mbuf_data(m)) + off;
        size_t n = kpi_mbuf_len(m) - off;
        const size_t page = kHostPageSize - (reinterpret_cast<uintptr_t>(at) & (kHostPageSize - 1u));
        if (n > page) n = page;
        if (n > max) n = max;
        off += n;
        return static_cast<uint32_t>(n);
    }
};

/* A frame of up to 64 KiB that macOS wants cut into TCP segments. The payload is sent from where it lies; the
 * frame's buffer belongs to its last segment, because the ring completes in order. */
errno_t output_large(ifnet_t ifp, mbuf_t m, uint32_t total, bool v6, uint32_t mss) noexcept {
    uint8_t header[eth_gso::kMaxHeader];
    const uint32_t have = total < sizeof(header) ? total : static_cast<uint32_t>(sizeof(header));
    eth_gso::Plan plan{};
    if (kpi_mbuf_copydata(m, 0u, have, header) != 0 ||
        !eth_gso::make_plan(header, have, total, v6, mss, g_drv->mtu, plan)) {
        kpi_IOLockLock(g_drv->tx_lock);
        const uint64_t n = ++g_drv->tx_counters.gso_refused;
        kpi_IOLockUnlock(g_drv->tx_lock);
        if (eth_tx::should_log_event(n))
            klog("[MALUM-ETH] cannot segment a frame of %u bytes, mss=%u (count=%llu)\n", total, mss,
                 static_cast<unsigned long long>(n));
        kpi_mbuf_freem(m);
        kpi_ifnet_stat_increment_out(ifp, 0u, 0u, 1u);
        return 22; /* EINVAL */
    }
    kpi_bpf_tap_out(ifp, kDltEn10mb, m, nullptr, 0u);
    for (mbuf_t cur = m; cur; cur = kpi_mbuf_next(cur))
        if (const size_t n = kpi_mbuf_len(cur)) cpu_cache_clean(kpi_mbuf_data(cur), n);

    auto *slots =
        static_cast<uint8_t *>(kpi_IOBufferMemoryDescriptor_getBytesNoCopy(g_drv->gso_headers.desc));
    MbufCursor cursor{m, 0u};
    cursor.skip(plan.header);
    TxFreeBatch batch{};
    uint64_t mine = 0u; /* tx_queued after this frame's newest segment */
    uint32_t newest = 0u;
    kpi_IOLockLock(g_drv->tx_lock);
    for (uint32_t i = 0; i < plan.segments; ++i) {
        const uint32_t size = eth_gso::segment_size(plan, i), bytes = plan.header + size;
        uint64_t pa[kTxMaxSegs];
        uint32_t len[kTxMaxSegs];
        uint32_t n = 1u, left = size;
        bool linear = false;
        while (left && !linear) {
            uint8_t *at = nullptr;
            const uint32_t piece = cursor.next(left, at);
            const uint64_t phys = piece && n < kTxMaxSegs ? kpi_mbuf_data_to_physical(at) : 0u;
            linear = phys == 0u;
            if (linear) {
                cursor.off -= piece;
                break;
            }
            pa[n] = to_rp1_dma(phys);
            len[n++] = piece;
            left -= piece;
        }
        if (linear) { /* too many small pieces: copy this segment */
            cursor.skip(left);
            n = 1u;
        }

        const auto block =
            g_drv->running ? reserve_locked(n, linear, bytes, batch) : eth_tx::SubmitBlock::Down;
        if (block != eth_tx::SubmitBlock::Ready) {
            /* Segments already queued still use the buffer: leave it to the newest one, if that is not done. */
            if (i && g_drv->tx_done < mine) {
                ring_tx_doorbell_locked();
                g_drv->tx_meta[newest].mbuf = m;
                m = nullptr;
            }
            return drop_blocked(ifp, m, block, n, batch);
        }

        const uint32_t head = g_drv->tx_head;
        uint8_t slot = eth_tx::kTxLinNoSlot;
        uint8_t *out = slots + head * eth_gso::kMaxHeader;
        pa[0] = to_rp1_dma(g_drv->gso_headers.phys + head * eth_gso::kMaxHeader);
        len[0] = plan.header;
        if (linear) {
            slot = g_drv->tx_lin_pool.alloc();
            const uint32_t at = static_cast<uint32_t>(slot) * eth_tx::kTxLinSlotSize;
            out = g_drv->tx_lin_va + at;
            pa[0] = to_rp1_dma(g_drv->tx_lin_pa + at);
            len[0] = bytes;
            kpi_mbuf_copydata(m, plan.header + i * plan.mss, size, out + plan.header);
            g_drv->tx_counters.submit_linear++;
        }
        eth_gso::write_header(plan, header, i, out);
        cpu_cache_clean(out, len[0]);
        write_descriptors_locked(head, pa, len, n);
        g_drv->tx_meta[head] = {i + 1u == plan.segments ? m : nullptr, static_cast<uint16_t>(n),
                                static_cast<uint16_t>(bytes), slot};
        g_drv->tx_head = (head + n) & (kTxRingSize - 1u);
        g_drv->tx_bytes += bytes;
        mine = ++g_drv->tx_queued;
        newest = head;
        if (i % 16u == 0u || i + 1u == plan.segments) {
            __asm__ volatile("dsb st" ::: "memory");
            ring_tx_doorbell_locked();
        }
    }
    g_drv->tx_packets += plan.segments;
    g_drv->tx_counters.submit_ok += plan.segments;
    g_drv->tx_counters.gso_frames++;
    g_drv->tx_counters.gso_segments += plan.segments;
    eth_tx::record_high_water(g_drv->tx_counters, eth_tx::ring_used(g_drv->tx_head, g_drv->tx_tail),
                              g_drv->tx_lin_pool.in_use());
    g_drv->last_activity_us = now_usec();
    kpi_IOLockUnlock(g_drv->tx_lock);
    batch.flush();
    kpi_ifnet_stat_increment_out(ifp, plan.segments, plan.payload + plan.segments * plan.header, 0u);
    return 0;
}

errno_t macb_output(ifnet_t ifp, mbuf_t m) noexcept {
    if (!m) return 0;
    if (!g_drv) {
        kpi_mbuf_freem(m);
        return 0;
    }
    if (!g_drv->running) {
        kpi_IOLockLock(g_drv->tx_lock);
        g_drv->tx_counters.drop_not_running++;
        kpi_IOLockUnlock(g_drv->tx_lock);
        kpi_mbuf_freem(m);
        return 0;
    }

    const size_t total_len = kpi_mbuf_pkthdr_len(m);
    uint32_t tso = 0u, mss = 0u;
    if (g_drv->gso_headers.desc && total_len > eth_tx::kTxMinFrameLen &&
        kpi_mbuf_get_tso_requested(m, &tso, &mss) == 0 && (tso & (kMbufTso4 | kMbufTso6)))
        return output_large(ifp, m, static_cast<uint32_t>(total_len), (tso & kMbufTso6) != 0u, mss);
    if (total_len < eth_tx::kTxMinFrameLen || total_len > eth_tx::kTxMaxFrameLen) {
        kpi_IOLockLock(g_drv->tx_lock);
        g_drv->tx_counters.drop_bad_len++;
        g_drv->tx_drops++;
        const uint64_t n = g_drv->tx_counters.drop_bad_len;
        kpi_IOLockUnlock(g_drv->tx_lock);
        if (eth_tx::should_log_event(n)) {
            klog("[MALUM-ETH] TX drop reason=bad_len len=%zu (count=%llu)\n", total_len,
                 static_cast<unsigned long long>(n));
        }
        kpi_mbuf_freem(m);
        kpi_ifnet_stat_increment_out(ifp, 0u, 0u, 1u);
        return 0;
    }

    kpi_bpf_tap_out(ifp, kDltEn10mb, m, nullptr, 0u);

    /* Collect zero-copy physical segments (split at 16 KiB host page boundaries) and clean
     * caches BEFORE taking tx_lock so the critical section stays minimal under line-rate load. */
    uint64_t seg_pa[kTxMaxSegs];
    uint32_t seg_len[kTxMaxSegs];
    uint32_t nsegs = 0u;
    bool need_linear = false;
    eth_tx::LinearReason lin_reason = eth_tx::LinearReason::None;

    for (mbuf_t cur = m; cur != nullptr; cur = kpi_mbuf_next(cur)) {
        const size_t sl = kpi_mbuf_len(cur);
        if (sl == 0u) continue;
        void *sd = kpi_mbuf_data(cur);
        if (!sd) {
            need_linear = true;
            lin_reason = eth_tx::LinearReason::BadPa;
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
            lin_reason =
                crossed_page ? eth_tx::LinearReason::PageCrossOverflow : eth_tx::LinearReason::TooManySegs;
            break;
        }
        for (uint32_t c = 0u; c < chunk_n; ++c) {
            auto *chunk_ptr = reinterpret_cast<void *>(chunk_vas[c]);
            const uint64_t pa = kpi_mbuf_data_to_physical(chunk_ptr);
            if (!pa) {
                need_linear = true;
                lin_reason = eth_tx::LinearReason::BadPa;
                break;
            }
            cpu_cache_clean(chunk_ptr, chunk_lens[c]);
            seg_pa[nsegs] = to_rp1_dma(pa);
            seg_len[nsegs] = chunk_lens[c];
            nsegs++;
        }
        if (need_linear) break;
    }

    const uint32_t need_descs = need_linear ? 1u : nsegs;
    TxFreeBatch free_batch{};

    kpi_IOLockLock(g_drv->tx_lock);
    if (!g_drv->running) { /* en0 went down since the check above */
        g_drv->tx_counters.drop_not_running++;
        kpi_IOLockUnlock(g_drv->tx_lock);
        kpi_mbuf_freem(m);
        return 0;
    }

    const eth_tx::SubmitBlock blk =
        reserve_locked(need_descs, need_linear, static_cast<uint32_t>(total_len), free_batch);
    if (blk != eth_tx::SubmitBlock::Ready) return drop_blocked(ifp, m, blk, need_descs, free_batch);

    const uint32_t head0 = g_drv->tx_head;
    if (need_linear) {
        const uint8_t slot = g_drv->tx_lin_pool.alloc();
        const uint32_t slot_off = static_cast<uint32_t>(slot) * eth_tx::kTxLinSlotSize;
        uint8_t *dst = g_drv->tx_lin_va + slot_off;
        kpi_mbuf_copydata(m, 0u, total_len, dst);
        cpu_cache_clean(dst, total_len);
        const uint64_t dma = to_rp1_dma(g_drv->tx_lin_pa + slot_off);
        GemDesc64 &d = g_drv->tx_ring[head0];
        d.addr = static_cast<uint32_t>(dma & 0xFFFFFFFFULL);
        d.addrh = static_cast<uint32_t>(dma >> 32);
        d.resvd = 0u;
        __asm__ volatile("dsb st" ::: "memory");
        d.ctrl = (static_cast<uint32_t>(total_len) & 0x3FFFu) | kTxCtrlLast |
                 ((head0 == kTxRingSize - 1u) ? kTxCtrlWrap : 0u);
        __asm__ volatile("dsb st" ::: "memory");
        g_drv->tx_meta[head0] = {m, 1u, static_cast<uint16_t>(total_len), slot};
        g_drv->tx_head = (head0 + 1u) & (kTxRingSize - 1u);
        g_drv->tx_counters.submit_linear++;
        if (lin_reason == eth_tx::LinearReason::TooManySegs)
            g_drv->tx_counters.linear_too_many_segs++;
        else if (lin_reason == eth_tx::LinearReason::BadPa)
            g_drv->tx_counters.linear_bad_pa++;
        else if (lin_reason == eth_tx::LinearReason::PageCrossOverflow)
            g_drv->tx_counters.linear_page_cross++;
    } else {
        /* Zero-copy scatter-gather on uncached TX ring: tail descriptors first, head LAST */
        for (uint32_t s = nsegs; s-- > 0u;) {
            const uint32_t di = (head0 + s) & (kTxRingSize - 1u);
            GemDesc64 &d = g_drv->tx_ring[di];
            d.addr = static_cast<uint32_t>(seg_pa[s] & 0xFFFFFFFFULL);
            d.addrh = static_cast<uint32_t>(seg_pa[s] >> 32);
            d.resvd = 0u;
            if (s == 0u) __asm__ volatile("dsb st" ::: "memory");
            uint32_t ctrl = (seg_len[s] & 0x3FFFu);
            if (s == nsegs - 1u) ctrl |= kTxCtrlLast;
            if (di == kTxRingSize - 1u) ctrl |= kTxCtrlWrap;
            d.ctrl = ctrl; /* bit 31 TX_USED = 0 -> hardware owns descriptor */
        }
        __asm__ volatile("dsb st" ::: "memory");
        g_drv->tx_meta[head0] = {m, static_cast<uint16_t>(nsegs), static_cast<uint16_t>(total_len),
                                 eth_tx::kTxLinNoSlot};
        g_drv->tx_head = (head0 + nsegs) & (kTxRingSize - 1u);
    }

    eth_tx::record_high_water(g_drv->tx_counters, eth_tx::ring_used(g_drv->tx_head, g_drv->tx_tail),
                              g_drv->tx_lin_pool.in_use());

    /* Ring GEM hardware TX doorbell immediately (sub-2 us TX latency!) */
    ring_tx_doorbell_locked();
    g_drv->tx_queued++;
    g_drv->tx_bytes += static_cast<uint32_t>(total_len);
    g_drv->tx_packets++;
    g_drv->tx_counters.submit_ok++;
    g_drv->last_activity_us = now_usec();

    kpi_IOLockUnlock(g_drv->tx_lock);
    free_batch.flush();
    kpi_ifnet_stat_increment_out(ifp, 1u, total_len, 0u);
    return 0;
}

errno_t macb_ioctl(ifnet_t ifp, unsigned long cmd, void *data) noexcept {
    if (!g_drv) return 19; /* ENODEV */
    switch (cmd) {
    case kSiocSifFlags: {
        const uint16_t fl = kpi_ifnet_flags(ifp);
        const bool want_up = ((fl & kIffUp) != 0u);
        const bool want_promisc = ((fl & kIffPromisc) != 0u);
        if (want_promisc != g_drv->promisc) {
            g_drv->promisc = want_promisc;
            apply_mac_link_config(g_drv->speed_mbps, g_drv->full_duplex, g_drv->promisc);
        }
        if (want_up && !g_drv->running) {
            set_running(true);
            kpi_ifnet_set_flags(ifp, kIffRunning, kIffRunning);
        } else if (!want_up && g_drv->running) {
            set_running(false);
            kpi_ifnet_set_flags(ifp, 0u, kIffRunning);
        }
        return 0;
    }
    case kSiocAddMulti:
    case kSiocDelMulti:
        /* Hash filter accepts all multicast (HRB/HRT = 0xFFFFFFFF); upper stack filters cleanly */
        return 0;
    case kSiocSifMtu: {
        if (!data) return 22;
        const auto *req = static_cast<const IfReqMtu *>(data);
        if (req->ifr_mtu < 68 || req->ifr_mtu > 1500) return 22; /* EINVAL */
        g_drv->mtu = static_cast<uint32_t>(req->ifr_mtu);
        kpi_ifnet_set_mtu(ifp, g_drv->mtu);
        return 0;
    }
    case kSiocSifLladdr: {
        if (!data) return 22;
        if (g_drv->raw_on) return 16; /* EBUSY: the disk server knows this address */
        const auto *req = static_cast<const IfReqLladdr *>(data);
        mem_copy(g_drv->mac, req->sa_data, 6u);
        write_mac_hw(g_drv->mac);
        kpi_ifnet_set_lladdr(ifp, g_drv->mac, 6u);
        return 0;
    }
    case kSiocSifMedia:
        return 0;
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
            if (g_drv->speed_mbps == 1000u)
                active |= kIfm1000T;
            else if (g_drv->speed_mbps == 100u)
                active |= kIfm100Tx;
            else
                active |= kIfm10T;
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

/* =========================================================================
 * Interrupt and worker
 * ========================================================================= */

/* Masks the GEM and wakes the worker, which enables the interrupts again when both rings are empty. Causes that
 * arrive while masked stay in ISR and raise the interrupt then. */
void eth_interrupt(OSObject *, void *, IOService *, int) noexcept {
    g_drv->mmio.wr32(kRegIdr, 0xFFFFFFFFu);
    const uint32_t status = g_drv->mmio.rd32(kRegIsr);
    if (!g_drv->isr_read_clears) g_drv->mmio.wr32(kRegIsr, status);
    if (!status) __atomic_fetch_add(&g_drv->irq_empty, 1u, __ATOMIC_RELAXED);
    __atomic_fetch_or(&g_drv->irq_status, status, __ATOMIC_RELAXED);
    rp1::msi::acknowledge(kMsiLine);
    __atomic_fetch_add(&g_drv->irq_hits, 1u, __ATOMIC_RELEASE);
    (void)kpi_thread_wakeup_prim(&g_drv->irq_hits, true, kThreadAwakened);
}

/* Registers the interrupt and proves it with the one that ends an MDIO transfer. After a failed try the line
 * stays routed, but the GEM is masked. RP1 may still wait for the answer to a message that nobody got, and
 * sends no other until then. */
bool start_interrupt() noexcept {
    IORegistryEntry *entry = kpi_IOBSDRegistryEntryForDeviceTree(const_cast<char *>("/arm-io/rp1-msi"));
    if (!entry) return false;
    auto *nub = reinterpret_cast<IOService *>(const_cast<OSObject *>(
        kpi_OSMetaClassBase_metaCast(reinterpret_cast<const OSObject *>(entry), "IOService")));
    constexpr int kIndex = static_cast<int>(kMsiLine);
    if (nub && rp1::msi::prepare(g_drv->rp1_bar1_pa) &&
        kpi_IOService_registerInterrupt(nub, kIndex, reinterpret_cast<OSObject *>(nub), eth_interrupt,
                                        nullptr) == kIOReturnSuccess) {
        const bool enabled = kpi_IOService_enableInterrupt(nub, kIndex) == kIOReturnSuccess;
        if (enabled && g_drv->irq_routed)
            rp1::msi::acknowledge(kMsiLine);
        else if (enabled)
            g_drv->irq_routed = rp1::msi::route(kMsiLine, kMsiLine, rp1::msi::Trigger::level);
        if (enabled && g_drv->irq_routed) {
            (void)g_drv->mmio.rd32(kRegIsr);
            if (!g_drv->isr_read_clears) g_drv->mmio.wr32(kRegIsr, 0xFFFFFFFFu);
            g_drv->mmio.wr32(kRegIer, kIntMdioDone);
            (void)mdio_read(g_drv->phy_addr, 1u);
            for (uint32_t ms = 0; ms < 20u; ++ms) {
                if (__atomic_load_n(&g_drv->irq_hits, __ATOMIC_ACQUIRE))
                    return true; /* keeps the reference */
                kpi_IOSleep(1u);
            }
            g_drv->mmio.wr32(kRegIdr, 0xFFFFFFFFu);
        }
        (void)kpi_IOService_disableInterrupt(nub, kIndex);
        (void)kpi_IOService_unregisterInterrupt(nub, kIndex);
    }
    kpi_OSObject_release(reinterpret_cast<const OSObject *>(entry));
    return false;
}

/* Sleeps until the GEM has something, or the time is up. True if the time was up. */
bool wait_for_interrupt(uint64_t us) noexcept {
    uint64_t at = 0u, delta = 0u;
    kpi_clock_get_uptime(&at);
    kpi_nanoseconds_to_absolutetime(us * 1000ULL, &delta);
    if (kpi_assert_wait_deadline(&g_drv->irq_hits, kThreadUnint, at + delta) != kThreadWaiting) return false;
    g_drv->mmio.wr32(kRegIer, kIntWanted);
    __asm__ volatile("dsb sy" ::: "memory");
    /* A frame that came after the last look and before the enable: the interrupt should find it too. And an
     * interrupt from the round before whose handler ran late, after the last look: it has cleared the cause
     * and its wakeup found nobody asleep. */
    if (((g_drv->running || g_drv->raw_on) && (g_drv->rx_ring[g_drv->rx_tail].addr & kRxAddrUsed)) ||
        __atomic_load_n(&g_drv->irq_status, __ATOMIC_ACQUIRE))
        (void)kpi_thread_wakeup_prim(&g_drv->irq_hits, true, kThreadAwakened);
    const bool timed_out = kpi_thread_block(nullptr) == kThreadTimedOut;
    g_drv->mmio.wr32(kRegIdr, 0xFFFFFFFFu);
    g_drv->wakeups++;
    return timed_out;
}

/* Follows the receive rate, measured over at least 10 ms. */
void follow_rate(uint32_t received, uint64_t now) noexcept {
    g_drv->rate_packets += received;
    const uint64_t took = now - g_drv->rate_start_us;
    if (took < 10000u) return;
    const uint32_t want = eth_tx::moderation(static_cast<uint32_t>(g_drv->rate_packets * 1000000ULL / took));
    g_drv->rate_packets = 0u;
    g_drv->rate_start_us = now;
    if (want == g_drv->irq_moderation) return;
    g_drv->irq_moderation = want;
    g_drv->mmio.wr32(kRegIntmod, want);
}

/* For scripts: ioreg -r -n ethernet. It allocates memory, so not with a disk behind this port. */
void publish_counters(uint64_t now) noexcept {
    const uint64_t packets = g_drv->rx_packets + g_drv->tx_packets;
    if (g_drv->raw_on || now - g_drv->published_us < 2000000u || packets == g_drv->published_packets) return;
    g_drv->published_us = now;
    g_drv->published_packets = packets;
    g_drv->rx_no_buffer += g_drv->mmio.rd32(kRegRxResource);
    g_drv->rx_overruns += g_drv->mmio.rd32(kRegRxOverrun);
    const auto &tx = g_drv->tx_counters;
    const struct {
        const char *key;
        uint64_t value;
    } all[] = {
        {"MalumEthInterruptDriven", g_drv->irq_on},    {"MalumEthInterrupts", g_drv->irq_hits},
        {"MalumEthInterruptsEmpty", g_drv->irq_empty}, {"MalumEthInterruptsLate", g_drv->irq_late},
        {"MalumEthModeration", g_drv->irq_moderation}, {"MalumEthWakeups", g_drv->wakeups},
        {"MalumEthRxPackets", g_drv->rx_packets},      {"MalumEthRxDrops", g_drv->rx_drops},
        {"MalumEthRxNoBuffer", g_drv->rx_no_buffer},   {"MalumEthRxOverruns", g_drv->rx_overruns},
        {"MalumEthTxPackets", g_drv->tx_packets},      {"MalumEthTxDrops", tx.total_drops()},
        {"MalumEthTxErrors", tx.total_hw_errors()},    {"MalumEthTxRestarts", tx.tx_restarts},
        {"MalumEthTxWaits", tx.submit_waits},          {"MalumEthTxLargeFrames", tx.gso_frames},
        {"MalumEthTxLargeSegments", tx.gso_segments},
    };
    for (const auto &c : all)
        publish_ethernet_counter(c.key, c.value);
}

/* Without the interrupt: stay awake for 10 ms after a packet, then look every millisecond. */
void poll_pause(uint64_t now) noexcept {
    const uint64_t idle_us = now - g_drv->last_activity_us;
    if (idle_us < 500ULL) {
        __asm__ volatile("yield");
    } else if (idle_us < 10000ULL) {
        udelay(5u);
    } else if (g_drv->raw_on) {
        /* As below, but a disk request ends the sleep. A wakeup that comes just before the
         * wait costs 1 ms. */
        uint64_t at = 0u, delta = 0u;
        kpi_clock_get_uptime(&at);
        kpi_nanoseconds_to_absolutetime(1000000ULL, &delta);
        __atomic_store_n(&g_drv->worker_asleep, true, __ATOMIC_SEQ_CST);
        if (kpi_assert_wait_deadline(&g_drv->worker_asleep, kThreadUnint, at + delta) == kThreadWaiting)
            (void)kpi_thread_block(nullptr);
        __atomic_store_n(&g_drv->worker_asleep, false, __ATOMIC_SEQ_CST);
    } else {
        kpi_IOSleep(1u);
    }
}

void eth_worker_thread(void *) {
    // Same starvation as the Wi-Fi worker under a saturated userspace: run on the real-time policy.
    const int rt = make_current_thread_realtime(2000u, 500u);
    klog("[MALUM-ETH] worker real-time policy %s (kr=%d)\n", rt == 0 ? "on" : "FAILED", rt);
    uint32_t irq_arg = 1u;
    kpi_PE_parse_boot_argn("malum_eth_irq", &irq_arg, sizeof(irq_arg));
    /* The port polls first: early in boot the interrupt controller's driver is not there yet. */
    uint32_t tries = irq_arg ? 5u : 0u;
    uint64_t last_phy_us = now_usec(), next_try_us = last_phy_us + 3000000u;
    uint32_t late_in_a_row = 0u, hits_then = 0u;
    bool timed_out = false;
    for (;;) {
        /* Taken before the work: what a late handler adds from here on is for the next round. */
        const uint32_t status = __atomic_exchange_n(&g_drv->irq_status, 0u, __ATOMIC_ACQUIRE);
        const uint32_t rx_n = poll_rx_batch(status);

        uint32_t tx_n = 0u;
        if ((status & kIntTxError) || __atomic_load_n(&g_drv->tx_tail, __ATOMIC_RELAXED) !=
                                          __atomic_load_n(&g_drv->tx_head, __ATOMIC_RELAXED)) {
            TxFreeBatch free_batch{};
            kpi_IOLockLock(g_drv->tx_lock);
            if (!g_drv->irq_on || (status & kIntTxError)) (void)poll_tsr_locked();
            tx_n = reclaim_tx_locked(free_batch);
            if (g_drv->tx_kick) restart_stalled_tx_locked(tx_n);
            kpi_IOLockUnlock(g_drv->tx_lock);
            free_batch.flush();
        }

        const uint64_t now = now_usec();
        if (g_drv->irq_on) {
            follow_rate(rx_n, now);
            /* The interrupt passed its test, so this counts accidents. With no interrupt at all between 16 of
             * them it really has stopped: poll. */
            if (timed_out && rx_n) {
                g_drv->irq_late++;
                const uint32_t hits = __atomic_load_n(&g_drv->irq_hits, __ATOMIC_RELAXED);
                late_in_a_row = hits == hits_then ? late_in_a_row + 1u : 1u;
                hits_then = hits;
                if (late_in_a_row >= 16u) {
                    g_drv->irq_on = false;
                    klog("[MALUM-ETH] interrupts have stopped; polling\n");
                }
            }
        }
        timed_out = false;
        if (rx_n > 0u || tx_n > 0u) {
            g_drv->last_activity_us = now;
            __asm__ volatile("yield");
            continue;
        }

        if (now - last_phy_us >= link::poll_interval_us(g_drv->link_up)) {
            last_phy_us = now;
            poll_phy_link(true);
        }
        publish_counters(now);
        if (tries && now >= next_try_us) {
            --tries;
            next_try_us = now + 2000000u;
            if (start_interrupt()) {
                tries = 0u;
                g_drv->rate_start_us = now;
                g_drv->irq_on = true;
                klog("[MALUM-ETH] interrupt-driven (RP1 line %u, INTID %u)\n", kMsiLine,
                     rp1::msi::intid(kMsiLine));
            } else {
                klog("[MALUM-ETH] no interrupt yet; polling (%u tries left)\n", tries);
            }
            continue;
        }

        if (g_drv->irq_on) {
            const uint64_t poll_iv = link::poll_interval_us(g_drv->link_up);
            const uint64_t elapsed = now - last_phy_us;
            uint64_t wait_us = (elapsed < poll_iv) ? (poll_iv - elapsed) : 1000u;
            const bool tx_inflight = __atomic_load_n(&g_drv->tx_tail, __ATOMIC_RELAXED) !=
                                     __atomic_load_n(&g_drv->tx_head, __ATOMIC_RELAXED);
            if (tx_inflight && wait_us > 20000u) wait_us = 20000u;
            if (late_in_a_row > 0u && wait_us > 100000u) wait_us = 100000u;
            if (wait_us > 500000u) wait_us = 500000u;
            timed_out = wait_for_interrupt(static_cast<uint32_t>(wait_us));
        } else {
            poll_pause(now);
        }
    }
}

/* Inspect/enable BCM2712 PCIe2 -> RP1 outbound BAR1 & 64 GiB inbound DMA windows; return GEM CPU PA */
uint64_t discover_rp1_gem_phys() noexcept {
    MmioRegion pcie2{};
    if (!pcie2.map(kPcie2Phys, 0x10000u)) {
        klog("[MALUM-ETH] failed to map BCM2712 pcie2 @ 0x%llx\n",
             static_cast<unsigned long long>(kPcie2Phys));
        return kRp1GemPhys;
    }

    const uint32_t st = pcie2.rd32(0x4068u);
    const uint32_t rc_cmd = pcie2.rd32(0x0004u);
    const uint32_t rc_bus = pcie2.rd32(0x0018u);
    const uint32_t rc_mem = pcie2.rd32(0x0020u);
    const uint32_t misc_ctrl = pcie2.rd32(0x4008u);
    const uint32_t w0_lo = pcie2.rd32(0x400Cu);
    const uint32_t w0_hi = pcie2.rd32(0x4010u);
    const uint32_t w0_bl = pcie2.rd32(0x4070u);
    const uint32_t w0_bhi = pcie2.rd32(0x4080u);
    const uint32_t w0_lhi = pcie2.rd32(0x4084u);
    const uint32_t rc_bar2_lo = pcie2.rd32(0x4034u);
    const uint32_t rc_bar2_hi = pcie2.rd32(0x4038u);
    const uint32_t ubus_bar2 = pcie2.rd32(0x40B4u);
    const uint32_t rc_bar4_lo = pcie2.rd32(0x40D4u);
    const uint32_t rc_bar4_hi = pcie2.rd32(0x40D8u);
    const uint32_t ubus_bar4 = pcie2.rd32(0x410Cu);

    klog("[MALUM-ETH] PCIe2 st=0x%08x misc=0x%08x win0=(0x%x:%08x bl=0x%08x hi=%x/%x) "
         "bar2=0x%x:%08x(ub=0x%08x) bar4=0x%x:%08x(ub=0x%08x)\n",
         st, misc_ctrl, w0_hi, w0_lo, w0_bl, w0_bhi & 0xFFu, w0_lhi & 0xFFu, rc_bar2_hi, rc_bar2_lo,
         ubus_bar2, rc_bar4_hi, rc_bar4_lo, ubus_bar4);

    if ((st & 0x30u) != 0x30u) {
        klog("[MALUM-ETH] PCIe2 link not up (st=0x%08x)\n", st);
        return 0ULL;
    }

    (void)rc_cmd;
    platform::configure_bcm2712_inbound_dma(pcie2);
    klog("[MALUM-ETH] Configured 64GiB hole-free inbound DMA (RC_BAR4=64G@0x10_0000_0000 -> Host 0x0)\n");

    /* Fast path: probe firmware's active WIN0 directly (Pi 5 EEPROM maps RP1 BAR1 @ WIN0 CPU base,
     * e.g. 0x1c_0000_0000 -> RP1 UART @ 0x1c_0003_0000, RP1 GEM @ 0x1c_0010_0000) without disturbing BARs! */
    const uint64_t win0_base_mb = ((static_cast<uint64_t>(w0_bhi & 0xFFu) << 12) | ((w0_bl >> 4) & 0xFFFu));
    const uint64_t win0_lim_mb = ((static_cast<uint64_t>(w0_lhi & 0xFFu) << 12) | ((w0_bl >> 20) & 0xFFFu));
    const uint64_t win0_cpu = win0_base_mb << 20;
    const uint64_t win0_len =
        (win0_lim_mb >= win0_base_mb) ? ((win0_lim_mb - win0_base_mb + 1ULL) << 20) : 0ULL;

    if (win0_len >= 0x400000ULL) {
        const uint64_t cand_gem = win0_cpu + 0x100000ULL;
        MmioRegion probe{};
        if (probe.map(cand_gem, 0x1000u)) {
            const uint32_t mid = probe.rd32(kRegMid);
            klog("[MALUM-ETH] Direct WIN0 probe @ 0x%llx -> MID=0x%08x\n",
                 static_cast<unsigned long long>(cand_gem), mid);
            if (((mid >> 16) & 0xFFFFu) == 0x0007u || ((mid >> 16) & 0xFFFFu) == 0x0002u) {
                return cand_gem;
            }
        }
    }

    /* Fallback: ensure RC secondary/subordinate bus = 1 so Type 0 EXT_CFG reaches RP1 Bus 1 Dev 0 Fn 0 */
    if (((rc_bus >> 8) & 0xFFu) == 0u) {
        pcie2.wr32(0x0018u, 0x00010100u);
    }
    pcie2.wr32(0x9000u, 0x00100000u);
    const uint32_t vid_did = pcie2.rd32(0x8000u);
    const uint32_t ep_cmd = pcie2.rd32(0x8004u);
    const uint32_t bar0 = pcie2.rd32(0x8010u);
    const uint32_t bar1 = pcie2.rd32(0x8014u);
    const uint32_t bar2 = pcie2.rd32(0x8018u);
    klog("[MALUM-ETH] RP1 EP vid_did=0x%08x cmd=0x%08x bar0=0x%08x bar1=0x%08x bar2=0x%08x (rc_mem=0x%08x)\n",
         vid_did, ep_cmd, bar0, bar1, bar2, rc_mem);

    if ((vid_did & 0xFFFFu) != 0x1DE4u) {
        return 0ULL;
    }

    if ((ep_cmd & 0x06u) != 0x06u) pcie2.wr32(0x8004u, ep_cmd | 0x06u);

    const uint64_t bar1_pcie = static_cast<uint64_t>(bar1 & ~0xFu);
    const uint64_t win0_pcie = (static_cast<uint64_t>(w0_hi) << 32) | w0_lo;
    if (win0_len >= 0x400000ULL && bar1_pcie >= win0_pcie &&
        (bar1_pcie - win0_pcie) + 0x400000ULL <= win0_len) {
        const uint64_t cpu_bar1 = win0_cpu + (bar1_pcie - win0_pcie);
        klog("[MALUM-ETH] RP1 BAR1 mapped via WIN0 -> CPU 0x%llx (GEM @ 0x%llx)\n",
             static_cast<unsigned long long>(cpu_bar1),
             static_cast<unsigned long long>(cpu_bar1 + 0x100000ULL));
        return cpu_bar1 + 0x100000ULL;
    }

    /* Program WIN0: CPU 0x1f_0000_0000..0x1f_00ff_ffff -> PCIe 0x00_0000_0000, RP1 BAR1 = 0x00000000 */
    pcie2.wr32(0x400Cu, 0x00000000u);
    pcie2.wr32(0x4010u, 0x00000000u);
    pcie2.wr32(0x4070u, (0x00Fu << 20) | (0x000u << 4));
    pcie2.wr32(0x4080u, 0x1Fu);
    pcie2.wr32(0x4084u, 0x1Fu);
    pcie2.wr32(0x0018u, 0x00010100u);
    pcie2.wr32(0x0020u, 0x00F00000u);
    pcie2.wr32(0x9000u, 0x00100000u);
    pcie2.wr32(0x8014u, 0x00000000u);
    pcie2.wr32(0x8004u, ep_cmd | 0x06u);
    pcie2.wr32(0x0004u, rc_cmd | 0x06u);
    klog("[MALUM-ETH] Configured PCIe2 WIN0 + RP1 BAR1 -> CPU 0x1f00000000 (GEM @ 0x1f00100000)\n");
    return kRp1GemPhys;
}

} // namespace

bool register_ethernet() noexcept {
    if (g_drv && g_drv->online) return true;

    /* Clear the Stage-4 stub's optimistic 1 Gbps link-up until real PHY init succeeds. */
    update_ethernet_stub_link(false, 0u);

    g_drv = static_cast<DriverState *>(kpi_IOMallocData(sizeof(DriverState)));
    if (!g_drv) return false;
    mem_zero(g_drv, sizeof(DriverState));

    g_drv->tx_lock = kpi_IOLockAlloc();
    g_drv->mdio_lock = kpi_IOLockAlloc();
    if (!g_drv->tx_lock || !g_drv->mdio_lock) return false;

    const uint64_t gem_phys = discover_rp1_gem_phys();
    if (!gem_phys) return false;
    g_drv->rp1_bar1_pa = gem_phys - 0x100000ULL;

    if (!g_drv->mmio.map(gem_phys, 0x4000u)) {
        klog("[MALUM-ETH] failed to map RP1 GEM MMIO @ 0x%llx\n", static_cast<unsigned long long>(gem_phys));
        return false;
    }

    const uint32_t mid = g_drv->mmio.rd32(kRegMid);
    const uint32_t dcfg1 = g_drv->mmio.rd32(kRegDcfg1);
    const uint32_t dcfg6 = g_drv->mmio.rd32(kRegDcfg6);
    const uint32_t prev_rbqp = g_drv->mmio.rd32(kRegRbqp);
    const uint32_t prev_rbqph = g_drv->mmio.rd32(kRegRbqph);
    const uint32_t prev_dmacfg = g_drv->mmio.rd32(kRegDmacfg);
    const uint32_t prev_sa1b = g_drv->mmio.rd32(kRegSa1b);
    const uint32_t prev_sa1t = g_drv->mmio.rd32(kRegSa1t);

    klog("[MALUM-ETH] RP1 GEM MID=0x%08x DCFG1=0x%08x DCFG6=0x%08x prev(RBQP=0x%x:%08x DMACFG=0x%08x)\n", mid,
         dcfg1, dcfg6, prev_rbqph, prev_rbqp, prev_dmacfg);

    if (((mid >> 16) & 0xFFFFu) != 0x0007u && ((mid >> 16) & 0xFFFFu) != 0x0002u) {
        klog("[MALUM-ETH] RP1 PCIe link/GEM not present (MID=0x%08x) -> skipping\n", mid);
        return false;
    }

    /* Route ALL RP1 64-bit DMA through 0x10_0000_0000 (bcm2712-rpi-5-b.dts inbound RP1 1x->PCIe 1x
     * -> RC_BAR4 64 GiB @ 0x10_0000_0000 -> Host 0x0), eliminating the 0x80000000..0xBFFFFFFF hole! */
    g_drv->dma_hi_mask = 0x1000000000ULL;

    if (!reset_phy_via_rp1_gpio()) {
        return false;
    }

    /* Board MAC from the firmware (mailbox, else its FDT); else whatever the bootloader left in SA1B/SA1T */
    if (board_mac(g_drv->mac)) {
        klog("[MALUM-ETH] board MAC from firmware (mailbox or FDT)\n");
    } else if ((prev_sa1b != 0u || (prev_sa1t & 0xFFFFu) != 0u) && prev_sa1b != 0xFFFFFFFFu) {
        g_drv->mac[0] = static_cast<uint8_t>(prev_sa1b & 0xFFu);
        g_drv->mac[1] = static_cast<uint8_t>((prev_sa1b >> 8) & 0xFFu);
        g_drv->mac[2] = static_cast<uint8_t>((prev_sa1b >> 16) & 0xFFu);
        g_drv->mac[3] = static_cast<uint8_t>((prev_sa1b >> 24) & 0xFFu);
        g_drv->mac[4] = static_cast<uint8_t>(prev_sa1t & 0xFFu);
        g_drv->mac[5] = static_cast<uint8_t>((prev_sa1t >> 8) & 0xFFu);
        klog("[MALUM-ETH] board MAC from SA1B/SA1T\n");
        update_ethernet_stub_mac(g_drv->mac); /* the TimeSync stub registered without one */
    } else {
        klog("[MALUM-ETH] no board MAC from firmware or SA1B/SA1T -> en0 not registered\n");
        return false;
    }

    /* Halt GEM cleanly, keep MDIO management enabled */
    g_drv->mmio.wr32(kRegNcr, kNcrMpe | kNcrClrstat);
    g_drv->mmio.wr32(kRegIdr, 0xFFFFFFFFu);
    (void)g_drv->mmio.rd32(kRegIsr);
    g_drv->mmio.wr32(kRegTsr, 0xFFFFFFFFu);
    g_drv->mmio.wr32(kRegRsr, 0xFFFFFFFFu);
    g_drv->mmio.wr32(kRegUsrio, 1u); /* RGMII */
    g_drv->mmio.wr32(kRegNcfgr, kNcfgrClkDiv128);

    int phy_id1 = -1;
    int phy_id2 = -1;
    const bool phy_found = find_phy(phy_id1, phy_id2);
    klog("[MALUM-ETH] BCM54213PE PHY@%u ID=%04x:%04x MAC=%02x:%02x:%02x:%02x:%02x:%02x dmaHi=0x%llx\n",
         g_drv->phy_addr, phy_id1 & 0xFFFF, phy_id2 & 0xFFFF, g_drv->mac[0], g_drv->mac[1], g_drv->mac[2],
         g_drv->mac[3], g_drv->mac[4], g_drv->mac[5], static_cast<unsigned long long>(g_drv->dma_hi_mask));
    if (!phy_found) {
        klog("[MALUM-ETH] PHY not responding after GPIO32 reset (MDIO=0x%04x:0x%04x)\n", phy_id1 & 0xFFFF,
             phy_id2 & 0xFFFF);
        return false;
    }

    /* Advertise 10/100/1000 full+half duplex and restart auto-negotiation asynchronously.
     * Gigabit auto-negotiation takes >1.5 s after GPIO32 reset; blocking boot here always timed out
     * while napi_worker_thread polls link state at 200 ms intervals and brings en0 up in parallel. */
    (void)mdio_write(g_drv->phy_addr, 4u, 0x01E1u);
    (void)mdio_write(g_drv->phy_addr, 9u, 0x0300u);
    (void)mdio_write(g_drv->phy_addr, 0u, 0x1200u);

    /* Allocate 64-bit DMA rings & pre-arm 256 zero-copy RX mbufs */
    if (!init_rings()) {
        klog("[MALUM-ETH] ring allocation failed!\n");
        return false;
    }

    /* Program RP1 line-rate AXI pipelining (rp1.dtsi: ar2r=8, aw2w=8, aw2b_fill=1) & DMACFG BEFORE ring bases! */
    g_drv->mmio.wr32(kRegAmp, 0x00010808u);
    uint32_t dmacfg = kDmacfgFbldo16 | kDmacfgRxbms3 | kDmacfgTxpbms | kDmacfgTxcoen | kDmacfgRxbs2k;
    if ((dcfg6 & (1u << 23)) != 0u) dmacfg |= kDmacfgAddr64;
    g_drv->mmio.wr32(kRegDmacfg, dmacfg);

    /* Program Queue 0 64-bit RX & TX ring bases */
    const uint64_t rx_dma = to_rp1_dma(g_drv->rx_ring_pa);
    const uint64_t tx_dma = to_rp1_dma(g_drv->tx_ring_pa);
    g_drv->mmio.wr32(kRegRbqp, static_cast<uint32_t>(rx_dma & 0xFFFFFFFFULL));
    g_drv->mmio.wr32(kRegRbqph, static_cast<uint32_t>(rx_dma >> 32));
    g_drv->mmio.wr32(kRegTbqp, static_cast<uint32_t>(tx_dma & 0xFFFFFFFFULL));
    g_drv->mmio.wr32(kRegTbqph, static_cast<uint32_t>(tx_dma >> 32));
    klog("[MALUM-ETH] Rings rx_dma=0x%llx tx_dma=0x%llx DMACFG=0x%08x\n",
         static_cast<unsigned long long>(rx_dma), static_cast<unsigned long long>(tx_dma), dmacfg);

    /* Park all secondary hardware queues (Q1..Q7 in DCFG6[7:0]) with USED|WRAP dummy descriptors */
    const uint32_t qmask = dcfg6 & 0xFEu;
    const uint64_t dummy_rx = to_rp1_dma(g_drv->dummy_pa);
    const uint64_t dummy_tx = to_rp1_dma(g_drv->dummy_pa + sizeof(GemDesc64));
    for (uint32_t q = 1u; q < 8u; ++q) {
        if ((qmask & (1u << q)) != 0u) {
            g_drv->mmio.wr32(kRegRbqpQ + ((q - 1u) << 2), static_cast<uint32_t>(dummy_rx));
            g_drv->mmio.wr32(kRegTbqpQ + ((q - 1u) << 2), static_cast<uint32_t>(dummy_tx));
            g_drv->mmio.wr32(kRegIdrQ + ((q - 1u) << 2), 0xFFFFFFFFu);
        }
    }

    /* Program MAC address & multicast hash filter */
    write_mac_hw(g_drv->mac);
    g_drv->mmio.wr32(kRegHrb, 0xFFFFFFFFu);
    g_drv->mmio.wr32(kRegHrt, 0xFFFFFFFFu);

    /* Query live PHY link speed/duplex without blocking; napi_worker_thread tracks negotiation. */
    g_drv->mtu = 1500u;
    g_drv->speed_mbps = 1000u;
    g_drv->full_duplex = true;
    if (!poll_phy_link(true)) {
        apply_mac_link_config(1000u, true, false);
    }

    /* Register native BSD Gigabit Ethernet interface `en0` with XNU */
    static constexpr uint8_t kBroadcast[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    ifnet_init_params init{};
    init.uniqueid = "rp1-gem-en0";
    init.uniqueid_len = 11u;
    init.name = "en";
    init.unit = 0u;
    init.family = kIfnetFamilyEther;
    init.type = kIftEther;
    init.output = macb_output;
    init.demux = kpi_ether_demux;
    init.add_proto = kpi_ether_add_proto;
    init.del_proto = kpi_ether_del_proto;
    init.check_multi = kpi_ether_check_multi;
    init.framer = kpi_ether_frameout;
    init.softc = g_drv;
    init.ioctl = macb_ioctl;
    init.broadcast_addr = kBroadcast;
    init.broadcast_len = 6u;

    errno_t err = kpi_ifnet_allocate(&init, &g_drv->ifp);
    if (err != 0 || !g_drv->ifp) {
        klog("[MALUM-ETH] ifnet_allocate(en0) failed: err=%d\n", err);
        return false;
    }

    kpi_ifnet_set_mtu(g_drv->ifp, g_drv->mtu);
    kpi_ifnet_set_addrlen(g_drv->ifp, 6u);
    kpi_ifnet_set_hdrlen(g_drv->ifp, 14u);
    kpi_ifnet_set_baudrate(g_drv->ifp,
                           g_drv->link_up ? static_cast<uint64_t>(g_drv->speed_mbps) * 1000000ULL : 0ULL);
    kpi_ifnet_set_flags(g_drv->ifp, kIffBroadcast | kIffSimplex | kIffMulticast | kIffRunning, 0xFFFFu);
    uint32_t tso_arg = 1u;
    kpi_PE_parse_boot_argn("malum_eth_tso", &tso_arg, sizeof(tso_arg));
    const bool tso =
        tso_arg != 0u && g_drv->gso_headers.alloc(kTxRingSize * eth_gso::kMaxHeader, kHostPageSize);
    kpi_ifnet_set_offload(g_drv->ifp, kIfnetCsumIp | kIfnetCsumTcp | kIfnetCsumUdp | kIfnetCsumTcp6 |
                                          kIfnetCsumUdp6 | kIfnetVlanMtu | kIfnetRxCsum |
                                          (tso ? kIfnetTso4 | kIfnetTso6 : 0u));

    sockaddr_dl sdl{};
    sdl.sdl_len = sizeof(sockaddr_dl);
    sdl.sdl_family = kAfLink;
    sdl.sdl_type = kIftEther;
    sdl.sdl_nlen = 0u;
    sdl.sdl_alen = 6u;
    sdl.sdl_slen = 0u;
    mem_copy(sdl.sdl_data, g_drv->mac, 6u);

    err = kpi_ifnet_attach(g_drv->ifp, &sdl);
    if (err != 0) {
        klog("[MALUM-ETH] ifnet_attach(en0) failed: err=%d\n", err);
        return false;
    }
    kpi_bpfattach(g_drv->ifp, kDltEn10mb, 14u);
    if (tso && (kpi_ifnet_set_tso_mtu(g_drv->ifp, kAfInet, 65535u) != 0 ||
                kpi_ifnet_set_tso_mtu(g_drv->ifp, kAfInet6, 65535u) != 0))
        klog("[MALUM-ETH] macOS refused the segmentation size; it uses its default\n");

    /* malum_eth_txkick=0: no restart of a transmitter that stopped with frames queued. */
    uint32_t kick_arg = 1u;
    kpi_PE_parse_boot_argn("malum_eth_txkick", &kick_arg, sizeof(kick_arg));
    g_drv->tx_kick = kick_arg != 0u;

    g_drv->isr_read_clears = (dcfg1 & kDcfg1IrqReadClear) != 0u;
    g_drv->running = true;
    g_drv->mmio.wr32(kRegNcr, kNcrMpe | kNcrRe | kNcrTe);
    g_drv->online = true;
    update_ethernet_stub_link(g_drv->link_up, g_drv->speed_mbps);
    g_drv->last_activity_us = now_usec();
    kpi_IOCreateThread(eth_worker_thread, nullptr);

    klog("[MALUM-ETH] ONLINE! en0 (RP1 Cadence GEM 64-bit DMA, %u/%u uncached rings, HW CSUM, TSO %s, "
         "AMP=0x10808) link=%s %uMbps %s\n",
         kRxRingSize, kTxRingSize, tso ? "on" : "off", g_drv->link_up ? "UP" : "NEGOTIATING",
         g_drv->speed_mbps, g_drv->full_duplex ? "FD" : "HD");
    return true;
}

bool is_online() noexcept {
    return g_drv && g_drv->online;
}

void get_mac_address(uint8_t out_mac[6]) noexcept {
    if (!out_mac) return;
    if (g_drv && g_drv->online) {
        mem_copy(out_mac, g_drv->mac, 6u);
    } else if (!board_mac(out_mac)) {
        mem_zero(out_mac, 6u);
    }
}

bool board_mac(uint8_t out_mac[6]) noexcept {
    if (!out_mac) return false;
    if (mbox::get_board_mac(out_mac)) return true;
    /* Older EEPROMs (and 2024 CM5 firmware) lack the GET_BOARD_MAC_ADDRESS tag but always patch
     * the MAC into the firmware FDT. Reject multicast/zero there, as Pectin does. */
    uint8_t mac[6] = {};
    if (!bootdev::ethernet_mac(mac) || (mac[0] & 1u) != 0u ||
        (mac[0] | mac[1] | mac[2] | mac[3] | mac[4] | mac[5]) == 0u)
        return false;
    mem_copy(out_mac, mac, 6u);
    return true;
}

void *get_ifnet() noexcept {
    return (g_drv && g_drv->online) ? static_cast<void *>(g_drv->ifp) : nullptr;
}

bool link_is_up() noexcept {
    return g_drv && g_drv->link_up;
}

bool raw_prepare() noexcept {
    if (!is_online() ||
        !g_drv->raw_frames.alloc(eth_tx::kTxRawFrames * eth_tx::kTxLinSlotSize, kHostPageSize))
        return false;
    g_drv->raw_on = true;
    return true;
}

bool raw_tx(const void *head, uint32_t head_len, const void *body, uint32_t body_len) noexcept {
    const uint32_t len = head_len + body_len;
    if (len > eth_tx::kTxMaxFrameLen) return false;
    TxFreeBatch free_batch{};
    kpi_IOLockLock(g_drv->tx_lock);
    if (g_drv->raw_used == eth_tx::kTxRawFrames) reclaim_tx_locked(free_batch);
    const uint32_t at = g_drv->tx_head;
    const bool ok = g_drv->raw_on && g_drv->raw_used < eth_tx::kTxRawFrames &&
                    eth_tx::ring_avail(at, g_drv->tx_tail) != 0u;
    if (ok) {
        const uint32_t off = g_drv->raw_next * eth_tx::kTxLinSlotSize;
        g_drv->raw_next = (g_drv->raw_next + 1u) % eth_tx::kTxRawFrames;
        g_drv->raw_used++;
        uint8_t *dst =
            static_cast<uint8_t *>(kpi_IOBufferMemoryDescriptor_getBytesNoCopy(g_drv->raw_frames.desc)) + off;
        kpi_memcpy(dst, head, head_len);
        if (body_len) kpi_memcpy(dst + head_len, body, body_len);
        cpu_cache_clean(dst, len);
        const uint64_t dma = to_rp1_dma(g_drv->raw_frames.phys + off);
        GemDesc64 &d = g_drv->tx_ring[at];
        d.addr = static_cast<uint32_t>(dma);
        d.addrh = static_cast<uint32_t>(dma >> 32);
        d.resvd = 0u;
        __asm__ volatile("dsb st" ::: "memory");
        d.ctrl = len | kTxCtrlLast | ((at == kTxRingSize - 1u) ? kTxCtrlWrap : 0u);
        g_drv->tx_meta[at] = {nullptr, 1u, static_cast<uint16_t>(len), eth_tx::kTxRawSlot};
        g_drv->tx_head = (at + 1u) & (kTxRingSize - 1u);
        g_drv->tx_queued++;
    }
    kpi_IOLockUnlock(g_drv->tx_lock);
    free_batch.flush();
    return ok;
}

void raw_kick() noexcept {
    kpi_IOLockLock(g_drv->tx_lock);
    __asm__ volatile("dsb st" ::: "memory");
    if (g_drv->raw_on) ring_tx_doorbell_locked();
    g_drv->last_activity_us = now_usec();
    kpi_IOLockUnlock(g_drv->tx_lock);
    if (__atomic_load_n(&g_drv->worker_asleep, __ATOMIC_SEQ_CST))
        (void)kpi_thread_wakeup_prim(&g_drv->worker_asleep, true, kThreadAwakened);
}

uint64_t rp1_bar1_phys() noexcept {
    return (g_drv && g_drv->rp1_bar1_pa) ? g_drv->rp1_bar1_pa : 0x1c00000000ULL;
}

eth_tx::Counters get_tx_counters() noexcept {
    eth_tx::Counters snap{};
    if (!g_drv || !g_drv->tx_lock) return snap;
    kpi_IOLockLock(g_drv->tx_lock);
    snap = g_drv->tx_counters;
    kpi_IOLockUnlock(g_drv->tx_lock);
    return snap;
}

/* Halt/restart path: stop the GEM DMA engines. THALT lets the frame on the wire finish, then TE
 * and RE go off so neither ring is fetched or written again. MPE stays on (the PHY management
 * port does no DMA). The read-back pushes the posted NCR write through PCIe before PSCI. */
void quiesce() noexcept {
    if (!g_drv || !g_drv->online || !g_drv->tx_lock) return;
    kpi_IOLockLock(g_drv->tx_lock);
    g_drv->stopped = true; /* ifconfig cannot start it again */
    g_drv->running = false;
    g_drv->raw_on = false;
    const uint32_t ncr = g_drv->mmio.rd32(kRegNcr);
    g_drv->mmio.wr32(kRegNcr, ncr | kNcrThalt);
    const bool idle = platform::wait_us_until(
        2000u, 10u, []() noexcept { return (g_drv->mmio.rd32(kRegTsr) & eth_tx::kTsrTgo) == 0u; });
    g_drv->mmio.wr32(kRegNcr, ncr & ~(kNcrTe | kNcrRe | kNcrTstart | kNcrThalt));
    const uint32_t ncr_after = g_drv->mmio.rd32(kRegNcr);
    kpi_IOLockUnlock(g_drv->tx_lock);
    klog("[MALUM-ETH] quiesce: TX %s, NCR 0x%08x -> 0x%08x\n", idle ? "idle" : "still busy after 2 ms", ncr,
         ncr_after);
}

} // namespace malum::eth
