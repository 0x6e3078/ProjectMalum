/* SPDX-License-Identifier: MIT */
#pragma once
/* RK3588 GMAC1 without any macOS: clocks, pins, PHY and rings. The host test runs it against a model of the MAC.
 *
 * Regs has rd32(offset) and wr32(offset, value), Wait is called with microseconds and may sleep. The caller keeps
 * calls apart: the transmit functions, start() and stop() need one lock; the PHY functions, receiving, start() and
 * stop() belong to one thread. */

#include <stdint.h>

#include "rk3588_gmac_proto.hpp"

namespace malum::rk3588_gmac {

/* Physical base addresses of supporting SoC blocks (TRM Part 1 Table 1-1 pp.17-19, CRU p.29). */
inline constexpr uint32_t kCruPhys = 0xFD7C0000u;
inline constexpr uint32_t kSysGrfPhys = 0xFD58C000u;
inline constexpr uint32_t kPhpGrfPhys = 0xFD5B0000u;
inline constexpr uint32_t kBusIocPhys = 0xFD5F8000u;
inline constexpr uint32_t kVccio35IocPhys = 0xFD5FA000u;
inline constexpr uint32_t kGpio3Phys = 0xFEC40000u;

/* TRM Part 1, pages 723, 724, 821 and 837. GMAC0 has its fields in the same registers, except for the delay length. */
inline constexpr uint32_t kSysDelayEnable = 0x31Cu; /* SYS_GRF_SOC_CON7 */
inline constexpr uint32_t kSysDelayLength = 0x324u; /* SYS_GRF_SOC_CON9 */
inline constexpr uint32_t kPhpInterface = 0x008u;   /* PHP_GRF_GMAC_CON0 */
inline constexpr uint32_t kPhpClkCon1 = 0x070u;
inline constexpr uint32_t kTxDelayOn = 1u << 4, kRxDelayOn = 1u << 5;
inline constexpr uint32_t kInterfaceMask = 7u << 9, kInterfaceRgmii = 1u << 9;
inline constexpr uint32_t kRmiiMode = 1u << 5, kTxClockFromCru = 1u << 9;
inline constexpr uint32_t kTxClockMask = 3u << 7, kTxClock125M = 0u << 7, kTxClock2M5 = 2u << 7,
                          kTxClock25M = 3u << 7;

/* Only while the MAC is stopped: this moves the transmit clock. The PHY delays the receive clock itself after its
 * reset, and a second delay here could move it too far. */
template <typename Regs>
void select_rgmii(const Regs &sys_grf, const Regs &php_grf, uint32_t tx_delay) noexcept {
    php_grf.wr32(kPhpInterface, masked(kInterfaceMask, kInterfaceRgmii));
    php_grf.wr32(kPhpClkCon1, masked(kTxClockFromCru | kRmiiMode, kTxClockFromCru));
    sys_grf.wr32(kSysDelayLength, masked(0xFFu, tx_delay));
    sys_grf.wr32(kSysDelayEnable, masked(kTxDelayOn | kRxDelayOn, kTxDelayOn));
}

/* The transmit clock for a link at 1000, 100 or 10 Mbit/s. */
template <typename Regs> void set_tx_clock(const Regs &php_grf, uint32_t speed_mbps) noexcept {
    const uint32_t clock = speed_mbps == 1000u  ? kTxClock125M
                           : speed_mbps == 100u ? kTxClock25M
                                                : kTxClock2M5;
    php_grf.wr32(kPhpClkCon1, masked(kTxClockMask, clock));
}

/* CRU registers for CPLL, GMAC1, PHP, and GPIO3 (TRM Chapter 2). */
inline constexpr uint32_t kCruCpllCon0 = 0x01A0u;     /* p.54 */
inline constexpr uint32_t kCruCpllCon1 = 0x01A4u;     /* p.54 */
inline constexpr uint32_t kCruCpllCon2 = 0x01A8u;     /* p.55 */
inline constexpr uint32_t kCruCpllCon6 = 0x01B8u;     /* p.56 */
inline constexpr uint32_t kCruModeCon00 = 0x0280u;    /* p.60 */
inline constexpr uint32_t kCruClkselCon81 = 0x0444u;  /* p.85: clk_gmac1_ptp_ref */
inline constexpr uint32_t kCruClkselCon83 = 0x044Cu;  /* p.85: clk_gmac_125m_cru_i */
inline constexpr uint32_t kCruClkselCon85 = 0x0454u;  /* p.86: clk_gmac1_tx_125m_o_div */
inline constexpr uint32_t kCruGateCon17 = 0x0844u;    /* p.126: pclk/dbclk_gpio3 */
inline constexpr uint32_t kCruGateCon32 = 0x0880u;    /* p.137: aclk/pclk php & gmac1 */
inline constexpr uint32_t kCruGateCon34 = 0x0888u;    /* p.139: clk_gmac1_ptp_ref */
inline constexpr uint32_t kCruGateCon35 = 0x088Cu;    /* p.140: clk_gmac_125m_cru_i */
inline constexpr uint32_t kCruSoftrstCon17 = 0x0A44u; /* p.176: presetn/dbresetn_gpio3 */
inline constexpr uint32_t kCruSoftrstCon32 = 0x0A80u; /* p.184: aresetn_gmac1 */

inline constexpr uint32_t kCruPtp1SelBit = 1u << 13;
inline constexpr uint32_t kCruGmac125SelBit = 1u << 15;
inline constexpr uint32_t kCruGmac125DivMask = 0x7Fu << 8;
inline constexpr uint32_t kCruGmac1TxDivMask = 0x3Fu << 6;
inline constexpr uint32_t kCruGateGpio3Mask = (1u << 3) | (1u << 2);
inline constexpr uint32_t kCruGatePhpGmac1Mask =
    (1u << 11) | (1u << 9) | (1u << 7) | (1u << 5) | (1u << 4) | (1u << 1) | (1u << 0);
inline constexpr uint32_t kCruGateGmac1PtpMask = 1u << 11;
inline constexpr uint32_t kCruGateGmac125Mask = 1u << 5;
inline constexpr uint32_t kCruRstGpio3Mask = (1u << 3) | (1u << 2);
inline constexpr uint32_t kCruRstAresetnGmac1 = 1u << 11;

/* BUS_IOC and VCCIO3_5_IOC registers for GPIO3 (TRM pp.996-999, 1045-1050). */
inline constexpr uint32_t kBusIocGpio3AL = 0x0060u;
inline constexpr uint32_t kBusIocGpio3AH = 0x0064u;
inline constexpr uint32_t kBusIocGpio3BL = 0x0068u;
inline constexpr uint32_t kBusIocGpio3BH = 0x006Cu;
inline constexpr uint32_t kBusIocGpio3CL = 0x0070u;
inline constexpr uint32_t kVccioGpio3AP = 0x0130u;
inline constexpr uint32_t kVccioGpio3BP = 0x0134u;
inline constexpr uint32_t kVccioGpio3CP = 0x0138u;

/* GPIO3 registers (TRM pp.1470-1471, Table 20-1 p.1486: GPIO3_B2 = bit 10). */
inline constexpr uint32_t kGpioSwportDrL = 0x0000u;
inline constexpr uint32_t kGpioSwportDdrL = 0x0008u;
inline constexpr uint32_t kPhyResetBit = 1u << 10;

inline void dma_wmb() noexcept {
#if defined(__aarch64__)
    asm volatile("dsb st" ::: "memory");
#else
    __atomic_thread_fence(__ATOMIC_RELEASE);
#endif
}

inline void dma_rmb() noexcept {
#if defined(__aarch64__)
    asm volatile("dsb ld" ::: "memory");
#else
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
#endif
}

/* Put GMAC1 back into CRU reset so its DMA cannot touch memory (TRM p.184). */
template <typename Regs> void hold_in_reset(const Regs &cru) noexcept {
    cru.wr32(kCruSoftrstCon32, masked(kCruRstAresetnGmac1, kCruRstAresetnGmac1));
}

/* Configure GMAC1 clocks, RGMII selection, pins, and release reset so GMAC1 CSRs can be read. */
template <typename Regs, typename Wait>
const char *start_clocks(const Regs &cru, const Regs &sys_grf, const Regs &php_grf, const Regs &bus_ioc,
                         const Regs &vccio_ioc, uint32_t tx_delay, Wait wait) noexcept {
    if (tx_delay > kMaxTxDelay) return "the transmit delay is out of range";

    const uint64_t cpll_hz =
        decode_cpll_hz(cru.rd32(kCruCpllCon0), cru.rd32(kCruCpllCon1), cru.rd32(kCruCpllCon2),
                       cru.rd32(kCruCpllCon6), cru.rd32(kCruModeCon00));
    if (cpll_hz == 0u) return "CPLL is not running";
    uint32_t div_con = 0u;
    if (!choose_gmac_125m_div(cpll_hz, div_con)) return "CPLL cannot give 125 MHz";

    /* Hold GMAC1 in reset while selecting RGMII; ACTPHYSEL latches phy_intf_sel on reset release (p.1652). */
    hold_in_reset(cru);

    cru.wr32(kCruClkselCon83,
             masked(kCruGmac125SelBit | kCruGmac125DivMask, kCruGmac125SelBit | (div_con << 8)));
    cru.wr32(kCruClkselCon85, masked(kCruGmac1TxDivMask, 0u));
    cru.wr32(kCruClkselCon81, masked(kCruPtp1SelBit, 0u)); /* internal CPLL mux so SWR sees PTP clk */

    cru.wr32(kCruGateCon32, masked(kCruGatePhpGmac1Mask, 0u));
    cru.wr32(kCruGateCon34, masked(kCruGateGmac1PtpMask, 0u));
    cru.wr32(kCruGateCon35, masked(kCruGateGmac125Mask, 0u));

    select_rgmii(sys_grf, php_grf, tx_delay);
    set_tx_clock(php_grf, 1000u);

    /* RGMII + MDIO pins on GPIO3 (A0-A5, A7, B0, B1, B3-B5, C2, C3): function 1, pulls disabled. */
    bus_ioc.wr32(kBusIocGpio3AL, masked(0xFFFFu, 0x1111u));
    bus_ioc.wr32(kBusIocGpio3AH, masked(0xF0FFu, 0x1011u));
    bus_ioc.wr32(kBusIocGpio3BL, masked(0xF0FFu, 0x1011u));
    bus_ioc.wr32(kBusIocGpio3BH, masked(0x00FFu, 0x0011u));
    bus_ioc.wr32(kBusIocGpio3CL, masked(0xFF00u, 0x1100u));
    vccio_ioc.wr32(kVccioGpio3AP, masked(0xCFFFu, 0x0000u));
    vccio_ioc.wr32(kVccioGpio3BP, masked(0x0FCFu, 0x0000u));
    vccio_ioc.wr32(kVccioGpio3CP, masked(0x00F0u, 0x0000u));

    wait(10u);
    cru.wr32(kCruSoftrstCon32, masked(kCruRstAresetnGmac1, 0u));
    wait(10u);
    return nullptr;
}

/* Pulse the PHY's active-low reset on GPIO3_B2: 20 ms low, then 100 ms until it answers. */
template <typename Regs, typename Wait>
void reset_phy(const Regs &cru, const Regs &bus_ioc, const Regs &gpio3, Wait wait) noexcept {
    cru.wr32(kCruGateCon17, masked(kCruGateGpio3Mask, 0u));
    cru.wr32(kCruSoftrstCon17, masked(kCruRstGpio3Mask, 0u));
    bus_ioc.wr32(kBusIocGpio3BL, masked(0x0F00u, 0x0000u)); /* GPIO3_B2 -> GPIO */
    gpio3.wr32(kGpioSwportDrL, masked(kPhyResetBit, 0u));
    gpio3.wr32(kGpioSwportDdrL, masked(kPhyResetBit, kPhyResetBit));
    wait(20'000u);
    gpio3.wr32(kGpioSwportDrL, masked(kPhyResetBit, kPhyResetBit));
    wait(100'000u);
}

template <typename Regs, typename Wait> class Core {
  public:
    using Rx = malum::rk3588_gmac::Rx;

    Core(const Regs &mac, Wait wait) noexcept : mac_(mac), wait_(wait) {}

    /* Uncached DMA arena of kArenaBytes below 4 GiB, aligned to at least 16 bytes. */
    void use_memory(uint8_t *arena, uint32_t phys) noexcept {
        arena_ = arena;
        phys_ = phys;
        tx_descs_ = arena ? reinterpret_cast<volatile Desc *>(arena + kTxRingOffset) : nullptr;
        rx_descs_ = arena ? reinterpret_cast<volatile Desc *>(arena + kRxRingOffset) : nullptr;
        tx_bufs_ = arena ? arena + kTxBufOffset : nullptr;
        rx_bufs_ = arena ? arena + kRxBufOffset : nullptr;
    }

    /* Verify YT8531 ID, advertise 10/100/1000F without pause frames, and start auto-negotiation. */
    const char *start_phy(uint32_t &id) noexcept {
        id = 0u;
        uint16_t id1 = 0u, id2 = 0u;
        if (!mdio_read(kPhyId1, id1) || !mdio_read(kPhyId2, id2)) return "MDIO does not answer";
        id = (static_cast<uint32_t>(id1) << 16) | id2;
        if (id == 0xFFFFFFFFu || id == 0u) return "no PHY at MDIO address 1";
        if (id != kYt8531Id) return "its PHY is not a YT8531, the only one supported";

        uint16_t gbcr = 0u;
        if (!mdio_read(kPhyGbcr, gbcr)) return "the PHY stopped answering";
        gbcr = static_cast<uint16_t>((gbcr & ~kGbcr1000Mask) | kGbcr1000Full);
        if (!mdio_write(kPhyAnar, kAnar10_100NoPause)) return "the PHY stopped answering";
        if (!mdio_write(kPhyGbcr, gbcr)) return "the PHY stopped answering";
        if (!mdio_write(kPhyBmcr, kBmcrAnEnable | kBmcrAnRestart)) return "the PHY stopped answering";
        return nullptr;
    }

    /* Read resolved link status from the YT8531. False on MDIO timeout or silent bus. */
    bool read_link(Link &link) noexcept {
        link = {};
        uint16_t status = 0u;
        if (!mdio_read(kYt8531Status, status) || status == 0xFFFFu) return false;
        link = decode_link(status);
        return true;
    }

    /* Reset MAC and initialize DMA, MTL, and MAC in TRM 25.6.5 order (pp.1807-1809). */
    bool start(const uint8_t address[6], bool promiscuous, const Link &link) noexcept {
        if (!arena_ || !address) return false;
        if (!soft_reset()) return false;
        init_dma();
        init_mtl();
        init_mac(address, promiscuous, link);
        return true;
    }

    /* Stop DMA and MAC immediately; in-flight frames may be lost (TRM 25.6.5.5 without drain waits). */
    void stop() noexcept {
        mac_.wr32(kDmaCh0TxControl, mac_.rd32(kDmaCh0TxControl) & ~kDmaTxSt);
        mac_.wr32(kMacConfig, mac_.rd32(kMacConfig) & ~(kMacTe | kMacRe));
        mac_.wr32(kDmaCh0RxControl, mac_.rd32(kDmaCh0RxControl) & ~kDmaRxSr);
        tx_head_ = 0u;
        tx_tail_ = 0u;
        tx_queued_ = 0u;
        rx_idx_ = 0u;
        rx_tail_ = kRing - 1u;
    }

    void set_address(const uint8_t address[6]) noexcept {
        const uint32_t hi =
            kMacAddr0Ae | static_cast<uint32_t>(address[4]) | (static_cast<uint32_t>(address[5]) << 8);
        const uint32_t lo = static_cast<uint32_t>(address[0]) | (static_cast<uint32_t>(address[1]) << 8) |
                            (static_cast<uint32_t>(address[2]) << 16) |
                            (static_cast<uint32_t>(address[3]) << 24);
        mac_.wr32(kMacAddr0High, hi);
        mac_.wr32(kMacAddr0Low, lo);
    }

    void set_filter(bool promiscuous) noexcept {
        mac_.wr32(kMacPacketFilter, promiscuous ? (kFilterPr | kFilterRa) : kFilterPm);
    }

    /* True if DMA reported a fatal bus error (FBE); clears the status bits. */
    bool bus_error() noexcept {
        const uint32_t st = mac_.rd32(kDmaCh0Status);
        if ((st & kDmaStatFbe) == 0u) return false;
        mac_.wr32(kDmaCh0Status, st & (kDmaStatFbe | kDmaStatAis));
        return true;
    }

    uint8_t *tx_buffer() noexcept {
        if (!arena_ || tx_queued_ >= kRing - 1u) return nullptr;
        return tx_bufs_ + tx_tail_ * kBuffer;
    }

    bool tx_send(uint32_t length) noexcept {
        if (!arena_ || tx_queued_ >= kRing - 1u || length < kHeader || length > kMaxFrame) return false;
        const uint32_t idx = tx_tail_;
        volatile Desc &d = tx_descs_[idx];
        d.d0 = tx_buf_phys(idx);
        d.d1 = 0u;
        d.d2 = length & kTdes2B1lMask;
        dma_wmb(); /* payload and descriptor fields must land before handing ownership to DMA */
        d.d3 = kTdes3Own | kTdes3Fd | kTdes3Ld | (length & kTdes3FlMask);
        dma_wmb(); /* descriptor OWN=1 must land before doorbell */
        tx_tail_ = (idx + 1u) % kRing;
        ++tx_queued_;
        mac_.wr32(kDmaCh0TxTailPtr, tx_desc_phys(tx_tail_));
        return true;
    }

    uint32_t tx_queued() const noexcept { return tx_queued_; }

    /* Returns how many frames are done and adds those that did not get out to `errors`. */
    uint32_t tx_reclaim(uint32_t &errors) noexcept {
        uint32_t done = 0u;
        while (tx_queued_ > 0u) {
            const uint32_t d3 = tx_descs_[tx_head_].d3;
            if ((d3 & kTdes3Own) != 0u) break;
            dma_rmb();
            if (tx_desc_error(d3)) ++errors;
            tx_descs_[tx_head_].d3 = 0u;
            tx_head_ = (tx_head_ + 1u) % kRing;
            --tx_queued_;
            ++done;
        }
        return done;
    }

    Rx rx_peek(const uint8_t *&frame, uint32_t &length, bool promiscuous) noexcept {
        frame = nullptr;
        length = 0u;
        if (!arena_) return Rx::kNone;
        const uint32_t d3 = rx_descs_[rx_idx_].d3;
        if ((d3 & kRdes3Own) != 0u) return Rx::kNone;
        dma_rmb(); /* read RDES2 and payload only after seeing OWN=0 */
        const uint32_t d2 = rx_descs_[rx_idx_].d2;
        const Rx kind = decode_rx(d2, d3, promiscuous, length);
        if (kind == Rx::kFrame) frame = rx_bufs_ + rx_idx_ * kBuffer;
        return kind;
    }

    void rx_release() noexcept {
        if (!arena_) return;
        const uint32_t idx = rx_idx_;
        volatile Desc &d = rx_descs_[idx];
        d.d0 = rx_buf_phys(idx);
        d.d1 = 0u;
        d.d2 = 0u;
        dma_wmb();
        d.d3 = kRdes3Own | kRdes3Buf1v;
        rx_tail_ = idx;
        rx_idx_ = (idx + 1u) % kRing;
    }

    void rx_resume() noexcept {
        if (!arena_) return;
        dma_wmb(); /* released descriptors must be visible before doorbell */
        mac_.wr32(kDmaCh0RxTailPtr, rx_desc_phys(rx_tail_));
    }

  private:
    static constexpr uint32_t kResetTimeoutUs = 100'000u;
    static constexpr uint32_t kResetPollUs = 1000u; /* long enough for Wait to sleep */
    static constexpr uint32_t kMdioPollUs = 10u;
    static constexpr uint32_t kMdioMaxPolls = 200u;
    static constexpr uint32_t kDmaPblBeats = 16u; /* 16 * 8B = 128B, well under half FIFO */

    uint32_t tx_desc_phys(uint32_t i) const noexcept { return phys_ + kTxRingOffset + i * sizeof(Desc); }
    uint32_t rx_desc_phys(uint32_t i) const noexcept { return phys_ + kRxRingOffset + i * sizeof(Desc); }
    uint32_t tx_buf_phys(uint32_t i) const noexcept { return phys_ + kTxBufOffset + i * kBuffer; }
    uint32_t rx_buf_phys(uint32_t i) const noexcept { return phys_ + kRxBufOffset + i * kBuffer; }

    bool mdio_wait_ready() noexcept {
        for (uint32_t i = 0u; i < kMdioMaxPolls; ++i) {
            if ((mac_.rd32(kMacMdioAddr) & kMdioGb) == 0u) return true;
            wait_(kMdioPollUs);
        }
        return (mac_.rd32(kMacMdioAddr) & kMdioGb) == 0u;
    }

    bool mdio_read(uint8_t reg, uint16_t &value) noexcept {
        value = 0u;
        if (!mdio_wait_ready()) return false;
        const uint32_t cmd = (static_cast<uint32_t>(kPhyAddr) << kMdioPaShift) |
                             (static_cast<uint32_t>(reg & 0x1Fu) << kMdioRdaShift) | kMdioCr150To250 |
                             kMdioGocRead | kMdioGb;
        mac_.wr32(kMacMdioAddr, cmd);
        if (!mdio_wait_ready()) return false;
        value = static_cast<uint16_t>(mac_.rd32(kMacMdioData) & 0xFFFFu);
        return true;
    }

    bool mdio_write(uint8_t reg, uint16_t value) noexcept {
        if (!mdio_wait_ready()) return false;
        mac_.wr32(kMacMdioData, value);
        const uint32_t cmd = (static_cast<uint32_t>(kPhyAddr) << kMdioPaShift) |
                             (static_cast<uint32_t>(reg & 0x1Fu) << kMdioRdaShift) | kMdioCr150To250 |
                             kMdioGocWrite | kMdioGb;
        mac_.wr32(kMacMdioAddr, cmd);
        return mdio_wait_ready();
    }

    bool soft_reset() noexcept {
        mac_.wr32(kDmaMode, kDmaModeSwr);
        uint32_t elapsed = 0u;
        while (true) {
            wait_(kResetPollUs); /* > 4 CSR clocks required before first SWR read (p.1741) */
            elapsed += kResetPollUs;
            if ((mac_.rd32(kDmaMode) & kDmaModeSwr) == 0u) return true;
            if (elapsed >= kResetTimeoutUs) return false;
        }
    }

    void init_dma() noexcept {
        mac_.wr32(kDmaSysBusMode, kDmaSysBusRdOsr1 | kDmaSysBusAal | kDmaSysBusBlen16 | kDmaSysBusBlen8 |
                                      kDmaSysBusBlen4 | kDmaSysBusFb);

        tx_head_ = 0u;
        tx_tail_ = 0u;
        tx_queued_ = 0u;
        rx_idx_ = 0u;
        rx_tail_ = kRing - 1u;

        for (uint32_t i = 0u; i < kRing; ++i) {
            tx_descs_[i].d0 = 0u;
            tx_descs_[i].d1 = 0u;
            tx_descs_[i].d2 = 0u;
            tx_descs_[i].d3 = 0u; /* application owns TX descriptors until tx_send() */

            rx_descs_[i].d0 = rx_buf_phys(i);
            rx_descs_[i].d1 = 0u;
            rx_descs_[i].d2 = 0u;
            rx_descs_[i].d3 = kRdes3Own | kRdes3Buf1v;
        }
        dma_wmb();

        mac_.wr32(kDmaCh0TxRingLen, kRing - 1u);
        mac_.wr32(kDmaCh0RxRingLen, kRing - 1u);
        mac_.wr32(kDmaCh0TxListAddr, tx_desc_phys(0u));
        mac_.wr32(kDmaCh0RxListAddr, rx_desc_phys(0u));
        mac_.wr32(kDmaCh0TxTailPtr, tx_desc_phys(0u));
        mac_.wr32(kDmaCh0RxTailPtr, rx_desc_phys(rx_tail_));

        mac_.wr32(kDmaCh0Control, 0u);
        const uint32_t tx_ctrl = (kDmaPblBeats << kDmaPblShift) | kDmaTxOsf;
        const uint32_t rx_ctrl = (kDmaPblBeats << kDmaPblShift) | (kBuffer << kDmaRxRbszShift);
        mac_.wr32(kDmaCh0TxControl, tx_ctrl);
        mac_.wr32(kDmaCh0RxControl, rx_ctrl);

        mac_.wr32(kDmaCh0IntrEnable, 0u);
        mac_.wr32(kDmaCh0Status, kDmaStatW1cMask);

        mac_.wr32(kDmaCh0RxControl, rx_ctrl | kDmaRxSr);
        mac_.wr32(kDmaCh0TxControl, tx_ctrl | kDmaTxSt);
    }

    void init_mtl() noexcept {
        const uint32_t hwf1 = mac_.rd32(kHwFeature1);
        const uint32_t tqs = decode_mtl_tqs(hwf1);
        const uint32_t rqs = decode_mtl_rqs(hwf1);
        mac_.wr32(kMtlOpMode, 0u);
        mac_.wr32(kMtlRxQDmaMap0, 0u);
        mac_.wr32(kMtlTxQ0OpMode, (tqs << kMtlTxTqsShift) | kMtlTxQEn | kMtlTxTsf);
        mac_.wr32(kMtlRxQ0OpMode, (rqs << kMtlRxRqsShift) | kMtlRxRsf);
    }

    void init_mac(const uint8_t address[6], bool promiscuous, const Link &link) noexcept {
        set_address(address);
        set_filter(promiscuous);
        mac_.wr32(kMacQ0TxFlowCtrl, 0u);
        mac_.wr32(kMacRxFlowCtrl, 0u);
        mac_.wr32(kMacRxQCtrl0, kRxQ0EnDcbGen); /* multi-queue resets all Rx queues disabled (p.1628) */
        mac_.wr32(kMacIntrEnable, 0u);
        mac_.wr32(kMmcControl, kMmcCntFreez); /* freeze MMC counters so unmasked MMCIS never fires */

        const uint32_t cfg = encode_mac_config(link);
        mac_.wr32(kMacConfig, cfg);
        mac_.wr32(kMacConfig, cfg | kMacTe | kMacRe);
    }

    Regs mac_;
    Wait wait_;
    uint8_t *arena_ = nullptr;
    uint32_t phys_ = 0u;
    volatile Desc *tx_descs_ = nullptr;
    volatile Desc *rx_descs_ = nullptr;
    uint8_t *tx_bufs_ = nullptr;
    uint8_t *rx_bufs_ = nullptr;
    uint32_t tx_head_ = 0u;
    uint32_t tx_tail_ = 0u;
    uint32_t tx_queued_ = 0u;
    uint32_t rx_idx_ = 0u;
    uint32_t rx_tail_ = kRing - 1u;
};

} // namespace malum::rk3588_gmac
