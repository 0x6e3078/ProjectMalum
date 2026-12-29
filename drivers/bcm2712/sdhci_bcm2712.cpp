/* Clean-room Ultra-High-Speed BCM2712 SDHCI v3.0 (0x1000fff000) driver &
 * IOBlockStorageDevice service for Project Malum (macOS 27.2.1 on Raspberry Pi 5).
 *
 * Features:
 *   - Clean hardware microSD VCC power-cycle via gio_aon[4] (safe warm reboots from 1.8V)
 *   - BCM2712 Delay-Line PHY unlock via SDIO_CFG (+0x400: MAX_50MHZ_MODE + SD_PIN_SEL)
 *   - Full SD 3.01 UHS-I 1.8V signaling handshake (ACMD41 S18R/XPC + CMD11 + gio_aon[3])
 *   - UHS-I SDR104 (200 MHz) / SDR50 (100 MHz) / DDR50 / High-Speed (50 MHz) auto-negotiation
 *     with 800 mA / 400 mA current limit selection + Hardware CMD19 Sampling Clock Tuning
 *   - Zero-CPU-overhead 64-bit ADMA2 Scatter-Gather Direct DMA (512 KiB bursts + Auto-CMD23)
 *   - Automatic CRC/GPT verification + graceful speed/PIO fallback if any card declines UHS
 */

#include "sdhci_bcm2712.hpp"
#include "board_info.hpp"
#include "boot_device.hpp"
#include "irq_kernel.hpp"
#include "led_bcm2712.hpp"
#include "radio_pins.hpp"
#include "netdisk.hpp"
#include "partition_map.hpp"
#include "request_memory.hpp"
#include "sd_card_status.hpp"
#include "sd_cid.hpp"
#include "sd_reader_info.hpp"
#include "sd_retune.hpp"
#include "storage_props.hpp"
#include "vc_mailbox.hpp"
#include "vma2_kpi.hpp"

namespace malum::sdhci {

namespace {

inline constexpr uint64_t kSdhciPhys       = 0x1000fff000ULL;
inline constexpr uint64_t kGioAonPhys      = 0x107d517c00ULL;
inline constexpr uint64_t kBlockSize       = 512ULL;
inline constexpr uint32_t kMaxChunkSectors = 1024u;  /* 512 KiB ADMA2 bursts! */
inline constexpr size_t   kDmaBufBytes     = kMaxChunkSectors * kBlockSize;
inline constexpr uint32_t kMaxAdmaDescs    = 128u;

/* SDHCI v3.0 standard register offsets */
inline constexpr uint32_t kRegSdmaArg2   = 0x00u;  /* Auto-CMD23 block count in ADMA2 mode */
inline constexpr uint32_t kRegBlkSizeCnt = 0x04u;
inline constexpr uint32_t kRegArg        = 0x08u;
inline constexpr uint32_t kRegXferCmd    = 0x0Cu;
inline constexpr uint32_t kRegResp0      = 0x10u;
inline constexpr uint32_t kRegDataPort   = 0x20u;
inline constexpr uint32_t kRegPresent    = 0x24u;
inline constexpr uint32_t kRegHostCtl1   = 0x28u;
inline constexpr uint32_t kRegClockCtl   = 0x2Cu;
inline constexpr uint32_t kRegIntStatus  = 0x30u;
inline constexpr uint32_t kRegIntStsEn   = 0x34u;
inline constexpr uint32_t kRegIntSigEn   = 0x38u;
inline constexpr uint32_t kRegAutoCmdErr = 0x3Cu;
inline constexpr uint32_t kRegHostCtl2_16= 0x3Eu;  /* 16-bit Host Control 2 */
inline constexpr uint32_t kRegCap0       = 0x40u;
inline constexpr uint32_t kRegCap1       = 0x44u;
inline constexpr uint32_t kRegAdmaErr    = 0x54u;
inline constexpr uint32_t kRegAdmaAddrLo = 0x58u;
inline constexpr uint32_t kRegAdmaAddrHi = 0x5Cu;

/* BCM2712 SDIO_CFG register block (at kSdhciPhys + 0x400) */
inline constexpr uint32_t kCfgBase           = 0x400u;
inline constexpr uint32_t kCfgSdPinSel       = kCfgBase + 0x044u;
inline constexpr uint32_t kCfgCqCapability   = kCfgBase + 0x04Cu;
inline constexpr uint32_t kCfgMax50MhzMode   = kCfgBase + 0x1ACu;

/* BCM2712 Always-On GPIO (gio_aon @ 0x107d517c00)
 * bcm2712-rpi-5-b.dts (&sdio1):
 *   pin 3: sd_io_1v8_reg (0 = 3.3V, 1 = 1.8V)
 *   pin 4: sd_vcc_reg    (0 = OFF,  1 = 3.3V ON)
 *   pin 5: cd-gpios = <&gio_aon 5 GPIO_ACTIVE_LOW> (0 = present, 1 = absent) */
inline constexpr uint32_t kGioData  = 0x04u;
inline constexpr uint32_t kGioIoDir = 0x08u;
inline constexpr uint32_t kPinIo1v8 = (1u << 3);
inline constexpr uint32_t kPinVccEn = (1u << 4);
inline constexpr uint32_t kPinCdetN = (1u << 5);

/* BCM2712 AON pin controller (pinctrl_aon @ 0x107d510700, 0x20 bytes). The Pi 5 DT gives sdio1
 * pinctrl-0 = <&emmc_aon_cd_pins>: aon_gpio5, function "sd_card_g", bias-pull-up. SD_CDET_N is an
 * open switch to GND, so without that pull-up an empty slot floats low and reads "inserted".
 * Register field positions (hardware facts, from the pin tables in Linux pinctrl-bcm2712.c; no
 * code taken): mux = 4-bit field at word 3 bit 20; pull = 2-bit field (2 = up):
 *   C0/C1: pull word 7 bit 0,  sd_card_g = fsel 6      D0: pull word 5 bit 28, sd_card_g = fsel 4
 * From Pectin (configure_cd_pin), with Malum's board::is_bcm2712_d0(). */
inline constexpr uint64_t kPinctrlAonPhys = 0x107d510700ULL;
inline constexpr uint32_t kAon5MuxWord = 3u;
inline constexpr uint32_t kAon5MuxShift = 20u;
inline constexpr uint32_t kPullUp = 2u;
struct AonCdLayout {
    const char *name;
    uint32_t pull_word, pull_shift, fsel_sd_card_g;
};
inline constexpr AonCdLayout kAonCdC0 = {"C0", 7u, 0u, 6u};
inline constexpr AonCdLayout kAonCdD0 = {"D0", 5u, 28u, 4u};

/* SDHCI Host Control 2 (16-bit @ 0x3E) bits */
inline constexpr uint16_t kHc2UhsMask   = 0x0007u;
inline constexpr uint16_t kHc2UhsSdr25  = 0x0001u;
inline constexpr uint16_t kHc2UhsSdr50  = 0x0002u;
inline constexpr uint16_t kHc2UhsSdr104 = 0x0003u;
inline constexpr uint16_t kHc2UhsDdr50  = 0x0004u;
inline constexpr uint16_t kHc2Sig1v8    = 0x0008u;
inline constexpr uint16_t kHc2ExecTune  = 0x0040u;
inline constexpr uint16_t kHc2TunedClk  = 0x0080u;

/* SDHCI command response flags (placed in upper 16 bits of kRegXferCmd) */
inline constexpr uint32_t kRespNone    = 0x00u;
inline constexpr uint32_t kResp136     = 0x01u | 0x08u;          /* R2 */
inline constexpr uint32_t kResp48      = 0x02u | 0x08u | 0x10u;  /* R1/R6/R7 */
inline constexpr uint32_t kResp48NoCrc = 0x02u;                  /* R3 (ACMD41) */
inline constexpr uint32_t kResp48Busy  = 0x03u | 0x08u | 0x10u;  /* R1b */

/* SDHCI v3.0 64-bit ADMA2 descriptor (96-bit / 12 bytes, packed) */
struct __attribute__((packed, aligned(4))) Adma2Desc64 {
    uint16_t cmd;      /* bit0=Valid, bit1=End, bits[5:4]=10 (Tran) -> 0x21 / 0x23 */
    uint16_t len;      /* transfer bytes (0 encodes 65536 bytes) */
    uint32_t addr_lo;
    uint32_t addr_hi;
};
static_assert(sizeof(Adma2Desc64) == 12u, "SDHCI v3.0 ADMA2 64-bit descriptor must be 12 bytes");

struct PhysSeg {
    uint64_t phys;
    uint32_t len;
};

/* Object layout: 0x200 bytes total (base IOBlockStorageDevice <= 0x100 bytes).
 * Each published card instance carries a generation at kCardGenOffset so callbacks on a
 * terminated IOBlockStorageDevice never touch a newly inserted card (from Pectin). */
inline constexpr uint32_t kInstanceSize = 0x200u;
inline constexpr uint32_t kCardGenOffset = 0x1F0u;

struct Controller {
    MmioRegion mmio;
    MmioRegion gio_aon;
    MmioRegion pinctrl_aon;
    IOLock *lock;

    /* Physically-backed DMA descriptor ring + 512 KiB data buffer */
    IOBufferMemoryDescriptor *desc_md;
    Adma2Desc64 *desc_va;
    uint64_t desc_pa;

    IOBufferMemoryDescriptor *dma_md;
    uint8_t *bounce;
    PhysSeg dma_segs[kMaxAdmaDescs];
    uint32_t dma_seg_count;

    uint64_t block_count;
    uint64_t capacity_bytes;
    uint32_t base_clock_hz;
    uint32_t active_mhz;
    uint32_t rca;
    bool sdhc;
    bool uhs_1v8;
    bool use_adma2;
    bool direct_read, direct_write; /* malum_sd_direct: DMA into the caller's buffer */
    bool has_cmd23;
    bool read_only;
    bool online;
    bool removable;
    bool card_present;
    bool card_changed;
    bool is_root_card;
    bool publish_deferred;
    bool hw_ready;     /* MMIO + DMA set up; the slot can be (re)initialized */
    bool cd_pulled_up; /* SD_CDET_N pull-up applied: the CD pin can be trusted */
    bool ejected;      /* software eject: slot powered off until the card is pulled */
    bool monitor_started;
    uint32_t next_gen;
    uint32_t active_gen; /* generation of the published instance, 0 = none */
    IOService *svc;
    const char *mode_name;
    sd::CardIdentity ident;
    uint32_t cid[4]; /* raw CMD2 response, for the Card Reader serial and date */
    uint8_t scr[8];  /* ACMD51 SCR, valid when has_scr */
    bool has_scr;

    /* Bus error recovery (sd_retune.hpp). speed_mode stays None during card init so the init
     * ladder keeps its own fallback; it is set once the final mode is chosen. */
    retune::Mode speed_mode;
    retune::Policy retune;
    bool retune_enabled;
    uint8_t g1_mask;   /* CMD6 group 1 support bits */
    uint8_t cur_lim;   /* CMD6 group 4 current limit chosen at init */
    uint32_t last_err; /* error status of the last failed transfer attempt */
    uint32_t retunes_total;
    uint32_t step_downs_total;
};

Controller g_ctl{};
DeviceInterrupt g_irq{}; /* sdio1's completion interrupt; until enable_interrupt() every wait polls */
CustomMetaClass g_meta{};
uint64_t *g_vptr = nullptr;
void update_reader_card(bool present) noexcept; /* Card Reader nodes, below */

inline uint32_t *instance_gen_ref(void *self) noexcept {
    return reinterpret_cast<uint32_t *>(static_cast<uint8_t *>(self) + kCardGenOffset);
}

inline bool is_active_instance(const void *self) noexcept {
    if (!self) return false;
    const uint32_t gen = __atomic_load_n(
        reinterpret_cast<const uint32_t *>(static_cast<const uint8_t *>(self) + kCardGenOffset),
        __ATOMIC_ACQUIRE);
    return gen != 0u && gen == __atomic_load_n(&g_ctl.active_gen, __ATOMIC_ACQUIRE);
}

/* Single-sample SD_CDET_N (active low), trusted only with the pull-up applied and pin 5 an input. */
inline bool cd_pin_trusted() noexcept {
    return g_ctl.gio_aon.valid() && g_ctl.cd_pulled_up && (g_ctl.gio_aon.rd32(kGioIoDir) & kPinCdetN) != 0u;
}
inline bool card_physically_present() noexcept {
    return cd_pin_trusted() && sd::cd_pin_present(g_ctl.gio_aon.rd32(kGioData));
}
inline bool card_physically_absent() noexcept {
    return cd_pin_trusted() && !sd::cd_pin_present(g_ctl.gio_aon.rd32(kGioData));
}

/* =========================================================================
 * Low-level BCM2712 GPIO / PHY / Clock / Command Helpers
 * ========================================================================= */
void gio_set_sd_rails(bool vcc_on, bool io_1v8) noexcept {
    if (!g_ctl.gio_aon.valid()) return;
    /* Configure pins 3 and 4 as outputs (IODIR bit = 0 means output on brcmstb-gpio) */
    (void)radio::update_pins(g_ctl.gio_aon, kGioIoDir, kPinIo1v8 | kPinVccEn, 0u);
    /* The activity LED's thread writes this register too. */
    (void)radio::update_pins(g_ctl.gio_aon, kGioData, kPinIo1v8 | kPinVccEn,
                             (io_1v8 ? kPinIo1v8 : 0u) | (vcc_on ? kPinVccEn : 0u));
}

void cfg_init_2712(uint32_t base_mhz) noexcept {
    /* Unlock BCM2712 Delay-Line PHY for clocks > 50 MHz (SDR50 / SDR104 200 MHz!) */
    uint32_t m50 = g_ctl.mmio.rd32(kCfgMax50MhzMode);
    m50 &= ~1u;
    m50 |= (1u << 31);
    g_ctl.mmio.wr32(kCfgMax50MhzMode, m50);

    /* Select SD pin timing (not eMMC) */
    uint32_t psel = g_ctl.mmio.rd32(kCfgSdPinSel);
    psel = (psel & ~3u) | 2u;
    g_ctl.mmio.wr32(kCfgSdPinSel, psel);

    /* Program CQ timer frequency */
    g_ctl.mmio.wr32(kCfgCqCapability, (3u << 12) | (base_mhz ? base_mhz : 200u));
}

bool reset_lines(uint32_t mask) noexcept {
    const uint32_t reg = g_ctl.mmio.rd32(kRegClockCtl);
    g_ctl.mmio.wr32(kRegClockCtl, (reg & 0x00FFFFFFu) | ((mask & 0x07u) << 24));
    for (uint32_t i = 0; i < 100000u; ++i) {
        if (((g_ctl.mmio.rd32(kRegClockCtl) >> 24) & mask) == 0u) return true;
        udelay(2u);
    }
    return false;
}

bool set_clock(uint32_t target_hz) noexcept {
    /* Keep timeout counter at max (0x0E) while gating SD clock off */
    g_ctl.mmio.wr32(kRegClockCtl, (0x0Eu << 16));
    udelay(50u);

    /* Ensure BCM2712 SD pin timing is active before changing clock */
    uint32_t psel = g_ctl.mmio.rd32(kCfgSdPinSel);
    g_ctl.mmio.wr32(kCfgSdPinSel, (psel & ~3u) | 2u);

    if (target_hz == 0u) return true;

    uint32_t div = 0u;
    if (g_ctl.base_clock_hz > target_hz) {
        div = (g_ctl.base_clock_hz + (2u * target_hz) - 1u) / (2u * target_hz);
        if (div == 0u) div = 1u;
        if (div > 1023u) div = 1023u;
    }

    const uint32_t clk = ((div & 0xFFu) << 8) | (((div >> 8) & 0x03u) << 6) | 0x01u;
    g_ctl.mmio.wr32(kRegClockCtl, (0x0Eu << 16) | clk);

    bool stable = false;
    for (uint32_t i = 0; i < 50000u; ++i) {
        if ((g_ctl.mmio.rd32(kRegClockCtl) & 0x02u) != 0u) {
            stable = true;
            break;
        }
        udelay(2u);
    }
    if (!stable) {
        klog("[MALUM-SDHCI] internal clock failed to stabilize (target=%u Hz)\n", target_hz);
        return false;
    }

    g_ctl.mmio.wr32(kRegClockCtl, (0x0Eu << 16) | clk | 0x04u);
    udelay(2000u);
    return true;
}

bool wait_inhibit(uint32_t mask, uint32_t timeout_ms) noexcept {
    const uint32_t iters = timeout_ms * 200u;
    for (uint32_t i = 0; i < iters; ++i) {
        if ((g_ctl.mmio.rd32(kRegPresent) & mask) == 0u) return true;
        if (i < 64u) __asm__ volatile("yield");
        else udelay(5u);
    }
    return false;
}

bool send_cmd(uint32_t cmd_idx, uint32_t arg, uint32_t resp_flags, uint32_t out_resp[4]) noexcept {
    uint32_t inhibit = 0x01u;
    if ((resp_flags & 0x03u) == 0x03u && cmd_idx != 12u) inhibit |= 0x02u;
    if (!wait_inhibit(inhibit, 500u)) {
        klog("[MALUM-SDHCI] CMD%u inhibit timeout (PSTATE=0x%08x)\n", cmd_idx, g_ctl.mmio.rd32(kRegPresent));
        return false;
    }

    g_ctl.mmio.wr32(kRegIntStatus, 0xFFFFFFFFu);
    g_ctl.mmio.wr32(kRegArg, arg);
    const uint32_t cmd_word = ((cmd_idx & 0x3Fu) << 8) | (resp_flags & 0xFFu);
    g_ctl.mmio.wr32(kRegXferCmd, cmd_word << 16);

    bool done = false;
    for (uint32_t i = 0; i < 200000u; ++i) {
        const uint32_t st = g_ctl.mmio.rd32(kRegIntStatus);
        if ((st & 0x8000u) != 0u) {
            g_ctl.mmio.wr32(kRegIntStatus, st);
            reset_lines(0x06u);
            return false;
        }
        if ((st & 0x01u) != 0u) {
            g_ctl.mmio.wr32(kRegIntStatus, 0x01u);
            done = true;
            break;
        }
        if (i < 256u) __asm__ volatile("yield");
        else udelay(2u);
    }
    if (!done) {
        reset_lines(0x06u);
        return false;
    }

    if ((resp_flags & 0x03u) == 0x03u) {
        for (uint32_t i = 0; i < 250000u; ++i) {
            const uint32_t st = g_ctl.mmio.rd32(kRegIntStatus);
            if ((st & 0x8000u) != 0u) {
                g_ctl.mmio.wr32(kRegIntStatus, st);
                reset_lines(0x06u);
                return false;
            }
            if ((st & 0x02u) != 0u) {
                g_ctl.mmio.wr32(kRegIntStatus, 0x02u);
                break;
            }
            udelay(2u);
        }
        wait_inhibit(0x02u, 500u);
    }

    if (out_resp) {
        out_resp[0] = g_ctl.mmio.rd32(kRegResp0 + 0x0u);
        out_resp[1] = g_ctl.mmio.rd32(kRegResp0 + 0x4u);
        out_resp[2] = g_ctl.mmio.rd32(kRegResp0 + 0x8u);
        out_resp[3] = g_ctl.mmio.rd32(kRegResp0 + 0xCu);
    }
    return true;
}

/* Generic small single-block PIO read (used for CMD6 64-byte status and ACMD51 8-byte SCR) */
bool read_small_pio(uint32_t cmd_idx, uint32_t arg, uint32_t nbytes, uint8_t *out) noexcept {
    if (!wait_inhibit(0x03u, 500u)) return false;
    g_ctl.mmio.wr32(kRegIntStatus, 0xFFFFFFFFu);
    g_ctl.mmio.wr32(kRegBlkSizeCnt, (1u << 16) | 0x7000u | (nbytes & 0x0FFFu));
    g_ctl.mmio.wr32(kRegArg, arg);
    g_ctl.mmio.wr32(kRegXferCmd, (((cmd_idx << 8) | 0x3Au) << 16) | 0x0010u);

    bool cmd_ok = false;
    for (uint32_t i = 0; i < 100000u; ++i) {
        const uint32_t st = g_ctl.mmio.rd32(kRegIntStatus);
        if ((st & 0x8000u) != 0u) {
            g_ctl.mmio.wr32(kRegIntStatus, st);
            reset_lines(0x06u);
            return false;
        }
        if ((st & 0x01u) != 0u) {
            g_ctl.mmio.wr32(kRegIntStatus, 0x01u);
            cmd_ok = true;
            break;
        }
        udelay(1u);
    }
    if (!cmd_ok) {
        reset_lines(0x06u);
        return false;
    }

    bool brr_ok = false;
    for (uint32_t i = 0; i < 100000u; ++i) {
        const uint32_t st = g_ctl.mmio.rd32(kRegIntStatus);
        if ((st & 0x8000u) != 0u) {
            g_ctl.mmio.wr32(kRegIntStatus, st);
            reset_lines(0x06u);
            return false;
        }
        if ((st & 0x20u) != 0u) {
            g_ctl.mmio.wr32(kRegIntStatus, 0x20u);
            brr_ok = true;
            break;
        }
        udelay(1u);
    }
    if (!brr_ok) {
        reset_lines(0x06u);
        return false;
    }

    auto *data_port = reinterpret_cast<volatile uint32_t *>(g_ctl.mmio.raw() + kRegDataPort);
    const uint32_t nwords = (nbytes + 3u) / 4u;
    auto *dst32 = reinterpret_cast<uint32_t *>(out);
    for (uint32_t w = 0; w < nwords; ++w) dst32[w] = *data_port;
    __asm__ volatile("dsb sy" ::: "memory");

    for (uint32_t i = 0; i < 100000u; ++i) {
        const uint32_t st = g_ctl.mmio.rd32(kRegIntStatus);
        if ((st & 0x02u) != 0u) {
            g_ctl.mmio.wr32(kRegIntStatus, 0x02u);
            break;
        }
        udelay(1u);
    }
    return true;
}

/* SD 3.01 CMD11 3.3V -> 1.8V signaling switch (uses gio_aon pin 3 = 1) */
bool switch_to_1v8_signaling() noexcept {
    uint32_t resp[4] = {};
    if (!send_cmd(11u, 0u, kResp48, resp)) return false;

    /* 1. Stop SDCLK and wait for DAT[3:0] (PSTATE bits [23:20]) to go LOW */
    uint32_t clk = g_ctl.mmio.rd32(kRegClockCtl);
    g_ctl.mmio.wr32(kRegClockCtl, clk & ~0x04u);

    bool dat_low = false;
    for (uint32_t i = 0; i < 5000u; ++i) {
        if (((g_ctl.mmio.rd32(kRegPresent) >> 20) & 0x0Fu) == 0u) {
            dat_low = true;
            break;
        }
        udelay(2u);
    }
    if (!dat_low) {
        klog("[MALUM-SDHCI] CMD11 DAT[3:0] stayed high (PSTATE=0x%08x)\n", g_ctl.mmio.rd32(kRegPresent));
        return false;
    }

    /* 2. Switch hardware 1.8V I/O regulator + SDHCI 1.8V Signaling Enable */
    gio_set_sd_rails(true, true);
    uint16_t hc2 = g_ctl.mmio.rd16(kRegHostCtl2_16);
    hc2 |= kHc2Sig1v8;
    g_ctl.mmio.wr16(kRegHostCtl2_16, hc2);
    udelay(6000u);  /* regulator-settling-time-us = 5000 + margin */

    if ((g_ctl.mmio.rd16(kRegHostCtl2_16) & kHc2Sig1v8) == 0u) {
        klog("[MALUM-SDHCI] HOST_CTL2 1.8V bit did not stick\n");
        return false;
    }

    /* 3. Re-enable SDCLK and wait >= 1 ms for DAT[3:0] to return HIGH */
    g_ctl.mmio.wr32(kRegClockCtl, clk | 0x04u);
    udelay(2000u);

    bool dat_high = false;
    for (uint32_t i = 0; i < 5000u; ++i) {
        if (((g_ctl.mmio.rd32(kRegPresent) >> 20) & 0x0Fu) == 0x0Fu) {
            dat_high = true;
            break;
        }
        udelay(2u);
    }
    if (!dat_high) {
        klog("[MALUM-SDHCI] CMD11 DAT[3:0] did not return high at 1.8V (PSTATE=0x%08x)\n",
             g_ctl.mmio.rd32(kRegPresent));
        return false;
    }
    return true;
}

/* SDHCI v3.0 Hardware CMD19 64-byte Sampling Clock Tuning (for SDR104 / SDR50) */
bool execute_tuning(uint32_t *out_loops) noexcept {
    if (!wait_inhibit(0x03u, 500u)) return false;

    uint16_t hc2 = g_ctl.mmio.rd16(kRegHostCtl2_16);
    hc2 |= kHc2ExecTune;
    g_ctl.mmio.wr16(kRegHostCtl2_16, hc2);

    uint32_t loops = 0;
    bool tuned = false;
    for (loops = 1u; loops <= 40u; ++loops) {
        g_ctl.mmio.wr32(kRegIntStatus, 0xFFFFFFFFu);
        g_ctl.mmio.wr32(kRegBlkSizeCnt, (1u << 16) | 0x7040u); /* 64-byte tuning block */
        g_ctl.mmio.wr32(kRegArg, 0u);
        g_ctl.mmio.wr32(kRegXferCmd, (((19u << 8) | 0x3Au) << 16) | 0x0010u);

        for (uint32_t i = 0; i < 50000u; ++i) {
            const uint32_t st = g_ctl.mmio.rd32(kRegIntStatus);
            if ((st & 0x20u) != 0u) {
                g_ctl.mmio.wr32(kRegIntStatus, st);
                break;
            }
            if ((st & 0x8000u) != 0u) {
                g_ctl.mmio.wr32(kRegIntStatus, st);
                break;
            }
            udelay(1u);
        }

        hc2 = g_ctl.mmio.rd16(kRegHostCtl2_16);
        if ((hc2 & kHc2ExecTune) == 0u) {
            tuned = ((hc2 & kHc2TunedClk) != 0u);
            break;
        }
    }

    g_ctl.mmio.wr32(kRegIntStatus, 0xFFFFFFFFu);
    reset_lines(0x06u);
    if (out_loops) *out_loops = loops;
    return tuned;
}

bool switch_cmd6_mode(uint32_t access_mode, uint32_t cur_limit) noexcept {
    uint8_t status[64]{};
    const uint32_t arg = 0x80FF0000u | ((cur_limit & 0xFu) << 12) | 0x0F00u | 0x00F0u | (access_mode & 0xFu);
    if (!read_small_pio(6u, arg, 64u, status)) return false;
    return ((status[16] & 0x0Fu) == (access_mode & 0x0Fu));
}

/* =========================================================================
 * Data Transfer Engines: 64-bit ADMA2 Scatter-Gather Direct DMA + PIO Fallback
 * ========================================================================= */
/* Transfer Complete or an error. For a write the controller reports it when the card stops signalling busy, so a
 * sleeping wait keeps the same promise as a polling one. */
inline constexpr uint32_t kIrqTransferDone = 0xFFFF0002u; /* Normal/Error Interrupt Signal Enable */
/* A request takes about 0.6 ms on average during start-up, so a short spin loses little. */
inline constexpr DeviceInterrupt::Limits kTransferWait = {20u, 10000u, 4000000u};

void sd_interrupt(OSObject *, void *, IOService *, int) noexcept {
    g_ctl.mmio.wr32(kRegIntSigEn, 0u); /* drops the level; the status stays for the waiting thread */
    (void)g_ctl.mmio.rd32(kRegIntSigEn);
    g_irq.signal();
}

bool wait_transfer(uint32_t &st) noexcept {
    return g_irq.until(
        kTransferWait, [&]() noexcept { return ((st = g_ctl.mmio.rd32(kRegIntStatus)) & 0x8002u) != 0u; },
        []() noexcept { g_ctl.mmio.wr32(kRegIntSigEn, kIrqTransferDone); },
        []() noexcept { g_ctl.mmio.wr32(kRegIntSigEn, 0u); });
}

bool transfer_adma2_once(uint64_t lba, uint32_t count, bool is_read, uint8_t *buf, const PhysSeg *segs,
                         uint32_t seg_count) noexcept {
    if (!g_ctl.use_adma2 || !g_ctl.desc_va || count == 0u || count > kMaxChunkSectors) return false;
    if (!wait_inhibit(0x03u, 1000u)) return false;

    const uint32_t total_bytes = count * 512u;
    /* Build 64-bit ADMA2 descriptor chain covering the buffer's physical segments */
    uint32_t rem = total_bytes;
    uint32_t desc_cnt = 0u;
    for (uint32_t s = 0; s < seg_count && rem > 0u; ++s) {
        uint64_t pa = segs[s].phys;
        uint32_t slen = segs[s].len;
        if (slen > rem) slen = rem;
        while (slen > 0u) {
            if (desc_cnt >= kMaxAdmaDescs) return false;
            const uint32_t piece = (slen > 65536u) ? 65536u : slen;
            Adma2Desc64 &d = g_ctl.desc_va[desc_cnt++];
            d.cmd = 0x0021u;  /* TRAN | VALID */
            d.len = (piece == 65536u) ? 0u : static_cast<uint16_t>(piece);
            d.addr_lo = static_cast<uint32_t>(pa & 0xFFFFFFFFULL);
            d.addr_hi = static_cast<uint32_t>(pa >> 32);
            pa += piece;
            slen -= piece;
            rem -= piece;
        }
    }
    if (rem != 0u || desc_cnt == 0u) return false;
    g_ctl.desc_va[desc_cnt - 1u].cmd |= 0x0002u;  /* END bit on final descriptor */

    /* Ensure descriptor table & data buffer are coherent with SDHCI DMA master */
    cpu_cache_clean_inv(g_ctl.desc_va, static_cast<size_t>(desc_cnt) * sizeof(Adma2Desc64));
    cpu_cache_clean_inv(buf, total_bytes);

    /* Select 64-bit ADMA2 in HOST_CTL1 bits [4:3] = 0b11 (0x18) */
    uint32_t hc1 = g_ctl.mmio.rd32(kRegHostCtl1);
    hc1 = (hc1 & ~0x18u) | 0x18u;
    g_ctl.mmio.wr32(kRegHostCtl1, hc1);

    g_ctl.mmio.wr32(kRegIntStatus, 0xFFFFFFFFu);
    g_ctl.mmio.wr32(kRegAdmaAddrLo, static_cast<uint32_t>(g_ctl.desc_pa & 0xFFFFFFFFULL));
    g_ctl.mmio.wr32(kRegAdmaAddrHi, static_cast<uint32_t>(g_ctl.desc_pa >> 32));
    g_ctl.mmio.wr32(kRegBlkSizeCnt, (count << 16) | 0x7200u);
    g_ctl.mmio.wr32(kRegArg, g_ctl.sdhc ? static_cast<uint32_t>(lba)
                                        : static_cast<uint32_t>(lba * 512ULL));

    uint32_t cmd_idx = 0;
    uint32_t xfer_mode = 0x0001u;  /* DMA_ENABLE */
    if (count == 1u) {
        cmd_idx = is_read ? 17u : 24u;
        if (is_read) xfer_mode |= 0x0010u;
    } else {
        cmd_idx = is_read ? 18u : 25u;
        xfer_mode |= 0x0022u | (is_read ? 0x0010u : 0x0000u); /* MULTI_BLK | BLK_CNT_EN */
        if (g_ctl.has_cmd23) {
            g_ctl.mmio.wr32(kRegSdmaArg2, count);
            xfer_mode |= 0x0008u;  /* Auto-CMD23: eliminates CMD12 stop stall! */
        } else {
            xfer_mode |= 0x0004u;  /* Auto-CMD12 */
        }
    }
    const uint32_t cmd_word = (cmd_idx << 8) | 0x3Au;
    g_ctl.mmio.wr32(kRegXferCmd, (cmd_word << 16) | xfer_mode);

    uint32_t st = 0u;
    if (!wait_transfer(st)) {
        g_ctl.last_err = retune::kErrDataTimeout; /* no completion: treat like a data timeout */
        return false;
    }
    if ((st & 0x8000u) != 0u) {
        const uint32_t aerr = g_ctl.mmio.rd32(kRegAdmaErr);
        const uint32_t cerr = g_ctl.mmio.rd32(kRegAutoCmdErr) & 0xFFFFu;
        g_ctl.mmio.wr32(kRegIntStatus, st);
        g_ctl.last_err = st;
        klog("[MALUM-SDHCI] ADMA2 err st=0x%08x admaErr=0x%x acmdErr=0x%x lba=%llu cnt=%u\n", st, aerr, cerr,
             static_cast<unsigned long long>(lba), count);
        return false;
    }
    g_ctl.mmio.wr32(kRegIntStatus, st);

    if (is_read) cpu_cache_clean_inv(buf, total_bytes);
    return true;
}

bool transfer_pio_once(uint64_t lba, uint32_t count, bool is_read, uint8_t *buf) noexcept {
    if (!wait_inhibit(0x03u, 1000u)) return false;

    /* Clear DMA select bits for PIO */
    uint32_t hc1 = g_ctl.mmio.rd32(kRegHostCtl1);
    g_ctl.mmio.wr32(kRegHostCtl1, hc1 & ~0x18u);

    g_ctl.mmio.wr32(kRegIntStatus, 0xFFFFFFFFu);
    g_ctl.mmio.wr32(kRegBlkSizeCnt, (count << 16) | 0x7200u);
    g_ctl.mmio.wr32(kRegArg, g_ctl.sdhc ? static_cast<uint32_t>(lba)
                                        : static_cast<uint32_t>(lba * 512ULL));

    uint32_t cmd_idx = 0;
    uint32_t xfer_mode = 0;
    if (count == 1u) {
        cmd_idx = is_read ? 17u : 24u;
        xfer_mode = is_read ? 0x0010u : 0x0000u;
    } else {
        cmd_idx = is_read ? 18u : 25u;
        xfer_mode = 0x0026u | (is_read ? 0x0010u : 0x0000u);
    }
    const uint32_t cmd_word = (cmd_idx << 8) | 0x3Au;
    g_ctl.mmio.wr32(kRegXferCmd, (cmd_word << 16) | xfer_mode);

    bool cmd_ok = false;
    for (uint32_t i = 0; i < 200000u; ++i) {
        const uint32_t st = g_ctl.mmio.rd32(kRegIntStatus);
        if ((st & 0x8000u) != 0u) {
            const uint32_t aerr = g_ctl.mmio.rd32(kRegAdmaErr);
            const uint32_t cerr = g_ctl.mmio.rd32(kRegAutoCmdErr) & 0xFFFFu;
            g_ctl.mmio.wr32(kRegIntStatus, st);
            g_ctl.last_err = st;
            klog("[MALUM-SDHCI] ADMA2 err st=0x%08x admaErr=0x%x acmdErr=0x%x lba=%llu cnt=%u\n", st, aerr,
                 cerr, static_cast<unsigned long long>(lba), count);
            return false;
        }
        if ((st & 0x01u) != 0u) {
            g_ctl.mmio.wr32(kRegIntStatus, 0x01u);
            cmd_ok = true;
            break;
        }
        if (i < 512u) __asm__ volatile("yield");
        else udelay(1u);
    }
    if (!cmd_ok) {
        g_ctl.last_err = retune::kErrCmdTimeout;
        return false;
    }

    auto *data_port = reinterpret_cast<volatile uint32_t *>(g_ctl.mmio.raw() + kRegDataPort);
    const uint32_t ready_bit = is_read ? 0x20u : 0x10u;

    for (uint32_t b = 0; b < count; ++b) {
        bool blk_ready = false;
        for (uint32_t i = 0; i < 400000u; ++i) {
            const uint32_t st = g_ctl.mmio.rd32(kRegIntStatus);
            if ((st & 0x8000u) != 0u) {
                g_ctl.mmio.wr32(kRegIntStatus, st);
                g_ctl.last_err = st;
                return false;
            }
            if ((st & ready_bit) != 0u) {
                g_ctl.mmio.wr32(kRegIntStatus, ready_bit);
                blk_ready = true;
                break;
            }
            if (i < 2048u) __asm__ volatile("yield");
            else udelay(1u);
        }
        if (!blk_ready) {
            g_ctl.last_err = retune::kErrDataTimeout;
            return false;
        }

        auto *words = reinterpret_cast<uint32_t *>(buf + static_cast<size_t>(b) * 512u);
        if (is_read) {
            for (uint32_t w = 0; w < 128u; ++w) words[w] = *data_port;
        } else {
            for (uint32_t w = 0; w < 128u; ++w) *data_port = words[w];
        }
        __asm__ volatile("dsb sy" ::: "memory");
    }

    bool xfer_ok = false;
    for (uint32_t i = 0; i < 500000u; ++i) {
        const uint32_t st = g_ctl.mmio.rd32(kRegIntStatus);
        if ((st & 0x8000u) != 0u) {
            const uint32_t aerr = g_ctl.mmio.rd32(kRegAdmaErr);
            const uint32_t cerr = g_ctl.mmio.rd32(kRegAutoCmdErr) & 0xFFFFu;
            g_ctl.mmio.wr32(kRegIntStatus, st);
            g_ctl.last_err = st;
            klog("[MALUM-SDHCI] ADMA2 err st=0x%08x admaErr=0x%x acmdErr=0x%x lba=%llu cnt=%u\n", st, aerr,
                 cerr, static_cast<unsigned long long>(lba), count);
            return false;
        }
        if ((st & 0x02u) != 0u) {
            g_ctl.mmio.wr32(kRegIntStatus, 0x02u);
            xfer_ok = true;
            break;
        }
        if (i < 512u) __asm__ volatile("yield");
        else udelay(1u);
    }
    if (!xfer_ok) {
        g_ctl.last_err = retune::kErrDataTimeout;
        return false;
    }
    return true;
}

enum class CardState : uint8_t {
    Ready,
    Busy,
    Lost, /* no answer, or it still waits for data or a stop */
};

/* CMD13 until the card is back in the transfer state. Reading the error bits clears them, so status collects
 * them from every answer. The specification allows 500 ms of busy (section 4.6.2.2). */
CardState wait_card(uint32_t &status) noexcept {
    const uint64_t start = now_usec();
    for (uint32_t polls = 0u;; ++polls) {
        uint32_t r[4] = {};
        if (!send_cmd(13u, g_ctl.rca, kResp48, r)) return CardState::Lost;
        status |= r[0];
        if (card::is_ready(r[0])) return CardState::Ready;
        const bool busy = card::is_busy(r[0]);
        if (now_usec() - start >= (busy ? 1000000u : 1000u)) return busy ? CardState::Busy : CardState::Lost;
        udelay(polls < 64u ? 5u : 200u);
    }
}

/* The controller found no bus error. Now the card: its answer to the data command, to the controller's own stop
 * (auto_stop), and after a write to CMD13. status returns the errors, last_err stays 0 for them. */
bool card_confirms(bool is_read, bool auto_stop, uint32_t ignored, uint32_t &status) noexcept {
    status = g_ctl.mmio.rd32(kRegResp0) & card::kErrors;
    if (is_read && !auto_stop && !ignored) return status == 0u;

    if (!is_read && !wait_inhibit(0x02u, 1000u)) {
        klog("[MALUM-SDHCI] card still busy 1 s after a write\n");
        return false;
    }
    uint32_t later = 0u;
    const CardState state = wait_card(later);
    /* The controller sends CMD13 after its stop, so the stop's answer is there now, in the upper word. */
    if (auto_stop) later |= g_ctl.mmio.rd32(kRegResp0 + 0xCu) & card::kErrors;
    status |= later & (card::kErrors | card::kPreviousCommand) & ~ignored;
    if (state == CardState::Lost) g_ctl.last_err = retune::kErrCmdTimeout;
    return state == CardState::Ready && status == 0u;
}

/* =========================================================================
 * Bus error recovery: re-tune, then step the bus speed down (sd_retune.hpp)
 * ========================================================================= */
const char *mode_label(retune::Mode m) noexcept {
    switch (m) {
    case retune::Mode::Sdr104:
        return "UHS-SDR104";
    case retune::Mode::Sdr50:
        return "UHS-SDR50";
    case retune::Mode::Ddr50:
        return "UHS-DDR50";
    case retune::Mode::Hs:
        return g_ctl.uhs_1v8 ? "UHS-SDR25" : "HS-50";
    default:
        return "DS-25";
    }
}

void publish_bus_state() noexcept {
    if (!g_ctl.svc) return;
    kpi_IORegistryEntry_setPropStr(g_ctl.svc, "BusMode", g_ctl.mode_name);
    kpi_IORegistryEntry_setPropU64(g_ctl.svc, "BusRetunes", g_ctl.retunes_total, 32u);
    kpi_IORegistryEntry_setPropU64(g_ctl.svc, "BusSpeedStepDowns", g_ctl.step_downs_total, 32u);
}

/* Re-run CMD19 tuning at the current speed. Clearing Sampling Clock Select first resets the
 * tuning circuit (SDHCI 3.00 Host Control 2), so the search starts fresh rather than from the
 * phase that just failed. The card stays in transfer state; CMD19 is legal there. */
bool retune_bus() noexcept {
    const uint16_t hc2 = g_ctl.mmio.rd16(kRegHostCtl2_16);
    g_ctl.mmio.wr16(kRegHostCtl2_16, static_cast<uint16_t>(hc2 & ~kHc2TunedClk));
    uint32_t loops = 0u;
    const bool tuned = execute_tuning(&loops);
    ++g_ctl.retunes_total;
    klog("[MALUM-SDHCI] re-tune #%u at %s after err=0x%08x: %s (loops=%u)\n", g_ctl.retunes_total,
         g_ctl.mode_name, g_ctl.last_err, tuned ? "locked" : "FAILED", loops);
    return tuned;
}

/* Switch the selected card and the host to one slower mode. The clock drops to 25 MHz first so
 * the CMD6 status read is not itself hit by the errors we are escaping. */
bool apply_speed_mode(retune::Mode m) noexcept {
    uint32_t access = 1u; /* CMD6 group 1 function: 1 HS/SDR25, 2 SDR50, 4 DDR50 */
    uint32_t hz = 50000000u;
    uint16_t uhs = g_ctl.uhs_1v8 ? kHc2UhsSdr25 : uint16_t{0u};
    if (m == retune::Mode::Sdr50) {
        access = 2u;
        hz = 100000000u;
        uhs = kHc2UhsSdr50;
    } else if (m == retune::Mode::Ddr50) {
        access = 4u;
        uhs = kHc2UhsDdr50;
    } else if (m != retune::Mode::Hs) {
        return false;
    }
    set_clock(25000000u);
    if (!switch_cmd6_mode(access, m == retune::Mode::Hs ? 0u : g_ctl.cur_lim)) return false;
    const uint16_t hc2 = g_ctl.mmio.rd16(kRegHostCtl2_16) & ~(kHc2UhsMask | kHc2TunedClk);
    g_ctl.mmio.wr16(kRegHostCtl2_16, static_cast<uint16_t>(hc2 | uhs));
    if (!set_clock(hz)) return false;
    if (retune::is_tuned(m) && !execute_tuning(nullptr)) return false;
    g_ctl.speed_mode = m;
    g_ctl.mode_name = mode_label(m);
    g_ctl.active_mhz = hz / 1000000u;
    return true;
}

void step_down_bus() noexcept {
    const char *from = g_ctl.mode_name;
    for (auto m = retune::next_lower(g_ctl.speed_mode, g_ctl.g1_mask); m != retune::Mode::None;
         m = retune::next_lower(m, g_ctl.g1_mask)) {
        if (apply_speed_mode(m)) {
            ++g_ctl.step_downs_total;
            klog("[MALUM-SDHCI] bus speed step-down %s -> %s (%u MHz) after repeated errors\n", from,
                 g_ctl.mode_name, g_ctl.active_mhz);
            publish_bus_state();
            return;
        }
        klog("[MALUM-SDHCI] step-down to %s failed, trying the next one\n", mode_label(m));
    }
    /* Nothing switched: keep the card's current function at 25 MHz, which every mode tolerates. */
    set_clock(25000000u);
    g_ctl.speed_mode = retune::Mode::None;
    g_ctl.mode_name = "DS-25";
    g_ctl.active_mhz = 25u;
    ++g_ctl.step_downs_total;
    klog("[MALUM-SDHCI] bus speed step-down %s -> 25 MHz fallback (no CMD6 switch succeeded)\n", from);
    publish_bus_state();
}

/* Returns true when the bus changed speed, so the caller may grant extra attempts. */
bool recover_bus(uint32_t err) noexcept {
    auto action = g_ctl.retune.on_error(g_ctl.speed_mode, g_ctl.g1_mask, err);
    if (action == retune::Action::Retune) {
        action = g_ctl.retune.after_retune(retune_bus());
        if (action == retune::Action::None) publish_bus_state();
    }
    if (action != retune::Action::StepDown) return false;
    step_down_bus();
    return true;
}

/* The data line does not come out of its reset, so the DMA engine could still write into memory. Reset the
 * whole controller. If that does not answer either, cut the card's power: then no more data arrives. The card
 * stays offline until the restart. */
void stop_card() noexcept {
    const bool reset = reset_lines(0x01u);
    if (!reset) {
        gio_set_sd_rails(false, false);
        udelay(25000u);
    }
    g_ctl.online = false;
    klog("[MALUM-SDHCI] ERROR: the data line does not reset; card offline (%s)\n",
         reset ? "controller reset" : "power off");
}

/* buf is the bounce buffer, any CPU buffer (programmed I/O only), or, with segs, the kernel mapping of a
 * caller's buffer that ADMA2 reaches directly. Every retry path works on all three. */
bool transfer(uint64_t lba, uint32_t count, bool is_read, uint8_t *buf, const PhysSeg *segs = nullptr,
              uint32_t seg_count = 0u) noexcept {
    if (buf == g_ctl.bounce) {
        segs = g_ctl.dma_segs;
        seg_count = g_ctl.dma_seg_count;
    }
    const bool can_adma = g_ctl.use_adma2 && segs != nullptr;
    /* Three attempts as before (the last one PIO); each speed step-down earns two more, and the
     * ladder has at most three steps, so the loop stays bounded. */
    uint32_t max_attempts = 3u;
    const uint32_t ignored = card::ignored(is_read, lba, count, g_ctl.block_count);
    CardState state = CardState::Ready;
    uint32_t status = 0u;
    for (uint32_t attempt = 0; attempt < max_attempts; ++attempt) {
        g_ctl.last_err = 0u;
        /* A busy card doesn't answer a data command, which would look like a bus error. */
        if (state == CardState::Busy && (state = wait_card(status)) == CardState::Busy) continue;

        const bool adma = can_adma && attempt + 1u < max_attempts;
        const bool auto_stop = count > 1u && !(adma && g_ctl.has_cmd23);
        status = 0u;
        const bool moved = adma ? transfer_adma2_once(lba, count, is_read, buf, segs, seg_count)
                                : transfer_pio_once(lba, count, is_read, buf);
        if (moved && card_confirms(is_read, auto_stop, ignored, status)) {
            g_ctl.retune.on_success();
            return true;
        }
        /* A card that refuses the command says so in its answer, and then the data never comes. */
        if (!moved && retune::was_answered(g_ctl.last_err)) status = g_ctl.mmio.rd32(kRegResp0);
        reset_lines(0x06u);
        /* A single block can be left open too. A card with nothing to stop doesn't answer. */
        uint32_t r[4];
        if (send_cmd(12u, 0u, kResp48Busy, r)) status |= r[0];
        udelay(1000u);
        /* Also clears what the card still has to report, or the next attempt would get the blame for it. */
        state = wait_card(status);
        status &= card::kErrors & ~ignored;
        if (status != 0u || state == CardState::Busy) {
            klog("[MALUM-SDHCI] card error: status=0x%08x busy=%d lba=%llu cnt=%u rd=%d\n", status,
                 state == CardState::Busy ? 1 : 0, static_cast<unsigned long long>(lba), count,
                 is_read ? 1 : 0);
            /* That also explains a timeout. A slower bus wouldn't help. */
            if (retune::is_only_timeout(g_ctl.last_err)) g_ctl.last_err = 0u;
        }
        if (g_ctl.retune_enabled && recover_bus(g_ctl.last_err)) max_attempts += 2u;
    }
    klog("[MALUM-SDHCI] transfer failed after %u attempts (lba=%llu cnt=%u rd=%d adma=%d mode=%s "
         "card=0x%08x)\n",
         max_attempts, static_cast<unsigned long long>(lba), count, is_read ? 1 : 0, can_adma ? 1 : 0,
         g_ctl.mode_name, status & card::kErrors);
    /* The caller gives its pages back once the request has completed. */
    if (can_adma && segs != g_ctl.dma_segs && !reset_lines(0x06u)) stop_card();
    return false;
}

/* =========================================================================
 * Card Initialization: UHS-I SDR104 (200 MHz) + Tuning + Safe Fallback
 * ========================================================================= */
/* Whether reads are right in the bus mode just set. The controller checks the CRC of every block, and reading twice
 * catches what a CRC misses. What the card holds doesn't matter: a blank one has no partition table to look for. */
bool bus_reads_right() noexcept {
    constexpr uint32_t kBlocksRead = 34u;
    uint64_t sums[2];
    for (uint64_t &sum : sums) {
        if (!transfer(0ULL, kBlocksRead, true, g_ctl.bounce)) return false;
        const uint64_t *words = reinterpret_cast<const uint64_t *>(g_ctl.bounce);
        sum = 0xCBF29CE484222325ULL;
        for (uint32_t i = 0; i < kBlocksRead * kBlockSize / sizeof(*words); ++i)
            sum = (sum ^ words[i]) * 0x100000001B3ULL;
    }
    return sums[0] == sums[1];
}

bool init_card_pass(bool allow_uhs_1v8) noexcept {
    const uint32_t cap0 = g_ctl.mmio.rd32(kRegCap0);
    const uint32_t cap1 = g_ctl.mmio.rd32(kRegCap1);
    const uint32_t pstate0 = g_ctl.mmio.rd32(kRegPresent);
    if (allow_uhs_1v8) {
        klog("[MALUM-SDHCI] CAP0=0x%08x CAP1=0x%08x PSTATE=0x%08x\n", cap0, cap1, pstate0);
    }

    uint32_t base_mhz = (cap0 >> 8) & 0xFFu;
    if (base_mhz == 0u) base_mhz = 200u;
    g_ctl.base_clock_hz = base_mhz * 1000000u;
    g_ctl.uhs_1v8 = false;
    g_ctl.has_cmd23 = false;
    g_ctl.mode_name = "HS-50";
    /* No bus recovery while init probes speeds; it has its own fallback. */
    g_ctl.speed_mode = retune::Mode::None;
    g_ctl.retune.on_success();
    g_ctl.g1_mask = 0u;
    g_ctl.cur_lim = 0u;
    retune::Mode final_mode = retune::Mode::None;

    /* Configure BCM2712 Delay-Line PHY before card init */
    cfg_init_2712(base_mhz);

    /* Clean hardware power-cycle of microSD VCC & 1.8V rail via gio_aon */
    g_ctl.mmio.wr32(kRegHostCtl1, 0u);
    g_ctl.mmio.wr16(kRegHostCtl2_16, 0u);
    gio_set_sd_rails(false, false);
    udelay(25000u);
    gio_set_sd_rails(true, false);
    udelay(25000u);

    if (!reset_lines(0x01u)) {
        klog("[MALUM-SDHCI] SW_RESET_ALL failed\n");
        return false;
    }

    g_ctl.mmio.wr16(kRegHostCtl2_16, 0u);
    g_ctl.mmio.wr32(kRegHostCtl1, 0x00000F00u);  /* 3.3V | Bus Power ON */
    udelay(15000u);

    g_ctl.mmio.wr32(kRegIntStsEn, 0xFFFFFFFFu);
    g_ctl.mmio.wr32(kRegIntSigEn, 0u);
    g_ctl.mmio.wr32(kRegIntStatus, 0xFFFFFFFFu);

    if (!set_clock(400000u)) return false;

    uint32_t resp[4] = {};
    if (!send_cmd(0u, 0u, kRespNone, nullptr)) {
        klog("[MALUM-SDHCI] CMD0 failed\n");
        return false;
    }
    udelay(2000u);

    const bool v2 = send_cmd(8u, 0x000001AAu, kResp48, resp) && ((resp[0] & 0xFFFu) == 0x1AAu);
    /* Request HCS (SDHC/SDXC), XPC (Max Performance power budget), and S18R (1.8V UHS-I!) */
    uint32_t acmd41_arg = 0x00FF8000u;
    if (v2) {
        acmd41_arg |= 0x40000000u | 0x10000000u;
        if (allow_uhs_1v8) acmd41_arg |= 0x01000000u;  /* S18R */
    }

    uint32_t ocr = 0;
    bool ready = false;
    for (uint32_t attempt = 0; attempt < 500u; ++attempt) {
        if (!send_cmd(55u, 0u, kResp48, resp)) {
            udelay(2000u);
            continue;
        }
        if (send_cmd(41u, acmd41_arg, kResp48NoCrc, resp)) {
            ocr = resp[0];
            if ((ocr & 0x80000000u) != 0u) {
                ready = true;
                break;
            }
        }
        udelay(2000u);
    }
    if (!ready) {
        klog("[MALUM-SDHCI] ACMD41 timeout (v2=%d ocr=0x%08x)\n", v2 ? 1 : 0, ocr);
        return false;
    }
    g_ctl.sdhc = ((ocr & 0x40000000u) != 0u);

    /* Execute SD 3.01 CMD11 1.8V voltage switch if card accepted S18A */
    if (allow_uhs_1v8 && ((ocr & 0x01000000u) != 0u)) {
        if (switch_to_1v8_signaling()) {
            g_ctl.uhs_1v8 = true;
            klog("[MALUM-SDHCI] CMD11 1.8V UHS-I signaling switch OK! (ocr=0x%08x)\n", ocr);
        } else {
            klog("[MALUM-SDHCI] CMD11 1.8V switch failed -> retrying clean 3.3V init\n");
            return false;
        }
    }

    if (!send_cmd(2u, 0u, kResp136, resp)) {
        klog("[MALUM-SDHCI] CMD2 failed\n");
        return false;
    }
    const uint32_t cid_resp[4] = {resp[0], resp[1], resp[2], resp[3]};
    const uint32_t cid3 = cid_resp[3];
    const uint32_t cid2 = cid_resp[2];
    g_ctl.ident = sd::decode_sdhci_cid(cid_resp, g_ctl.sdhc);
    for (uint32_t i = 0; i < 4u; ++i)
        g_ctl.cid[i] = cid_resp[i];
    g_ctl.has_scr = false;

    if (!send_cmd(3u, 0u, kResp48, resp)) {
        klog("[MALUM-SDHCI] CMD3 failed\n");
        return false;
    }
    g_ctl.rca = resp[0] & 0xFFFF0000u;

    if (!send_cmd(9u, g_ctl.rca, kResp136, resp)) {
        klog("[MALUM-SDHCI] CMD9 failed\n");
        return false;
    }
    const uint32_t csd_ver = (resp[3] >> 22) & 0x3u;
    if (csd_ver == 1u) {
        const uint64_t c_size = static_cast<uint64_t>((resp[1] >> 8) & 0x3FFFFFu);
        g_ctl.block_count = (c_size + 1ULL) * 1024ULL;
        g_ctl.capacity_bytes = g_ctl.block_count * kBlockSize;
    } else {
        const uint32_t read_bl_len = (resp[2] >> 8) & 0xFu;
        const uint32_t c_size = ((resp[2] & 0x03u) << 10) | ((resp[1] >> 22) & 0x3FFu);
        const uint32_t c_size_mult = (resp[1] >> 7) & 0x7u;
        g_ctl.capacity_bytes =
            (static_cast<uint64_t>(c_size + 1u) << (c_size_mult + 2u)) << read_bl_len;
        g_ctl.block_count = g_ctl.capacity_bytes / kBlockSize;
    }

    if (!send_cmd(7u, g_ctl.rca, kResp48Busy, resp)) {
        klog("[MALUM-SDHCI] CMD7 failed\n");
        return false;
    }

    /* Switch to 4-bit bus */
    if (send_cmd(55u, g_ctl.rca, kResp48, resp) && send_cmd(6u, 2u, kResp48, resp)) {
        g_ctl.mmio.wr32(kRegHostCtl1, 0x00000F02u);  /* 3.3V ON | 4-bit bus */
    }
    if (!g_ctl.sdhc) send_cmd(16u, 512u, kResp48, resp);

    /* Read 8-byte SCR via ACMD51 to check CMD23 (SET_BLOCK_COUNT) support */
    uint8_t scr[8]{};
    if (send_cmd(55u, g_ctl.rca, kResp48, resp) && read_small_pio(51u, 0u, 8u, scr)) {
        /* SCR[33] = byte 3 bit 1 -> SET_BLOCK_COUNT (CMD23) supported */
        g_ctl.has_cmd23 = ((scr[3] & 0x02u) != 0u);
        for (uint32_t i = 0; i < 8u; ++i)
            g_ctl.scr[i] = scr[i];
        g_ctl.has_scr = true;
        klog("[MALUM-SDHCI] SCR=%02x%02x%02x%02x cmd23=%d\n", scr[0], scr[1], scr[2], scr[3],
             g_ctl.has_cmd23 ? 1 : 0);
    }

    /* Switch to fastest supported bus speed mode */
    uint32_t target_mhz = 50u;
    int max_mhz_arg = 200;
    kpi_PE_parse_boot_argn("malum_sdhci_mhz", &max_mhz_arg, sizeof(max_mhz_arg));
    if (max_mhz_arg < 1 || max_mhz_arg > 200) max_mhz_arg = 200;

    bool mode_set = false;
    if (g_ctl.uhs_1v8 && max_mhz_arg >= 50) {
        /* Query card CMD6 supported Access Modes (Group 1 = byte 13) & Current Limits (Group 4 = byte 7) */
        uint8_t sw_cap[64]{};
        uint8_t g1_mask = 0x03u;
        uint8_t g4_mask = 0x01u;
        if (read_small_pio(6u, 0x00FFFFFFu, 64u, sw_cap)) {
            g1_mask = sw_cap[13];
            g4_mask = sw_cap[7];
            klog("[MALUM-SDHCI] CMD6 caps: access_g1=0x%02x curlim_g4=0x%02x\n", g1_mask, g4_mask);
        }
        uint32_t cur_lim = 0u; /* 200 mA */
        if ((g4_mask & (1u << 3)) != 0u) cur_lim = 3u;       /* 800 mA */
        else if ((g4_mask & (1u << 2)) != 0u) cur_lim = 2u;  /* 600 mA */
        else if ((g4_mask & (1u << 1)) != 0u) cur_lim = 1u;  /* 400 mA */
        g_ctl.g1_mask = g1_mask;
        g_ctl.cur_lim = static_cast<uint8_t>(cur_lim);

        /* Try UHS-I SDR104 (200 MHz!) first */
        if (!mode_set && max_mhz_arg >= 200 && ((g1_mask & (1u << 3)) != 0u) &&
            switch_cmd6_mode(3u, cur_lim)) {
            uint16_t hc2 = (g_ctl.mmio.rd16(kRegHostCtl2_16) & ~kHc2UhsMask) | kHc2UhsSdr104;
            g_ctl.mmio.wr16(kRegHostCtl2_16, hc2);
            g_ctl.mmio.wr32(kRegHostCtl1, g_ctl.mmio.rd32(kRegHostCtl1) | 0x04u);
            if (set_clock(200000000u)) {
                uint32_t tloops = 0;
                const bool tuned = execute_tuning(&tloops);
                if (tuned && bus_reads_right()) {
                    target_mhz = 200u;
                    g_ctl.mode_name = "UHS-SDR104";
                    final_mode = retune::Mode::Sdr104;
                    mode_set = true;
                    klog("[MALUM-SDHCI] SDR104 200MHz TUNED & VERIFIED! (loops=%u HC2=0x%04x curLim=%u)\n",
                         tloops, g_ctl.mmio.rd16(kRegHostCtl2_16), cur_lim);
                } else {
                    klog("[MALUM-SDHCI] SDR104 tuning/verify failed (tuned=%d loops=%u) -> trying SDR50\n",
                         tuned ? 1 : 0, tloops);
                    set_clock(25000000u);
                }
            }
        }

        /* Fallback 1: UHS-I SDR50 (100 MHz) */
        if (!mode_set && max_mhz_arg >= 100 && ((g1_mask & (1u << 2)) != 0u) &&
            switch_cmd6_mode(2u, cur_lim)) {
            uint16_t hc2 = (g_ctl.mmio.rd16(kRegHostCtl2_16) & ~(kHc2UhsMask | kHc2TunedClk)) | kHc2UhsSdr50;
            g_ctl.mmio.wr16(kRegHostCtl2_16, hc2);
            g_ctl.mmio.wr32(kRegHostCtl1, g_ctl.mmio.rd32(kRegHostCtl1) | 0x04u);
            if (set_clock(100000000u)) {
                uint32_t tloops = 0;
                const bool tuned = execute_tuning(&tloops);
                if (tuned && bus_reads_right()) {
                    target_mhz = 100u;
                    g_ctl.mode_name = "UHS-SDR50";
                    final_mode = retune::Mode::Sdr50;
                    mode_set = true;
                    klog("[MALUM-SDHCI] SDR50 100MHz TUNED & VERIFIED! (loops=%u HC2=0x%04x)\n", tloops,
                         g_ctl.mmio.rd16(kRegHostCtl2_16));
                } else {
                    set_clock(25000000u);
                }
            }
        }

        /* Fallback 2: UHS-I DDR50 (50 MHz DDR = 50 MB/s) */
        if (!mode_set && ((g1_mask & (1u << 4)) != 0u) && switch_cmd6_mode(4u, cur_lim)) {
            uint16_t hc2 = (g_ctl.mmio.rd16(kRegHostCtl2_16) & ~(kHc2UhsMask | kHc2TunedClk)) | kHc2UhsDdr50;
            g_ctl.mmio.wr16(kRegHostCtl2_16, hc2);
            g_ctl.mmio.wr32(kRegHostCtl1, g_ctl.mmio.rd32(kRegHostCtl1) | 0x04u);
            if (set_clock(50000000u) && bus_reads_right()) {
                target_mhz = 50u;
                g_ctl.mode_name = "UHS-DDR50";
                final_mode = retune::Mode::Ddr50;
                mode_set = true;
            }
        }
    }

    if (!mode_set) {
        target_mhz = (max_mhz_arg >= 50) ? 50u : static_cast<uint32_t>(max_mhz_arg);
        if (target_mhz > 25u) {
            if (switch_cmd6_mode(1u, 0u)) {
                g_ctl.mmio.wr32(kRegHostCtl1, g_ctl.mmio.rd32(kRegHostCtl1) | 0x04u);
                if (g_ctl.uhs_1v8) {
                    uint16_t hc2 = (g_ctl.mmio.rd16(kRegHostCtl2_16) & ~(kHc2UhsMask | kHc2TunedClk)) | kHc2UhsSdr25;
                    g_ctl.mmio.wr16(kRegHostCtl2_16, hc2);
                }
                g_ctl.mode_name = g_ctl.uhs_1v8 ? "UHS-SDR25" : "HS-50";
                final_mode = retune::Mode::Hs;
            } else {
                target_mhz = 25u;
                g_ctl.mode_name = "DS-25";
            }
        } else {
            g_ctl.mode_name = "DS-25";
        }
        if (!set_clock(target_mhz * 1000000u)) return false;
    }

    g_ctl.active_mhz = target_mhz;
    /* Bus error recovery from here on. malum_sd_retune=0 keeps the earlier behaviour: three
     * attempts with a line reset in between and no re-tune or speed change. */
    uint32_t retune_arg = 1u;
    kpi_PE_parse_boot_argn("malum_sd_retune", &retune_arg, sizeof(retune_arg));
    g_ctl.retune_enabled = retune_arg != 0u;
    g_ctl.speed_mode = final_mode;

    /* Default to read-only protection unless explicit malum_sdhci_rw=1 is passed. */
    g_ctl.read_only = true;
    int rw_arg = 0;
    if (kpi_PE_parse_boot_argn("malum_sdhci_rw", &rw_arg, sizeof(rw_arg)) && rw_arg == 1) {
        g_ctl.read_only = false;
    }

    /* Optional 8 MiB sequential read self-benchmark (16 x 512 KiB ADMA2 bursts); opt in with malum_sd_bench=1. */
    uint32_t mbps = 0u;
    int bench_arg = 0;
    const bool bench_present = kpi_PE_parse_boot_argn("malum_sd_bench", &bench_arg, sizeof(bench_arg));
    if (sd::bench_enabled(bench_present, bench_arg) && g_ctl.block_count >= 16384ULL) {
        const uint64_t t0 = now_usec();
        bool bench_ok = true;
        uint32_t failed_burst = 0u;
        for (uint32_t i = 0; i < 16u; ++i) {
            if (!transfer(static_cast<uint64_t>(i) * kMaxChunkSectors, kMaxChunkSectors, true, g_ctl.bounce)) {
                bench_ok = false;
                failed_burst = i;
                break;
            }
        }
        const uint64_t dt = now_usec() - t0;
        if (bench_ok && dt > 0ULL) {
            /* 8 MiB = 8,388,608 bytes; MB/s = (8388608 / dt_us) */
            mbps = static_cast<uint32_t>((8ULL * 1000000ULL) / dt);
        } else if (!bench_ok) {
            klog("[MALUM-SDHCI] 8 MiB boot benchmark failed at burst %u/16\n", failed_burst);
        }
    }

    klog("[MALUM-SDHCI] ONLINE! mode=%s clk=%uMHz dma=%s cmd23=%d bench=%uMB/s RCA=0x%04x "
         "SDHC=%d CSDv%u CID=%08x:%08x ro=%d sectors=%llu (%llu MiB)\n",
         g_ctl.mode_name, g_ctl.active_mhz, g_ctl.use_adma2 ? "ADMA2-64" : "PIO", g_ctl.has_cmd23 ? 1 : 0,
         mbps, g_ctl.rca >> 16, g_ctl.sdhc ? 1 : 0, csd_ver + 1u, cid3, cid2, g_ctl.read_only ? 1 : 0,
         static_cast<unsigned long long>(g_ctl.block_count),
         static_cast<unsigned long long>(g_ctl.capacity_bytes / (1024ULL * 1024ULL)));
    return true;
}

bool init_card() noexcept {
    int no_uhs = 0;
    kpi_PE_parse_boot_argn("malum_sdhci_no_uhs", &no_uhs, sizeof(no_uhs));
    if (!no_uhs) {
        if (init_card_pass(true)) return true;
        klog("[MALUM-SDHCI] UHS-I init pass failed -> falling back to 3.3V High-Speed\n");
    }
    return init_card_pass(false);
}

/* Cut the slot's clock and rails (eject, removal, failed hot-plug init). */
void power_off_slot_locked() noexcept {
    if (!g_ctl.mmio.valid()) return;
    (void)set_clock(0u);
    g_ctl.mmio.wr32(kRegHostCtl1, 0u);
    g_ctl.mmio.wr16(kRegHostCtl2_16, 0u);
    gio_set_sd_rails(false, false);
}

/* Route aon_gpio5 to sd_card_g with its pull-up, as the Pi 5 DT asks (emmc_aon_cd_pins). Without
 * it an empty slot floats low and reads "inserted". Returns true when the pull-up is in place. */
bool configure_cd_pin() noexcept {
    const uint32_t rev = mbox::board_revision();
    const uint32_t type = (rev >> 4) & 0xFFu;
    if ((rev & (1u << 23)) == 0u || type < 0x17u || type > 0x1Au) {
        klog("[MALUM-SDHCI] CD pinconf: board rev 0x%06x is not a Pi 5 -> AON pinctrl left as is\n", rev);
        return false;
    }
    if (!g_ctl.pinctrl_aon.valid() && !g_ctl.pinctrl_aon.map(kPinctrlAonPhys, 0x20u)) return false;
    const AonCdLayout &l = board::is_bcm2712_d0(rev) ? kAonCdD0 : kAonCdC0;
    const uint32_t mux0 = g_ctl.pinctrl_aon.rd32(kAon5MuxWord * 4u);
    const uint32_t pad0 = g_ctl.pinctrl_aon.rd32(l.pull_word * 4u);
    g_ctl.pinctrl_aon.wr32(l.pull_word * 4u, (pad0 & ~(0x3u << l.pull_shift)) | (kPullUp << l.pull_shift));
    g_ctl.pinctrl_aon.wr32(kAon5MuxWord * 4u,
                           (mux0 & ~(0xFu << kAon5MuxShift)) | (l.fsel_sd_card_g << kAon5MuxShift));
    const uint32_t pad = g_ctl.pinctrl_aon.rd32(l.pull_word * 4u);
    klog("[MALUM-SDHCI] CD pinconf: BCM2712 %s; aon_gpio5 fsel %u->%u pull %u->%u (2=up)\n", l.name,
         (mux0 >> kAon5MuxShift) & 0xFu, (g_ctl.pinctrl_aon.rd32(kAon5MuxWord * 4u) >> kAon5MuxShift) & 0xFu,
         (pad0 >> l.pull_shift) & 0x3u, (pad >> l.pull_shift) & 0x3u);
    /* Charge the line through the ~50 kOhm pad pull-up before sampling. */
    udelay(2000u);
    return ((pad >> l.pull_shift) & 0x3u) == kPullUp;
}

/* =========================================================================
 * IOBlockStorageDevice virtual method implementations
 * ========================================================================= */
const OSMetaClass *mc_getMetaClass(const void *) noexcept { return g_meta.as_meta(); }
OSObject *mc_alloc(const OSMetaClass *) noexcept { return nullptr; }
void dtor_noop(void *) noexcept {}

/* Software eject of a data card: power the slot off; the hot-plug monitor unpublishes it once
 * the card is pulled. The startup card is never ejected. */
IOReturn blk_doEjectMedia(void *self) noexcept {
    if (g_ctl.is_root_card) return kIOReturnUnsupported;
    if (!g_ctl.lock) return kIOReturnOffline;
    kpi_IOLockLock(g_ctl.lock);
    const bool active = is_active_instance(self);
    if (active) {
        __atomic_store_n(&g_ctl.ejected, true, __ATOMIC_RELEASE);
        __atomic_store_n(&g_ctl.online, false, __ATOMIC_RELEASE);
        power_off_slot_locked();
    }
    kpi_IOLockUnlock(g_ctl.lock);
    if (active) klog("[MALUM-SDHCI] ejected SD card -> slot powered off (safe to remove)\n");
    return kIOReturnSuccess;
}
IOReturn blk_doFormatMedia(void *, uint64_t) noexcept { return kIOReturnUnsupported; }

uint32_t blk_doGetFormatCapacities(const void *, uint64_t *capacities, uint32_t max_count) noexcept {
    if (capacities && max_count >= 1u) capacities[0] = g_ctl.capacity_bytes;
    return 1u;
}

IOReturn blk_doLockUnlockMedia(void *, bool) noexcept { return kIOReturnUnsupported; }
/* Nothing to flush: a write completes only when the card has programmed it (card_confirms), and nothing turns on
 * the card's own cache, which is off after power-up. */
IOReturn blk_doSynchronizeCache(void *) noexcept { return kIOReturnSuccess; }
IOReturn blk_doSynchronize(void *, uint64_t, uint64_t, uint32_t) noexcept { return kIOReturnSuccess; }

char *blk_getVendorString(void *) noexcept {
    return g_ctl.ident.vendor;
}
char *blk_getProductString(void *) noexcept {
    return g_ctl.ident.product;
}
char *blk_getRevisionString(void *) noexcept {
    return g_ctl.ident.revision;
}
char *blk_getAdditionalInfo(void *) noexcept {
    static char s[] = "Project Malum BCM2712 SDR104 ADMA2-64";
    return s;
}

IOReturn blk_reportBlockSize(void *, uint64_t *out) noexcept {
    if (!out) return kIOReturnBadArgument;
    *out = kBlockSize;
    return kIOReturnSuccess;
}

IOReturn blk_reportMaxValidBlock(void *, uint64_t *out) noexcept {
    if (!out) return kIOReturnBadArgument;
    *out = (g_ctl.block_count > 0u) ? (g_ctl.block_count - 1ULL) : 0ULL;
    return kIOReturnSuccess;
}

IOReturn blk_reportMediaState(void *self, bool *media_present, bool *changed_state) noexcept {
    if (!g_ctl.is_root_card) {
        /* Hot-plug data card: each inserted card is its own instance. */
        if (media_present)
            *media_present = is_active_instance(self) && __atomic_load_n(&g_ctl.online, __ATOMIC_ACQUIRE);
        if (changed_state) *changed_state = false;
        return kIOReturnSuccess;
    }
    if (g_ctl.removable) {
        if (media_present) *media_present = __atomic_load_n(&g_ctl.card_present, __ATOMIC_RELAXED);
        if (changed_state) *changed_state = __atomic_exchange_n(&g_ctl.card_changed, false, __ATOMIC_RELAXED);
        return kIOReturnSuccess;
    }
    if (media_present) *media_present = g_ctl.online;
    if (changed_state) *changed_state = false;
    return kIOReturnSuccess;
}

IOReturn blk_reportEjectability(void *, bool *out) noexcept {
    if (!out) return kIOReturnBadArgument;
    *out = g_ctl.removable;
    return kIOReturnSuccess;
}

IOReturn blk_reportLockability(void *, bool *out) noexcept {
    if (!out) return kIOReturnBadArgument;
    *out = false;
    return kIOReturnSuccess;
}

IOReturn blk_reportPollRequirements(void *, bool *poll_req, bool *poll_exp) noexcept {
    if (poll_req) *poll_req = false;
    if (poll_exp) *poll_exp = false;
    return kIOReturnSuccess;
}

IOReturn blk_reportRemovability(void *, bool *out) noexcept {
    if (!out) return kIOReturnBadArgument;
    *out = g_ctl.removable;
    return kIOReturnSuccess;
}

void card_detect_poll(void *) noexcept {
    sd::CardDetectDebounce cd{};
    cd.sample(__atomic_load_n(&g_ctl.card_present, __ATOMIC_RELAXED));
    for (;;) {
        kpi_IOSleep(250u);
        if (!g_ctl.gio_aon.valid()) continue;
        const bool present = sd::cd_pin_present(g_ctl.gio_aon.rd32(kGioData));
        const auto tr = cd.sample(present);
        if (tr == sd::CardDetectDebounce::Transition::Removed) {
            __atomic_store_n(&g_ctl.card_present, false, __ATOMIC_RELAXED);
            __atomic_store_n(&g_ctl.card_changed, true, __ATOMIC_RELAXED);
            if (g_ctl.svc) kpi_IORegistryEntry_setPropBool(g_ctl.svc, "CardPresent", false);
            klog("[MALUM-SDHCI] card removed (gio_aon[5]=1)\n");
        } else if (tr == sd::CardDetectDebounce::Transition::Inserted) {
            __atomic_store_n(&g_ctl.card_present, true, __ATOMIC_RELAXED);
            __atomic_store_n(&g_ctl.card_changed, true, __ATOMIC_RELAXED);
            if (g_ctl.svc) kpi_IORegistryEntry_setPropBool(g_ctl.svc, "CardPresent", true);
            klog("[MALUM-SDHCI] card inserted (gio_aon[5]=0; hot re-init disabled)\n");
        }
    }
}

IOReturn blk_reportWriteProtection(void *, bool *out) noexcept {
    if (!out) return kIOReturnBadArgument;
    *out = g_ctl.read_only;
    return kIOReturnSuccess;
}

IOReturn blk_getWriteCacheState(void *, bool *out) noexcept {
    if (!out) return kIOReturnBadArgument;
    *out = false;
    return kIOReturnSuccess;
}

IOReturn blk_setWriteCacheState(void *, bool) noexcept { return kIOReturnUnsupported; }

/* A request's own buffer as an ADMA2 target, so large transfers skip the copy through the bounce buffer.
 * After Pectin (github.com/Cosmo/pectin, 65ff4fa) by Cosmo; the segment checks and the per-chunk
 * fallback to the bounce buffer are ours. malum_sd_direct=0 always bounces, 2 bounces writes. */
inline constexpr uint32_t kMaxDirectSegs = kDmaBufBytes / kHostPageSize + 1u;
inline constexpr uint64_t kCacheLine = 64ULL;

struct DirectBuffer {
    IOMemoryDescriptor *md = nullptr;
    IOMemoryMap *map = nullptr;
    uint8_t *va = nullptr;

    DirectBuffer(IOMemoryDescriptor *buffer, bool is_read) noexcept {
        if (!g_ctl.use_adma2 || !(is_read ? g_ctl.direct_read : g_ctl.direct_write)) return;
        if (!request_memory::has_segments(buffer)) return;
        if (!(map = kpi_IOMemoryDescriptor_map(buffer, 0u))) return;
        md = buffer;
        va = reinterpret_cast<uint8_t *>(kpi_IOMemoryMap_getVirtualAddress(map));
    }
    ~DirectBuffer() { unmap(); }
    /* Call this before completing the request: its owner may then free the pages, and XNU panics
     * (pmap_recycle_page) when a freed page is still mapped. */
    void unmap() noexcept {
        if (map) kpi_OSObject_release(reinterpret_cast<const OSObject *>(map));
        map = nullptr;
        va = nullptr;
    }
    DirectBuffer(const DirectBuffer &) = delete;
    DirectBuffer &operator=(const DirectBuffer &) = delete;

    /* Physical segments of [off, off + bytes), or 0 if the range must be bounced. Segments have to start
     * and end on cache lines: invalidating a line shared with other data would lose that data. */
    uint32_t segments(IOByteCount off, IOByteCount bytes, PhysSeg *out) const noexcept {
        if (!va) return 0u;
        uint32_t n = 0u;
        while (bytes > 0u) {
            IOByteCount len = 0u;
            const uint64_t pa = request_memory::segment(md, off, &len);
            if (len > bytes) len = bytes;
            if (!pa || !len || n == kMaxDirectSegs || ((pa | len) & (kCacheLine - 1u)) != 0u) return 0u;
            out[n++] = {pa, static_cast<uint32_t>(len)};
            off += len;
            bytes -= len;
        }
        return n;
    }
};

void log_first_direct(bool is_read, IOByteCount bytes, uint32_t seg_count) noexcept {
    static uint8_t s_logged = 0u; /* bit 0 write, bit 1 read; under g_ctl.lock */
    const uint8_t bit = is_read ? 2u : 1u;
    if (s_logged & bit) return;
    s_logged |= bit;
    klog("[MALUM-SDHCI] direct DMA: first %s without the bounce buffer, %llu bytes in %u segments\n",
         is_read ? "read" : "write", static_cast<unsigned long long>(bytes), seg_count);
}

IOReturn blk_doAsyncReadWrite(void *self, IOMemoryDescriptor *buffer, uint64_t block, uint64_t count,
                              IOStorageAttributes *, IOStorageCompletion *completion) noexcept {
    if (!buffer || !completion || !completion->action || !g_ctl.lock || count == 0u ||
        block >= g_ctl.block_count || count > g_ctl.block_count - block) {
        return kIOReturnBadArgument;
    }

    const IOByteCount length = count * kBlockSize;
    const IODirection dir = kpi_IOMemoryDescriptor_getDirection(buffer) & 0x3u;
    if (kpi_IOMemoryDescriptor_getLength(buffer) < length ||
        (dir != kIODirectionIn && dir != kIODirectionOut)) {
        return kIOReturnBadArgument;
    }

    /* Map before taking the lock. Mapping may wait for a free page, and the pageout thread that frees one
     * may need this lock to write to the card. */
    DirectBuffer direct(buffer, dir == kIODirectionIn);

    kpi_IOLockLock(g_ctl.lock);
    static uint32_t s_io_logs = 0;
    if (s_io_logs < 6u) {
        s_io_logs++;
        klog("[MALUM-SDHCI] I/O #%u dir=%u lba=%llu cnt=%llu\n", s_io_logs, dir,
             static_cast<unsigned long long>(block), static_cast<unsigned long long>(count));
    }
    if (!g_ctl.online || !is_active_instance(self)) {
        kpi_IOLockUnlock(g_ctl.lock);
        return kIOReturnOffline;
    }
    if (dir == kIODirectionOut && g_ctl.read_only) {
        kpi_IOLockUnlock(g_ctl.lock);
        direct.unmap();
        complete_storage(completion, kIOReturnLockedWrite, 0u);
        return kIOReturnSuccess;
    }

    led::activity();
    uint64_t cur_lba = block;
    uint64_t rem = count;
    IOByteCount buf_off = 0;
    bool ok = true;

    while (rem > 0u) {
        const uint32_t chunk = static_cast<uint32_t>((rem > kMaxChunkSectors) ? kMaxChunkSectors : rem);
        const IOByteCount chunk_bytes = static_cast<IOByteCount>(chunk) * kBlockSize;

        PhysSeg segs[kMaxDirectSegs];
        const uint32_t seg_count = direct.segments(buf_off, chunk_bytes, segs);
        if (seg_count != 0u) {
            if (!transfer(cur_lba, chunk, dir == kIODirectionIn, direct.va + buf_off, segs, seg_count)) {
                ok = false;
                break;
            }
            log_first_direct(dir == kIODirectionIn, chunk_bytes, seg_count);
        } else if (dir == kIODirectionIn) {
            if (!transfer(cur_lba, chunk, true, g_ctl.bounce) ||
                kpi_IOMemoryDescriptor_writeBytes(buffer, buf_off, g_ctl.bounce, chunk_bytes) != chunk_bytes) {
                ok = false;
                break;
            }
        } else {
            if (kpi_IOMemoryDescriptor_readBytes(buffer, buf_off, g_ctl.bounce, chunk_bytes) != chunk_bytes ||
                !transfer(cur_lba, chunk, false, g_ctl.bounce)) {
                ok = false;
                break;
            }
        }
        cur_lba += chunk;
        rem -= chunk;
        buf_off += chunk_bytes;
    }

    kpi_IOLockUnlock(g_ctl.lock);
    direct.unmap();
    complete_storage(completion, ok ? kIOReturnSuccess : kIOReturnIOError, buf_off);
    return kIOReturnSuccess;
}

uint32_t crc32_ieee(const uint8_t *data, size_t len) noexcept {
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; ++i) {
        crc ^= data[i];
        for (int b = 0; b < 8; ++b) {
            crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
        }
    }
    return ~crc;
}

bool repair_primary_gpt_from_backup() noexcept {
    if (g_ctl.block_count <= 64ULL) return false;
    uint8_t *lba01 = g_ctl.bounce;
    uint8_t *bak   = g_ctl.bounce + 4096u;

    if (!transfer(0ULL, 2u, true, lba01)) return false;
    const uint16_t cur_mbr = *reinterpret_cast<const uint16_t *>(lba01 + 510);
    const uint64_t cur_gpt = *reinterpret_cast<const uint64_t *>(lba01 + 512);
    if (cur_mbr != 0u || cur_gpt != 0ULL) return false;

    const uint64_t last_lba = g_ctl.block_count - 1ULL;
    if (!transfer(last_lba, 1u, true, bak)) return false;
    if (*reinterpret_cast<const uint64_t *>(bak) != 0x5452415020494645ULL) return false;
    const uint32_t hdr_sz = *reinterpret_cast<const uint32_t *>(bak + 12);
    const uint32_t orig_crc = *reinterpret_cast<const uint32_t *>(bak + 16);
    if (hdr_sz < 92u || hdr_sz > 512u) return false;

    uint8_t hdr[512];
    mem_copy(hdr, bak, 512u);
    *reinterpret_cast<uint32_t *>(hdr + 16) = 0u;
    if (crc32_ieee(hdr, hdr_sz) != orig_crc) return false;

    *reinterpret_cast<uint64_t *>(hdr + 24) = 1ULL;
    *reinterpret_cast<uint64_t *>(hdr + 32) = last_lba;
    *reinterpret_cast<uint64_t *>(hdr + 72) = 2ULL;
    *reinterpret_cast<uint32_t *>(hdr + 16) = 0u;
    const uint32_t new_crc = crc32_ieee(hdr, hdr_sz);
    *reinterpret_cast<uint32_t *>(hdr + 16) = new_crc;

    uint8_t mbr[512];
    mem_zero(mbr, 512u);
    mbr[446 + 1] = 0x00u; mbr[446 + 2] = 0x02u; mbr[446 + 3] = 0x00u;
    mbr[446 + 4] = 0xEEu; mbr[446 + 5] = 0xFFu; mbr[446 + 6] = 0xFFu; mbr[446 + 7] = 0xFFu;
    *reinterpret_cast<uint32_t *>(mbr + 446 + 8) = 1u;
    const uint32_t mbr_secs = (last_lba > 0xFFFFFFFFULL) ? 0xFFFFFFFFu : static_cast<uint32_t>(last_lba);
    *reinterpret_cast<uint32_t *>(mbr + 446 + 12) = mbr_secs;
    mbr[510] = 0x55u; mbr[511] = 0xAAu;

    mem_copy(lba01, mbr, 512u);
    mem_copy(lba01 + 512u, hdr, 512u);
    if (!transfer(0ULL, 2u, false, lba01)) return false;
    klog("[MALUM-SDHCI] RESTORED Protective MBR + Primary GPT (crc=0x%08x)\n", new_crc);
    return true;
}

bool setup_dma_buffers() noexcept {
    int no_dma = 0;
    kpi_PE_parse_boot_argn("malum_sdhci_no_dma", &no_dma, sizeof(no_dma));

    g_ctl.dma_md = kpi_IOBufferMemoryDescriptor_withOptions(
        kIODirectionInOut, kDmaBufBytes, kHostPageSize);
    g_ctl.desc_md = kpi_IOBufferMemoryDescriptor_withOptions(
        kIODirectionInOut, kHostPageSize, kHostPageSize);

    if (g_ctl.dma_md && g_ctl.desc_md) {
        auto *dmd = reinterpret_cast<IOMemoryDescriptor *>(g_ctl.dma_md);
        auto *tmd = reinterpret_cast<IOMemoryDescriptor *>(g_ctl.desc_md);
        if (kpi_IOGeneralMemoryDescriptor_prepare(dmd, kIODirectionInOut) == kIOReturnSuccess &&
            kpi_IOGeneralMemoryDescriptor_prepare(tmd, kIODirectionInOut) == kIOReturnSuccess) {
            g_ctl.bounce = static_cast<uint8_t *>(kpi_IOBufferMemoryDescriptor_getBytesNoCopy(g_ctl.dma_md));
            g_ctl.desc_va = static_cast<Adma2Desc64 *>(kpi_IOBufferMemoryDescriptor_getBytesNoCopy(g_ctl.desc_md));
            IOByteCount tlen = 0;
            g_ctl.desc_pa = kpi_IOGeneralMemoryDescriptor_getPhysicalSegment(tmd, 0u, &tlen, 0u);

            IOByteCount off = 0;
            g_ctl.dma_seg_count = 0u;
            while (off < kDmaBufBytes && g_ctl.dma_seg_count < kMaxAdmaDescs) {
                IOByteCount slen = 0;
                const uint64_t spa = kpi_IOGeneralMemoryDescriptor_getPhysicalSegment(dmd, off, &slen, 0u);
                if (!spa || !slen) break;
                if (off + slen > kDmaBufBytes) slen = kDmaBufBytes - off;
                g_ctl.dma_segs[g_ctl.dma_seg_count++] = {spa, static_cast<uint32_t>(slen)};
                off += slen;
            }
            if (!no_dma && g_ctl.bounce && g_ctl.desc_va && g_ctl.desc_pa &&
                tlen >= sizeof(Adma2Desc64) * kMaxAdmaDescs && off == kDmaBufBytes) {
                g_ctl.use_adma2 = true;
                int direct = 1;
                kpi_PE_parse_boot_argn("malum_sd_direct", &direct, sizeof(direct));
                g_ctl.direct_read = direct != 0;
                g_ctl.direct_write = direct != 0 && direct != 2;
                klog("[MALUM-SDHCI] ADMA2-64 DMA ready: 512KiB (%u phys segs), desc_pa=0x%llx direct=%d\n",
                     g_ctl.dma_seg_count, static_cast<unsigned long long>(g_ctl.desc_pa), direct);
                return true;
            }
        }
    }

    /* Fallback to plain PIO bounce buffer if DMA buffer allocation failed */
    if (!g_ctl.bounce) {
        g_ctl.bounce = static_cast<uint8_t *>(kpi_IOMallocData(64u * 1024u));
    }
    g_ctl.use_adma2 = false;
    return (g_ctl.bounce != nullptr);
}

bool ensure_meta() noexcept {
    if (g_vptr) return true;
    void *mod = kpi_OSMetaClass_preModLoad("com.apple.driver.FairPlayIOKit");
    const bool ok =
        g_meta.init("MalumPi5SDHCI", &kpi_gMetaClass_IOBlockStorageDevice, kInstanceSize, mc_alloc);
    if (mod) kpi_OSMetaClass_postModLoad(mod);
    if (!ok) {
        klog("[MALUM-SDHCI] failed to initialize OSMetaClass\n");
        return false;
    }
    uint64_t *vptr = clone_vtable(kpi_vtable_IOBlockStorageDevice, kpi::kVtableSlotsIOBlockStorageDevice);
    if (!vptr) return false;
    set_vslot(vptr, kpi::kSlotDtorD1, dtor_noop);
    set_vslot(vptr, kpi::kSlotDtorD0, dtor_noop);
    set_vslot(vptr, kpi::kSlotGetMetaClass, mc_getMetaClass);
    set_vslot(vptr, kpi::kSlotBlkDoEjectMedia, blk_doEjectMedia);
    set_vslot(vptr, kpi::kSlotBlkDoFormatMedia, blk_doFormatMedia);
    set_vslot(vptr, kpi::kSlotBlkDoGetFormatCapacities, blk_doGetFormatCapacities);
    set_vslot(vptr, kpi::kSlotBlkDoLockUnlockMedia, blk_doLockUnlockMedia);
    set_vslot(vptr, kpi::kSlotBlkDoSynchronizeCache, blk_doSynchronizeCache);
    set_vslot(vptr, kpi::kSlotBlkGetVendorString, blk_getVendorString);
    set_vslot(vptr, kpi::kSlotBlkGetProductString, blk_getProductString);
    set_vslot(vptr, kpi::kSlotBlkGetRevisionString, blk_getRevisionString);
    set_vslot(vptr, kpi::kSlotBlkGetAdditionalInfo, blk_getAdditionalInfo);
    set_vslot(vptr, kpi::kSlotBlkReportBlockSize, blk_reportBlockSize);
    set_vslot(vptr, kpi::kSlotBlkReportEjectability, blk_reportEjectability);
    set_vslot(vptr, kpi::kSlotBlkReportLockability, blk_reportLockability);
    set_vslot(vptr, kpi::kSlotBlkReportMaxValidBlock, blk_reportMaxValidBlock);
    set_vslot(vptr, kpi::kSlotBlkReportMediaState, blk_reportMediaState);
    set_vslot(vptr, kpi::kSlotBlkReportPollRequirements, blk_reportPollRequirements);
    set_vslot(vptr, kpi::kSlotBlkReportRemovability, blk_reportRemovability);
    set_vslot(vptr, kpi::kSlotBlkReportWriteProtection, blk_reportWriteProtection);
    set_vslot(vptr, kpi::kSlotBlkGetWriteCacheState, blk_getWriteCacheState);
    set_vslot(vptr, kpi::kSlotBlkSetWriteCacheState, blk_setWriteCacheState);
    set_vslot(vptr, kpi::kSlotBlkDoAsyncReadWrite, blk_doAsyncReadWrite);
    set_vslot(vptr, kpi::kSlotBlkDoSynchronize, blk_doSynchronize);
    g_vptr = vptr;
    return true;
}

/* Publish a fresh IOBlockStorageDevice for the card now in the slot. `register_now` = false keeps
 * it attached and started but unregistered until root_device_resolved() (non-startup card at boot). */
bool publish_block_device(bool register_now) noexcept {
    if (!ensure_meta()) return false;
    if (__atomic_load_n(&g_ctl.svc, __ATOMIC_ACQUIRE) != nullptr) return true;

    void *obj = kpi_IOMallocData(kInstanceSize);
    if (!obj) {
        klog("[MALUM-SDHCI] failed to allocate IOBlockStorageDevice instance\n");
        return false;
    }
    mem_zero(obj, kInstanceSize);
    kpi_IOBlockStorageDevice_ctor(obj, g_meta.as_meta());
    install_vptr(obj, g_vptr);
    kpi_OSMetaClass_instanceConstructed(g_meta.as_meta());
    if (!kpi_IOBlockStorageDevice_init(obj, nullptr)) {
        klog("[MALUM-SDHCI] IOBlockStorageDevice::init failed\n");
        return false; /* constructed object: never freed (as before) */
    }
    const uint32_t gen = ++g_ctl.next_gen;
    __atomic_store_n(instance_gen_ref(obj), gen, __ATOMIC_RELEASE);

    int rem_arg = 0;
    g_ctl.removable =
        (kpi_PE_parse_boot_argn("malum_sd_removable", &rem_arg, sizeof(rem_arg)) && rem_arg == 1) ||
        !g_ctl.is_root_card;
    g_ctl.card_present =
        g_ctl.gio_aon.valid() ? sd::cd_pin_present(g_ctl.gio_aon.rd32(kGioData)) : g_ctl.online;
    g_ctl.card_changed = false;

    auto *svc = static_cast<IOService *>(obj);
    kpi_IORegistryEntry_setName(svc, "MalumPi5SDHCI", nullptr);
    kpi_IORegistryEntry_setPropStr(svc, "IOClass", "MalumPi5SDHCI");
    kpi_IORegistryEntry_setPropBool(svc, "CardPresent", g_ctl.card_present);
    if (g_ctl.mode_name) kpi_IORegistryEntry_setPropStr(svc, "BusMode", g_ctl.mode_name);
    kpi_IORegistryEntry_setPropU64(svc, "IOMaximumByteCountRead", kDmaBufBytes, 64u);
    kpi_IORegistryEntry_setPropU64(svc, "IOMaximumByteCountWrite", kDmaBufBytes, 64u);
    kpi_IORegistryEntry_setPropU64(svc, "IOMaximumBlockCountRead", kMaxChunkSectors, 64u);
    kpi_IORegistryEntry_setPropU64(svc, "IOMaximumBlockCountWrite", kMaxChunkSectors, 64u);
    storage_props::publish(svc,
                           {nullptr, blk_getProductString(svc), blk_getRevisionString(svc), nullptr,
                            "Solid State", "Secure Digital", g_ctl.is_root_card ? "Internal" : "External"});

    IOService *resources = kpi_IOService_getResourceService();
    if (!resources || !kpi_IOService_attach(svc, resources)) {
        klog("[MALUM-SDHCI] attach to IOResources failed\n");
        return false;
    }
    kpi_IOLockLock(g_ctl.lock);
    __atomic_store_n(&g_ctl.svc, svc, __ATOMIC_RELEASE);
    __atomic_store_n(&g_ctl.active_gen, gen, __ATOMIC_RELEASE);
    kpi_IOLockUnlock(g_ctl.lock);
    kpi_IOService_start(svc, resources);
    if (!register_now) {
        g_ctl.publish_deferred = true;
        klog("[MALUM-SDHCI] card is not the startup disk -> deferring registration until after root\n");
        update_reader_card(true);
        return true;
    }
    kpi_IOService_registerService(svc, 0u);
    klog("[MALUM-SDHCI] Registered IOBlockStorageDevice gen=%u '%s' (%llu MiB, %s, ro=%d, removable=%d)\n",
         gen, g_ctl.ident.product, static_cast<unsigned long long>(g_ctl.capacity_bytes >> 20),
         g_ctl.is_root_card ? "internal" : "external", g_ctl.read_only ? 1 : 0, g_ctl.removable ? 1 : 0);
    update_reader_card(true);
    return true;
}

/* Take the card's device out of service and power the slot off. In-flight I/O holds the lock,
 * so it finishes before the rails drop; later callbacks on the old instance see a stale gen. */
void unpublish_block_device(const char *reason) noexcept {
    kpi_IOLockLock(g_ctl.lock);
    __atomic_store_n(&g_ctl.online, false, __ATOMIC_RELEASE);
    __atomic_store_n(&g_ctl.ejected, false, __ATOMIC_RELEASE);
    __atomic_store_n(&g_ctl.active_gen, 0u, __ATOMIC_RELEASE);
    IOService *old = __atomic_exchange_n(&g_ctl.svc, static_cast<IOService *>(nullptr), __ATOMIC_ACQ_REL);
    if (old) __atomic_store_n(instance_gen_ref(old), 0u, __ATOMIC_RELEASE);
    power_off_slot_locked();
    g_ctl.block_count = 0ULL;
    g_ctl.capacity_bytes = 0ULL;
    g_ctl.rca = 0u;
    g_ctl.publish_deferred = false;
    kpi_IOLockUnlock(g_ctl.lock);
    if (old) kpi_IOService_terminate(old, 0u);
    update_reader_card(false);
    klog("[MALUM-SDHCI] SD slot unpublished (%s) -> powered off\n", reason ? reason : "removed");
}

/* Hot-plug monitor, started after IOFindBSDRoot when the startup disk is not on the SD card.
 * Polls SD_CDET_N every 250 ms; an insertion must hold for 150 ms + 5 samples 5 ms apart, a
 * removal for 3 samples 10 ms apart (push-push spring bounce). From Pectin. */
void hotplug_monitor_thread(void *) noexcept {
    bool card_in =
        __atomic_load_n(&g_ctl.online, __ATOMIC_ACQUIRE) || __atomic_load_n(&g_ctl.ejected, __ATOMIC_ACQUIRE);
    bool failed_insert = false;
    klog("[MALUM-SDHCI] hot-plug monitor started (SD_CDET_N, 250 ms poll, initial=%s)\n",
         card_in ? "inserted" : "empty");
    const auto stable = [](bool want_present, uint32_t samples, uint32_t gap_ms) noexcept {
        for (uint32_t s = 0u; s < samples; ++s) {
            if (want_present ? !card_physically_present() : !card_physically_absent()) return false;
            if (s + 1u < samples) kpi_IOSleep(gap_ms);
        }
        return true;
    };
    for (;;) {
        kpi_IOSleep(250u);
        const bool present = card_physically_present();
        if (!card_in && !failed_insert && present) {
            kpi_IOSleep(150u);
            if (!stable(true, 5u, 5u)) continue;
            klog("[MALUM-SDHCI] hot-plug: SD card inserted -> initializing\n");
            bool ok = false;
            for (uint32_t attempt = 0u; attempt < 2u && !ok; ++attempt) {
                if (attempt) kpi_IOSleep(300u);
                if (!card_physically_present()) break;
                kpi_IOLockLock(g_ctl.lock);
                g_ctl.is_root_card = false;
                __atomic_store_n(&g_ctl.ejected, false, __ATOMIC_RELEASE);
                ok = init_card();
                if (!ok) power_off_slot_locked();
                __atomic_store_n(&g_ctl.online, ok, __ATOMIC_RELEASE);
                kpi_IOLockUnlock(g_ctl.lock);
            }
            if (ok && publish_block_device(true)) {
                card_in = true;
                failed_insert = false;
            } else {
                if (ok) unpublish_block_device("publish failed");
                klog("[MALUM-SDHCI] hot-plug: card init failed -> waiting for removal\n");
                failed_insert = true;
            }
            continue;
        }
        if ((card_in || failed_insert) && !present) {
            if (!stable(false, 3u, 10u)) continue;
            const bool had_card = card_in;
            card_in = false;
            failed_insert = false;
            if (had_card) {
                unpublish_block_device("card removed");
            } else {
                klog("[MALUM-SDHCI] hot-plug: unreadable card removed -> slot ready\n");
            }
        }
    }
}

/* System Information > Card Reader, opt-in with malum_sd_sysinfo=1. SPCardReaderReporter lists
 * the reader when IOServiceMatching("AppleSDXC") finds a controller, and reads the card from the
 * child AppleSDXCSlot's "Card Present" and "Card Characteristics". So publish a registered
 * MalumPi5SDXC (AppleSDXC subclass on an IOService vtable; no kext matches IOProviderClass AppleSDXC)
 * with a MalumPi5SDXCSlot child that is never registered, so AppleSDXCBlockStorageDevice cannot
 * match it. The block device keeps its IOResources parent. From Pectin (3c57ff2). */
CustomMetaClass g_sdxc_meta{}, g_slot_meta{};
IOService *g_sdxc_slot = nullptr;
bool g_reader_tried = false;

const OSMetaClass *sdxc_getMetaClass(const void *) noexcept {
    return g_sdxc_meta.as_meta();
}
const OSMetaClass *slot_getMetaClass(const void *) noexcept {
    return g_slot_meta.as_meta();
}

void dict_set_num(OSObject *d, const char *key, uint64_t val, uint32_t bits) noexcept {
    if (OSObject *n = kpi_OSNumber_withNumber(val, bits)) {
        kpi_OSDictionary_setObject(d, key, n);
        kpi_OSObject_release(n);
    }
}

/* SPCardReaderController reads vendor-id/device-id/revision-id as 64-bit NSData. */
void set_u64_data(IOService *svc, const char *key, uint64_t val) noexcept {
    if (OSData *d = kpi_OSData_withBytes(&val, sizeof(val))) {
        kpi_IORegistryEntry_setPropObj(svc, key, reinterpret_cast<OSObject *>(d));
        kpi_OSObject_release(reinterpret_cast<OSObject *>(d));
    }
}

IOService *new_reader_node(CustomMetaClass &meta, const OSMetaClass *(*get_meta)(const void *),
                           const char *name) noexcept {
    uint64_t *vptr = clone_vtable(kpi_vtable_IOService, kpi::kVtableSlotsIOService);
    void *obj = kpi_IOMallocData(kInstanceSize);
    if (!vptr || !obj) return nullptr;
    set_vslot(vptr, kpi::kSlotDtorD1, dtor_noop);
    set_vslot(vptr, kpi::kSlotDtorD0, dtor_noop);
    set_vslot(vptr, kpi::kSlotGetMetaClass, get_meta);
    mem_zero(obj, kInstanceSize);
    auto *svc = static_cast<IOService *>(obj);
    kpi_IOService_ctor(svc, meta.as_meta());
    install_vptr(svc, vptr);
    kpi_OSMetaClass_instanceConstructed(meta.as_meta());
    if (!kpi_IOService_init(svc, nullptr)) return nullptr;
    kpi_IORegistryEntry_setName(svc, name, nullptr);
    return svc;
}

/* Call without g_ctl.lock held: allocates OSDictionary/OSString/OSNumber objects. */
void update_reader_card(bool present) noexcept {
    IOService *slot = __atomic_load_n(&g_sdxc_slot, __ATOMIC_ACQUIRE);
    if (!slot) return;
    OSObject *cc = kpi_OSDictionary_withCapacity(10u);
    if (cc && present) {
        uint32_t cid[4];
        for (uint32_t i = 0; i < 4u; ++i)
            cid[i] = g_ctl.cid[i];
        char date[8];
        sd::cid_date(cid, date);
        storage_props::dict_set_str(cc, "Card Type", sd::card_type(g_ctl.capacity_bytes, g_ctl.sdhc));
        storage_props::dict_set_str(cc, "Product Name", g_ctl.ident.pnm);
        if (const uint16_t app = sd::cid_application_id(cid)) dict_set_num(cc, "Application ID", app, 16u);
        dict_set_num(cc, "Manufacturer ID", g_ctl.ident.mid, 64u);
        storage_props::dict_set_str(cc, "Manufacturing Date", date);
        if (g_ctl.ident.valid)
            storage_props::dict_set_str(cc, "Product Revision Level", g_ctl.ident.revision);
        if (g_ctl.has_scr)
            storage_props::dict_set_str(cc, "Specification Version", sd::spec_version(g_ctl.scr));
        dict_set_num(cc, "Serial Number", sd::cid_serial(cid), 32u);
    }
    if (cc) {
        kpi_IORegistryEntry_setPropObj(slot, "Card Characteristics", cc);
        kpi_OSObject_release(cc);
    }
    kpi_IORegistryEntry_setPropBool(slot, "Card Present", present);
}

void ensure_reader_nodes() noexcept {
    if (g_reader_tried) return;
    g_reader_tried = true;
    int on = 0;
    if (!kpi_PE_parse_boot_argn("malum_sd_sysinfo", &on, sizeof(on)) || on != 1) return;
    const int krc = kpi_OSKextLoadKextWithIdentifier("com.apple.driver.AppleSDXC");
    if (krc != 0 || !*reinterpret_cast<const volatile uint64_t *>(&kpi_gMetaClass_AppleSDXC) ||
        !*reinterpret_cast<const volatile uint64_t *>(&kpi_gMetaClass_AppleSDXCSlot)) {
        klog("[MALUM-SDHCI] AppleSDXC load rc=0x%x -> no Card Reader nodes\n", krc);
        return;
    }
    void *mod = kpi_OSMetaClass_preModLoad("com.apple.driver.FairPlayIOKit");
    const bool ok =
        g_sdxc_meta.init("MalumPi5SDXC", &kpi_gMetaClass_AppleSDXC, kInstanceSize, mc_alloc) &&
        g_slot_meta.init("MalumPi5SDXCSlot", &kpi_gMetaClass_AppleSDXCSlot, kInstanceSize, mc_alloc);
    if (mod) kpi_OSMetaClass_postModLoad(mod);
    IOService *resources = kpi_IOService_getResourceService();
    IOService *ctrl = ok ? new_reader_node(g_sdxc_meta, sdxc_getMetaClass, "AppleSDXC") : nullptr;
    IOService *slot = ctrl ? new_reader_node(g_slot_meta, slot_getMetaClass, "AppleSDXCSlot") : nullptr;
    if (!resources || !slot) {
        klog("[MALUM-SDHCI] Card Reader nodes: setup failed\n");
        return;
    }
    kpi_IORegistryEntry_setPropStr(ctrl, "IOClass", "MalumPi5SDXC");
    storage_props::publish(ctrl, {nullptr, nullptr, nullptr, nullptr, nullptr, "Secure Digital", "Internal"});
    set_u64_data(ctrl, "vendor-id", 0x14e4ULL); /* Broadcom */
    set_u64_data(ctrl, "device-id", 0x2712ULL); /* BCM2712 */
    set_u64_data(ctrl, "revision-id", mbox::board_revision() & 0xFu);
    if (!kpi_IOService_attach(ctrl, resources)) return;
    kpi_IOService_start(ctrl, resources);
    kpi_IORegistryEntry_setPropStr(slot, "IOClass", "MalumPi5SDXCSlot");
    kpi_IORegistryEntry_setPropBool(slot, "Card Present", false);
    if (!kpi_IOService_attach(slot, ctrl)) return;
    kpi_IOService_start(slot, ctrl);
    __atomic_store_n(&g_sdxc_slot, slot, __ATOMIC_RELEASE);
    kpi_IOService_registerService(ctrl, 0u);
    klog("[MALUM-SDHCI] Card Reader nodes published (AppleSDXC 0x14e4:0x2712)\n");
}

bool setup_hardware() noexcept {
    if (g_ctl.hw_ready) return true;
    g_ctl.lock = kpi_IOLockAlloc();
    if (!g_ctl.lock || !setup_dma_buffers()) {
        klog("[MALUM-SDHCI] failed to allocate lock/DMA buffers\n");
        return false;
    }
    if (!g_ctl.mmio.map(kSdhciPhys, 0x1000u)) {
        klog("[MALUM-SDHCI] failed to map SDHCI MMIO @ 0x%llx\n",
             static_cast<unsigned long long>(kSdhciPhys));
        return false;
    }
    if (!g_ctl.gio_aon.map(kGioAonPhys, 0x1000u)) {
        klog("[MALUM-SDHCI] warning: failed to map gio_aon @ 0x%llx (1.8V UHS disabled)\n",
             static_cast<unsigned long long>(kGioAonPhys));
    } else {
        g_ctl.cd_pulled_up = configure_cd_pin();
    }
    g_ctl.hw_ready = true;
    return true;
}

} // namespace

bool register_service() noexcept {
    if (g_ctl.online) return true;
    /* With the network disk as startup disk, and on request, the slot is never powered or read. The
     * hot-plug monitor needs setup_hardware(), so it stays off too: no card can appear later. */
    int wanted = 1;
    kpi_PE_parse_boot_argn("malum_sdhci", &wanted, sizeof(wanted));
    if (!wanted || netdisk::is_root()) {
        klog("[MALUM-SDHCI] microSD off (%s)\n", wanted ? "malum_netdisk=2" : "malum_sdhci=0");
        return false;
    }
    if (!setup_hardware()) return false;

    kpi_IOLockLock(g_ctl.lock);
    const bool ok = init_card();
    if (!ok) power_off_slot_locked();
    kpi_IOLockUnlock(g_ctl.lock);
    if (!ok) return false; /* empty slot: root_device_resolved() may still start hot-plug */
    g_ctl.online = true;

    int repair_arg = 0;
    if (kpi_PE_parse_boot_argn("malum_gpt_repair", &repair_arg, sizeof(repair_arg)) && repair_arg == 1) {
        repair_primary_gpt_from_backup();
    }

    storage::gpt::Partitions disk{};
    if (transfer(0ULL, 34u, true, g_ctl.bounce)) {
        const uint16_t mbr_sig = *reinterpret_cast<const uint16_t *>(g_ctl.bounce + 510);
        const uint64_t gpt_sig = *reinterpret_cast<const uint64_t *>(g_ctl.bounce + 512);
        klog("[MALUM-SDHCI] LBA0 MBR=0x%04x LBA1 GPT=0x%016llx\n", mbr_sig,
             static_cast<unsigned long long>(gpt_sig));
        disk = storage::gpt::prefix(g_ctl.bounce, 34u, bootdev::entry_is_recorded_root);
    }

    const bool publish_now =
        bootdev::publish_before_root(bootdev::Transport::Sd, disk.hasApfs, disk.hasRoot, "microSD");
    g_ctl.is_root_card = publish_now;
    if (!publish_block_device(publish_now)) return false;
    /* The startup card keeps the old opt-in (malum_sd_removable=1) presence-only poll. */
    if (g_ctl.is_root_card && g_ctl.removable && g_ctl.gio_aon.valid()) {
        if (!kpi_IOCreateThread(card_detect_poll, nullptr)) {
            klog("[MALUM-SDHCI] warning: card-detect poll thread creation failed\n");
        }
    }
    return true;
}

/* Needs the kernel's interrupt controller, so it runs after the drivers that prove it works. The card is in use by
 * then, but no wait before this one lets the controller interrupt, and a running wait may switch at any time. */
bool enable_interrupt() noexcept {
    /* sdio1 is GIC SPI 273 in bcm2712-rpi-5-b.dtb, level-high, not shared. */
    constexpr uint32_t kIntId = 305u;
    int wanted = 1;
    kpi_PE_parse_boot_argn("malum_sd_irq", &wanted, sizeof(wanted));
    if (!g_ctl.hw_ready || !g_ctl.use_adma2) return false;
    const char *why = "malum_sd_irq=0";
    if (wanted) {
        why = "no interrupt";
        if (IOService *nub = take_interrupt("/arm-io/sd-card", 0, sd_interrupt, nullptr)) {
            if (relay_spi(kIntId, true) && g_irq.enable())
                why = nullptr;
            else
                give_back_interrupt(nub, 0);
        }
    }
    klog("[MALUM-SDHCI] transfers: %s%s%s\n", why ? "polled (" : "interrupt", why ? why : "", why ? ")" : "");
    return why == nullptr;
}

WaitStats wait_stats() noexcept {
    return g_irq.stats();
}

void root_device_resolved() noexcept {
    if (g_ctl.hw_ready) {
        ensure_reader_nodes();
        update_reader_card(__atomic_load_n(&g_ctl.online, __ATOMIC_ACQUIRE));
    }
    if (g_ctl.online && g_ctl.publish_deferred && g_ctl.svc) {
        g_ctl.publish_deferred = false;
        klog("[MALUM-SDHCI] root device resolved -> registering deferred microSD now\n");
        kpi_IOService_registerService(g_ctl.svc, 0u);
    }

    /* Hot-plug only when the startup disk is elsewhere: pulling the root card cannot be survived. */
    int hp = 1;
    kpi_PE_parse_boot_argn("malum_sd_hotplug", &hp, sizeof(hp));
    if (!hp || !g_ctl.hw_ready || g_ctl.is_root_card) return;
    if (!g_ctl.cd_pulled_up || !g_ctl.gio_aon.valid()) {
        klog("[MALUM-SDHCI] hot-plug monitor disabled (card-detect pull-up %s)\n",
             g_ctl.cd_pulled_up ? "on" : "not applied");
        return;
    }
    if (!__atomic_exchange_n(&g_ctl.monitor_started, true, __ATOMIC_ACQ_REL)) {
        if (!kpi_IOCreateThread(hotplug_monitor_thread, nullptr)) {
            klog("[MALUM-SDHCI] warning: hot-plug monitor thread creation failed\n");
        }
    }
}

bool is_online() noexcept {
    return __atomic_load_n(&g_ctl.online, __ATOMIC_ACQUIRE);
}

} // namespace malum::sdhci
