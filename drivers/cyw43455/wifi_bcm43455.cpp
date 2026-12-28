/* Core reset, core scan and RAM-size functions follow Linux brcmfmac, (c) Broadcom Corporation, ISC: licenses/broadcom-isc.txt. */
/*
 * Project Malum — Broadcom/Infineon CYW43455 (BCM43455) FullMAC Wi-Fi Driver
 *
 * Native macOS 27.2.1 kernel driver for the Raspberry Pi 5 onboard dual-band
 * 802.11ac (2.4 GHz / 5 GHz) CYW43455 SDIO Wi-Fi controller:
 *   - SDIO F1 backplane access + PL-368 DMP EROM core discovery (ChipCommon,
 *     ARM CR4, SDIO Core 0x829, 802.11 D11 Core)
 *   - ARM CR4 TCM RAM discovery (800 KiB @ 0x198000), passive reset, firmware
 *     and packed NVRAM download, reset-vector activation, and SDIO F2 bring-up
 *     (CY_43455_F2_WATERMARK=0x40, MESBUSYCTRL=0xD0)
 *   - SDPCM + BCDC v2 framing for control ioctls/iovars, async Broadcom 802.11
 *     events (0x886C: LINK, SET_SSID, PSK_SUP, ESCAN_RESULT), and 802.3 data
 *   - Native BSD `en1` network interface (`ifnet_allocate` / `ifnet_attach`)
 *   - Strictly validated `MalumPi5WiFi` / `MalumPi5WiFiUserClient` control plane
 *     so non-free firmware stays out of the kernel image and userspace can load
 *     `/Library/Firmware/brcm/`, run live 2.4/5 GHz RF scans, and join Open or
 *     WPA2-PSK networks via firmware-offloaded supplicant.
 */

#include "wifi_bcm43455.hpp"
#include "sdio_bcm2712.hpp"
#include "vc_mailbox.hpp"
#include "vma2_kpi.hpp"
#include "wifi_sdio_perf.hpp"

namespace malum::wifi {

namespace {

// SDIO Function 1 Silicon Backplane registers (Linux brcmfmac/sdio.h)
inline constexpr uint32_t kSbWatermark = 0x10008u;
inline constexpr uint32_t kSbDeviceCtl = 0x10009u;
inline constexpr uint32_t kSbAddrLow = 0x1000Au;
inline constexpr uint32_t kSbAddrMid = 0x1000Bu;
inline constexpr uint32_t kSbAddrHigh = 0x1000Cu;
inline constexpr uint32_t kSbFrameCtrl = 0x1000Du;
inline constexpr uint32_t kSbChipClkCsr = 0x1000Eu;
inline constexpr uint32_t kSbSdioPullup = 0x1000Fu;
inline constexpr uint32_t kSbMesBusyCtrl = 0x1001Du;

inline constexpr uint8_t kClkForceAlp = 0x01u;
inline constexpr uint8_t kClkForceHt = 0x02u;
inline constexpr uint8_t kClkForceHwOff = 0x04u;
inline constexpr uint8_t kClkAlpReq = 0x08u;
inline constexpr uint8_t kClkHtReq = 0x10u;
inline constexpr uint8_t kClkAlpAvail = 0x40u;
inline constexpr uint8_t kClkHtAvail = 0x80u;

inline constexpr uint8_t kDevCtlF2WmEnab = 0x10u;
inline constexpr uint8_t kCy43455F2Watermark = 0x60u;
inline constexpr uint8_t kCy43455MesBusyCtrl = 0x50u | 0x80u;

inline constexpr uint32_t kSbWindowMask = 0xFFFF8000u;
inline constexpr uint32_t kSbOffsetMask = 0x00007FFFu;
inline constexpr uint32_t kSbAccess32Bit = 0x00008000u;

// BCMA / DMP Core IDs and register offsets
inline constexpr uint32_t kChipCommonBase = 0x18000000u;
inline constexpr uint32_t kCcRegChipId = 0x00u;
inline constexpr uint32_t kCcRegEromPtr = 0xFCu;

inline constexpr uint16_t kCoreChipCommon = 0x800u;
inline constexpr uint16_t kCoreD11 = 0x812u;
inline constexpr uint16_t kCoreSdio = 0x829u;
inline constexpr uint16_t kCoreArmCr4 = 0x83Eu;

inline constexpr uint32_t kBcmaIoctl = 0x0408u;
inline constexpr uint32_t kBcmaResetCtl = 0x0800u;
inline constexpr uint32_t kBcmaIoctlClk = 0x0001u;
inline constexpr uint32_t kBcmaIoctlFgc = 0x0002u;
inline constexpr uint32_t kArmCr4CpuHalt = 0x0020u;
inline constexpr uint32_t kD11PhyClkEn = 0x0004u;
inline constexpr uint32_t kD11PhyReset = 0x0008u;

inline constexpr uint32_t kArmCr4Cap = 0x04u;
inline constexpr uint32_t kArmCr4BankIdx = 0x40u;
inline constexpr uint32_t kArmCr4BankInfo = 0x44u;
inline constexpr uint32_t kCy43455RamBase = 0x00198000u;

// SDIO core registers (struct sdpcmd_regs)
inline constexpr uint32_t kSdRegIntStatus = 0x020u;
inline constexpr uint32_t kSdRegHostIntMask = 0x024u;
inline constexpr uint32_t kSdRegToSbMboxData = 0x048u;
inline constexpr uint32_t kSdHostIntMask = 0x000000F0u | 0x00000008u; // HMB + FC
inline constexpr uint32_t kSdpcmProtVersion = 4u;

// SDPCM / BCDC framing constants
inline constexpr uint32_t kSdpcmHdrLen = 12u;
inline constexpr uint8_t kSdpcmChanCtrl = 0u;
inline constexpr uint8_t kSdpcmChanEvent = 1u;
inline constexpr uint8_t kSdpcmChanData = 2u;

inline constexpr uint32_t kBcdcDcmdError = 0x01u;
inline constexpr uint32_t kBcdcDcmdSet = 0x02u;
inline constexpr uint32_t kBcdcProtoVer = 2u;

// Broadcom WLC ioctl codes (Linux brcmfmac/fwil.h)
inline constexpr uint32_t kWlcUp = 2u;
inline constexpr uint32_t kWlcSetInfra = 20u;
inline constexpr uint32_t kWlcSetAuth = 22u;
inline constexpr uint32_t kWlcSetSsid = 26u;
inline constexpr uint32_t kWlcDisassoc = 52u;
inline constexpr uint32_t kWlcSetWsec = 134u;
inline constexpr uint32_t kWlcSetWpaAuth = 165u;
inline constexpr uint32_t kWlcGetVar = 262u;
inline constexpr uint32_t kWlcSetVar = 263u;

// Broadcom async event codes (Linux brcmfmac/fweh.h)
inline constexpr uint32_t kEvtSetSsid = 0u;
inline constexpr uint32_t kEvtJoin = 1u;
inline constexpr uint32_t kEvtAuth = 3u;
inline constexpr uint32_t kEvtAssoc = 7u;
inline constexpr uint32_t kEvtReassoc = 9u;
inline constexpr uint32_t kEvtDeauthInd = 6u;
inline constexpr uint32_t kEvtDisassocInd = 12u;
inline constexpr uint32_t kEvtLink = 16u;
inline constexpr uint32_t kEvtPskSup = 46u;
inline constexpr uint32_t kEvtEscanResult = 69u;

// Staging & scan limits (bounded allocations per AGENTS.md §3/§4)
inline constexpr uint32_t kMaxFwBytes = 1024u * 1024u;
inline constexpr uint32_t kMaxNvramBytes = 16u * 1024u;
inline constexpr uint32_t kMaxClmBytes = 64u * 1024u;
inline constexpr uint32_t kMaxScanResults = 64u;
inline constexpr uint32_t kMaxIoctlPayload = 2048u;
inline constexpr uint32_t kMaxFrameBytes = 2048u;
// Largest SDPCM frame accepted from the chip (escan results with big IE sets can pass 2 KiB).
inline constexpr uint32_t kMaxRxFrameBytes = 4096u;
// F2 block size (sdio_bcm2712 kDefaultF2BlkSz): frames longer than one block are padded to whole
// blocks so each goes out as a single block-mode CMD53, as brcmfmac does.
inline constexpr uint32_t kF2BlockBytes = 512u;

// UserClient externalMethod selectors
inline constexpr uint32_t kSelGetInfo = 0u;
inline constexpr uint32_t kSelLoadChunk = 1u;
inline constexpr uint32_t kSelBootFirmware = 2u;
inline constexpr uint32_t kSelIovar = 3u;
inline constexpr uint32_t kSelScanStart = 4u;
inline constexpr uint32_t kSelScanResults = 5u;
inline constexpr uint32_t kSelJoin = 6u;
inline constexpr uint32_t kSelLeave = 7u;
inline constexpr uint32_t kSelSetKey = 8u;   // install a pairwise/group key from the host supplicant
inline constexpr uint32_t kSelAssocIes = 9u; // IEs of our last association request (diagnostics)
inline constexpr uint32_t kCryptoAlgoAesCcm = 4u;
inline constexpr uint32_t kWsecPrimaryKey = 1u << 1;

inline constexpr uint32_t kIfTypeEthernet = 6u;
inline constexpr uint32_t kIfFamilyEthernet = 2u;
inline constexpr uint32_t kDltEn10mb = 1u;
inline constexpr uint32_t kMbufDontWait = 1u;
inline constexpr uint32_t kSiocSifFlags = 0x80206910u;
inline constexpr uint32_t kSiocSifAddr = 0x8020690Cu;
inline constexpr uint32_t kSiocAddMulti = 0x80206931u;
inline constexpr uint32_t kSiocDelMulti = 0x80206932u;
inline constexpr uint16_t kIffUp = 0x0001u;
inline constexpr uint16_t kIffBroadcast = 0x0002u;
inline constexpr uint16_t kIffRunning = 0x0040u;
inline constexpr uint16_t kIffSimplex = 0x0800u;
inline constexpr uint16_t kIffMulticast = 0x8000u;

struct __attribute__((packed)) WifiInfoOut {
    uint32_t chip_id;
    uint32_t chip_rev;
    uint32_t ram_base;
    uint32_t ram_size;
    uint32_t fw_booted;
    uint32_t link_up;
    int32_t rssi_dbm;
    uint32_t scan_count;
    uint32_t scan_active;
    uint32_t tx_packets;
    uint32_t rx_packets;
    uint32_t rx_events;
    uint8_t mac[6];
    uint8_t reserved[2];
    char ssid[36];
    uint32_t rx_errors;       // bad SDPCM headers / oversize frames dropped
    uint32_t scan_status;     // last escan completion status (0 = success, 0xFFFFFFFF = none)
    uint32_t psk_sup_status;  // last PSK_SUP status (6 = firmware supplicant done)
    uint32_t tx_credit_waits; // sends that had to wait for SDPCM credit
    // RX profile (rx_errors = rx_drop_qfull + rx_bad_hdr + rx_read_fail)
    uint32_t rx_drop_qfull;    // good frames dropped: rxq full before the worker flushed
    uint32_t rx_bad_hdr;       // SDPCM header len/check mismatch (frame terminated)
    uint32_t rx_read_fail;     // CMD53 payload read failed (frame terminated)
    uint32_t rx_cycles;        // RX worker wakes while associated or scanning
    uint32_t rx_cap_hits;      // wakes that read the per-wake frame cap (more was likely pending)
    uint64_t rx_read_us;       // time inside SDIO frame reads
    uint64_t rx_read_bytes;    // bytes moved by those reads
    uint64_t rx_prof_start_us; // when the counters started (first associated wake)
};

struct __attribute__((packed)) ScanEntryOut {
    uint8_t bssid[6];
    uint8_t channel;
    uint8_t ssid_len;
    int16_t rssi_dbm;
    uint16_t capability;
    uint32_t security_flags; // bit0=privacy, bit1=WPA/WPA2 RSN
    char ssid[36];
};

struct __attribute__((packed)) JoinReqIn {
    uint32_t ssid_len;
    uint32_t psk_len;
    uint32_t security; // 0 = Open, 1 = WPA2-PSK (AES-CCMP)
    uint32_t timeout_ms;
    char ssid[36];
    char psk[68];
};

// malum-wifi -> kernel key install request (the tool runs the WPA2 4-way handshake itself)
struct __attribute__((packed)) KeyIn {
    uint32_t index;
    uint32_t len;
    uint32_t algo;
    uint32_t flags;
    uint8_t ea[6];
    uint8_t pad[2];
    uint8_t data[32];
};

// RSN IE advertised in the association request and echoed in EAPOL message 2:
// version 1, group CCMP, 1 pairwise CCMP, 1 AKM PSK, capabilities 0. Must match malum-wifi.
inline constexpr uint8_t kRsnIePskCcmp[22] = {0x30, 0x14, 0x01, 0x00, 0x00, 0x0F, 0xAC, 0x04,
                                              0x01, 0x00, 0x00, 0x0F, 0xAC, 0x04, 0x01, 0x00,
                                              0x00, 0x0F, 0xAC, 0x02, 0x00, 0x00};

struct __attribute__((packed)) BcdcDcmdHdr {
    uint32_t cmd;
    uint32_t len;
    uint32_t flags;
    uint32_t status;
};

struct CoreInfo {
    uint16_t id;
    uint8_t rev;
    uint32_t base;
    uint32_t wrap;
};

struct Driver {
    IOLock *bus_lock;
    IOLock *scan_lock;

    uint32_t chip_id;
    uint32_t chip_rev;
    uint32_t cur_bp_window;
    bool bp_window_valid;

    CoreInfo cc_core;
    CoreInfo cr4_core;
    CoreInfo sdio_core;
    CoreInfo d11_core;

    uint32_t ram_base;
    uint32_t ram_size;

    // Userspace-staged firmware / NVRAM / CLM buffers
    uint8_t *fw_buf;
    uint32_t fw_len;
    uint8_t *nvram_buf;
    uint32_t nvram_len;
    uint8_t *clm_buf;
    uint32_t clm_len;

    // SDPCM & BCDC protocol state
    uint8_t tx_seq;
    uint8_t rx_seq;
    uint8_t tx_max; // SDPCM credit: highest sequence the chip will accept
    uint16_t req_id;
    uint8_t tx_buf[kMaxFrameBytes + kF2BlockBytes + 64u];
    uint8_t rx_buf[wifi_perf::kSdpcmFirstRead + kMaxRxFrameBytes + kF2BlockBytes];

    // Control reply mailbox populated by SDPCM RX loop
    uint8_t ctrl_reply[kMaxIoctlPayload + 32u];
    uint32_t ctrl_reply_len;
    uint16_t ctrl_reply_id;
    bool ctrl_reply_ready;

    // Runtime state & BSD en1
    bool hw_ready;
    bool fw_booted;
    bool worker_started;
    volatile bool link_up;
    volatile bool assoc_done;
    volatile uint32_t assoc_status;
    int32_t rssi_dbm;
    uint8_t mac[6];
    char ssid[36];
    ifnet_t ifp;
    // Received packets built under bus_lock, handed to the stack only after it is dropped
    mbuf_t rxq[64];
    uint32_t rxq_count;
    uint32_t rxq_bytes;
    uint32_t tx_packets;
    uint32_t rx_packets;
    uint32_t rx_events;
    uint32_t rx_errors;
    uint32_t scan_status;
    uint32_t psk_sup_status;
    uint32_t tx_credit_waits;
    uint32_t rx_drop_qfull;
    uint32_t rx_bad_hdr;
    uint32_t rx_read_fail;
    uint32_t rx_cycles;
    uint32_t rx_cap_hits;
    uint64_t rx_read_us;
    uint64_t rx_read_bytes;
    uint64_t rx_prof_start_us;

    // Live RF scan table
    ScanEntryOut scan_entries[kMaxScanResults];
    uint32_t scan_count;
    volatile bool scan_active;
};

Driver *g_wifi = nullptr;
CustomMetaClass g_svc_meta{};
CustomMetaClass g_uc_meta{};
uint64_t *g_svc_vptr = nullptr;
uint64_t *g_uc_vptr = nullptr;
IOService *g_svc = nullptr;

inline constexpr uint32_t kSvcInstanceSize = 0x200u;
inline constexpr uint32_t kUcInstanceSize = 0x200u;

inline uint16_t rd_le16(const uint8_t *p) noexcept {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}
inline uint32_t rd_le32(const uint8_t *p) noexcept {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}
inline uint16_t rd_be16(const uint8_t *p) noexcept {
    return (static_cast<uint16_t>(p[0]) << 8) | static_cast<uint16_t>(p[1]);
}
inline uint32_t rd_be32(const uint8_t *p) noexcept {
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}
inline void wr_le16(uint8_t *p, uint16_t v) noexcept {
    p[0] = static_cast<uint8_t>(v & 0xFFu);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
}
inline void wr_le32(uint8_t *p, uint32_t v) noexcept {
    p[0] = static_cast<uint8_t>(v & 0xFFu);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
}

// =========================================================================
// SDIO F1 Silicon Backplane Access (caller holds g_wifi->bus_lock)
// =========================================================================
bool set_bp_window_locked(uint32_t addr) noexcept {
    const uint32_t win = addr & kSbWindowMask;
    if (g_wifi->bp_window_valid && g_wifi->cur_bp_window == win) return true;

    const auto diff = wifi_perf::compute_bp_window_diff(g_wifi->bp_window_valid, g_wifi->cur_bp_window, win);
    if ((diff.write_lo && !sdio::cmd52_write(1u, kSbAddrLow, diff.lo)) ||
        (diff.write_mid && !sdio::cmd52_write(1u, kSbAddrMid, diff.mid)) ||
        (diff.write_hi && !sdio::cmd52_write(1u, kSbAddrHigh, diff.hi))) {
        g_wifi->bp_window_valid = false;
        return false;
    }
    g_wifi->cur_bp_window = win;
    g_wifi->bp_window_valid = true;
    return true;
}

bool bp_read32_locked(uint32_t addr, uint32_t &out_val) noexcept {
    if (!set_bp_window_locked(addr)) return false;
    uint8_t tmp[4] = {};
    const uint32_t off = (addr & kSbOffsetMask) | kSbAccess32Bit;
    if (!sdio::cmd53_read(1u, off, true, tmp, 4u)) return false;
    out_val = rd_le32(tmp);
    return true;
}

bool bp_write32_locked(uint32_t addr, uint32_t val) noexcept {
    if (!set_bp_window_locked(addr)) return false;
    uint8_t tmp[4];
    wr_le32(tmp, val);
    const uint32_t off = (addr & kSbOffsetMask) | kSbAccess32Bit;
    return sdio::cmd53_write(1u, off, true, tmp, 4u);
}

bool bp_ram_xfer_locked(bool write, uint32_t addr, uint8_t *buf, uint32_t len) noexcept {
    uint32_t rem = len;
    uint32_t cur_addr = addr;
    uint8_t *cur = buf;
    while (rem > 0u) {
        if (!set_bp_window_locked(cur_addr)) return false;
        const uint32_t win_off = cur_addr & kSbOffsetMask;
        uint32_t chunk = 0x8000u - win_off;
        if (chunk > rem) chunk = rem;
        if (chunk > 2048u) chunk = 2048u;
        const uint32_t sd_addr = win_off | (chunk <= 4u ? kSbAccess32Bit : 0u);
        const bool ok = write ? sdio::cmd53_write(1u, sd_addr, true, cur, chunk)
                              : sdio::cmd53_read(1u, sd_addr, true, cur, chunk);
        if (!ok) return false;
        cur += chunk;
        cur_addr += chunk;
        rem -= chunk;
    }
    return true;
}

bool request_alp_clock_locked() noexcept {
    const uint8_t req = kClkForceHwOff | kClkAlpReq;
    if (!sdio::cmd52_write(1u, kSbChipClkCsr, req)) return false;
    for (int i = 0; i < 200; ++i) {
        uint8_t v = 0u;
        if (sdio::cmd52_read(1u, kSbChipClkCsr, v) && (v & kClkAlpAvail) != 0u) {
            (void)sdio::cmd52_write(1u, kSbChipClkCsr, kClkForceHwOff | kClkForceAlp);
            udelay(100u);
            (void)sdio::cmd52_write(1u, kSbSdioPullup, 0u);
            return true;
        }
        udelay(1000u);
    }
    return false;
}

bool request_ht_clock_locked() noexcept {
    if (!sdio::cmd52_write(1u, kSbChipClkCsr, kClkHtReq)) return false;
    for (int i = 0; i < 500; ++i) {
        uint8_t v = 0u;
        if (sdio::cmd52_read(1u, kSbChipClkCsr, v) && (v & kClkHtAvail) != 0u) {
            (void)sdio::cmd52_write(1u, kSbChipClkCsr, kClkForceHt);
            udelay(100u);
            return true;
        }
        udelay(1000u);
    }
    return false;
}

// =========================================================================
// PL-368 DMP EROM Core Enumeration & ARM CR4 Reset Control
// =========================================================================
bool ai_core_disable_locked(const CoreInfo &c, uint32_t prereset, uint32_t reset) noexcept {
    if (c.wrap == 0u) return false;
    uint32_t rst = 0u;
    if (!bp_read32_locked(c.wrap + kBcmaResetCtl, rst)) return false;
    if ((rst & 1u) == 0u) {
        (void)bp_write32_locked(c.wrap + kBcmaIoctl, prereset | kBcmaIoctlFgc | kBcmaIoctlClk);
        (void)bp_read32_locked(c.wrap + kBcmaIoctl, rst);
        (void)bp_write32_locked(c.wrap + kBcmaResetCtl, 1u);
        udelay(20u);
        for (int i = 0; i < 50; ++i) {
            if (bp_read32_locked(c.wrap + kBcmaResetCtl, rst) && (rst & 1u) != 0u) break;
            udelay(10u);
        }
    }
    (void)bp_write32_locked(c.wrap + kBcmaIoctl, reset | kBcmaIoctlFgc | kBcmaIoctlClk);
    (void)bp_read32_locked(c.wrap + kBcmaIoctl, rst);
    return true;
}

bool ai_core_reset_locked(const CoreInfo &c, uint32_t prereset, uint32_t reset, uint32_t postreset) noexcept {
    if (!ai_core_disable_locked(c, prereset, reset)) return false;
    uint32_t rst = 0u;
    for (int i = 0; i < 50; ++i) {
        if (!bp_read32_locked(c.wrap + kBcmaResetCtl, rst)) return false;
        if ((rst & 1u) == 0u) break;
        (void)bp_write32_locked(c.wrap + kBcmaResetCtl, 0u);
        udelay(50u);
    }
    (void)bp_write32_locked(c.wrap + kBcmaIoctl, postreset | kBcmaIoctlClk);
    (void)bp_read32_locked(c.wrap + kBcmaIoctl, rst);
    return true;
}

// brcmf_chip_disable_arm(): keep only the HALT bit, then reset the core into a halted state.
bool cr4_set_passive_locked() noexcept {
    uint32_t ioctl = 0u;
    (void)bp_read32_locked(g_wifi->cr4_core.wrap + kBcmaIoctl, ioctl);
    return ai_core_reset_locked(g_wifi->cr4_core, ioctl & kArmCr4CpuHalt, kArmCr4CpuHalt, kArmCr4CpuHalt);
}

bool scan_erom_cores_locked() noexcept {
    uint32_t erom = 0u;
    if (!bp_read32_locked(kChipCommonBase + kCcRegEromPtr, erom)) return false;

    for (uint32_t iter = 0u; iter < 512u; ++iter) {
        uint32_t val = 0u;
        if (!bp_read32_locked(erom, val)) return false;
        erom += 4u;
        const uint8_t dtype = static_cast<uint8_t>(val & 0xFu);
        if (dtype == 0xFu) break;                      // DMP_DESC_EOT
        if ((val & 1u) == 0u || dtype != 1u) continue; // DMP_DESC_COMPONENT

        const uint16_t part = static_cast<uint16_t>((val >> 8) & 0xFFFu);
        uint32_t cid_b = 0u;
        if (!bp_read32_locked(erom, cid_b)) return false;
        erom += 4u;
        if ((cid_b & 0xFu) != 1u) return false;

        const uint8_t rev = static_cast<uint8_t>((cid_b >> 24) & 0xFFu);
        const uint8_t nmw = static_cast<uint8_t>((cid_b >> 14) & 0x1Fu);
        const uint8_t nsw = static_cast<uint8_t>((cid_b >> 19) & 0x1Fu);
        if ((nmw + nsw) == 0u) continue;

        const uint8_t want_wrap = (nmw > 0u) ? 3u : 2u; // MWRAP or SWRAP
        uint32_t regbase = 0u;
        uint32_t wrapbase = 0u;

        for (uint32_t j = 0u; j < 64u && (regbase == 0u || wrapbase == 0u); ++j) {
            uint32_t ad = 0u;
            if (!bp_read32_locked(erom, ad)) return false;
            erom += 4u;
            const uint8_t at = static_cast<uint8_t>(ad & 0xFu);
            if (at == 0xFu || at == 1u) {
                erom -= 4u;
                break;
            }
            if (at != 5u) continue;    // DMP_DESC_ADDRESS
            if (ad & 0x8u) erom += 4u; // 64-bit upper address

            const uint8_t sztype = static_cast<uint8_t>((ad >> 4) & 0x3u);
            if (sztype == 3u) {
                uint32_t szd = 0u;
                if (!bp_read32_locked(erom, szd)) return false;
                erom += 4u;
                if (szd & 0x8u) erom += 4u;
            }
            if (sztype != 0u && sztype != 1u) continue; // 4K or 8K register regions

            const uint8_t stype = static_cast<uint8_t>((ad >> 6) & 0x3u);
            if (regbase == 0u && stype == 0u) regbase = ad & 0xFFFFF000u;
            if (wrapbase == 0u && stype == want_wrap) wrapbase = ad & 0xFFFFF000u;
        }

        const CoreInfo info{part, rev, regbase, wrapbase};
        if (part == kCoreChipCommon && g_wifi->cc_core.base == 0u) g_wifi->cc_core = info;
        if (part == kCoreArmCr4 && g_wifi->cr4_core.base == 0u) g_wifi->cr4_core = info;
        if (part == kCoreSdio && g_wifi->sdio_core.base == 0u) g_wifi->sdio_core = info;
        if (part == kCoreD11 && g_wifi->d11_core.base == 0u) g_wifi->d11_core = info;
    }

    return g_wifi->cr4_core.base != 0u && g_wifi->sdio_core.base != 0u;
}

uint32_t query_cr4_tcm_ramsize_locked() noexcept {
    uint32_t cap = 0u;
    if (!bp_read32_locked(g_wifi->cr4_core.base + kArmCr4Cap, cap)) return 0u;
    const uint32_t totb = (cap & 0xFu) + ((cap >> 4) & 0xFu);
    uint32_t total = 0u;
    for (uint32_t i = 0u; i < totb && i < 32u; ++i) {
        (void)bp_write32_locked(g_wifi->cr4_core.base + kArmCr4BankIdx, i);
        uint32_t binfo = 0u;
        if (!bp_read32_locked(g_wifi->cr4_core.base + kArmCr4BankInfo, binfo)) break;
        const uint32_t mult = (binfo & 0x200u) ? 1024u : 8192u;
        total += ((binfo & 0x7Fu) + 1u) * mult;
    }
    return total;
}

// =========================================================================
// SDPCM + BCDC Framing & RX Event/Data Dispatch
// =========================================================================
void record_scan_bss(const uint8_t *bss, uint32_t len) noexcept {
    // struct brcmf_bss_info_le fixed fields end around offset 124
    if (len < 124u) return;
    const uint8_t ssid_len = bss[18];
    if (ssid_len > 32u) return;

    const uint16_t cap = rd_le16(bss + 16u);
    const uint16_t chanspec = rd_le16(bss + 72u);
    const int16_t rssi = static_cast<int16_t>(rd_le16(bss + 78u));
    // chanspec carries the center channel for 40/80 MHz BSSes; ctl_ch is the primary channel
    const uint8_t channel = bss[88] != 0u ? bss[88] : static_cast<uint8_t>(chanspec & 0xFFu);

    uint32_t sec = (cap & 0x0010u) ? 1u : 0u; // Privacy bit
    const uint16_t ie_off = rd_le16(bss + 116u);
    const uint32_t ie_len = rd_le32(bss + 120u); // __le32 after __le16 ie_offset@116: aligned to 120
    if (ie_off >= 124u && static_cast<uint64_t>(ie_off) + ie_len <= len) {
        uint32_t pos = ie_off;
        const uint32_t end = ie_off + ie_len;
        while (pos + 2u <= end) {
            const uint8_t eid = bss[pos];
            const uint8_t elen = bss[pos + 1u];
            if (pos + 2u + elen > end) break;
            if (eid == 48u) sec |= 2u; // RSN (WPA2/WPA3)
            pos += 2u + elen;
        }
    }

    kpi_IOLockLock(g_wifi->scan_lock);
    uint32_t slot = g_wifi->scan_count;
    for (uint32_t i = 0u; i < g_wifi->scan_count; ++i) {
        bool same = true;
        for (int k = 0; k < 6; ++k) {
            if (g_wifi->scan_entries[i].bssid[k] != bss[8 + k]) {
                same = false;
                break;
            }
        }
        if (same) {
            slot = i;
            break;
        }
    }
    if (slot < kMaxScanResults) {
        ScanEntryOut &e = g_wifi->scan_entries[slot];
        mem_zero(&e, sizeof(e));
        for (int k = 0; k < 6; ++k)
            e.bssid[k] = bss[8 + k];
        e.channel = channel;
        e.ssid_len = ssid_len;
        e.rssi_dbm = rssi;
        e.capability = cap;
        e.security_flags = sec;
        for (uint32_t k = 0u; k < ssid_len; ++k)
            e.ssid[k] = static_cast<char>(bss[19u + k]);
        e.ssid[ssid_len] = '\0';
        if (slot == g_wifi->scan_count) g_wifi->scan_count++;
    }
    kpi_IOLockUnlock(g_wifi->scan_lock);
}

void handle_brcm_event(const uint8_t *eth, uint32_t len) noexcept {
    // 14B ethhdr (ethertype 0x886C) + 10B brcm_ethhdr + 48B brcmf_event_msg_be = 72B
    if (len < 72u) return;
    if (rd_be16(eth + 12u) != 0x886Cu) return;
    if (eth[19] != 0x00u || eth[20] != 0x10u || eth[21] != 0x18u) return;

    const uint8_t *msg = eth + 24u;
    const uint16_t flags = rd_be16(msg + 2u);
    const uint32_t evt = rd_be32(msg + 4u);
    const uint32_t status = rd_be32(msg + 8u);
    const uint32_t datalen = rd_be32(msg + 20u);
    const uint8_t *data = eth + 72u;
    const uint32_t avail = len - 72u;
    const uint32_t dlen = (datalen < avail) ? datalen : avail;

    g_wifi->rx_events++;
    if (evt != kEvtEscanResult) {
        klog("[PI5-WIFI] evt=%u status=%u reason=%u flags=0x%x\n", evt, status, rd_be32(msg + 12u), flags);
    }

    if (evt == kEvtEscanResult) {
        if (status == 8u && dlen >= 12u) { // WLC_E_STATUS_PARTIAL
            const uint32_t bss_cnt = rd_le16(data + 10u);
            if (bss_cnt >= 1u && dlen > 12u) {
                record_scan_bss(data + 12u, dlen - 12u);
            }
        } else {
            g_wifi->scan_status = status;
            g_wifi->scan_active = false;
            klog("[PI5-WIFI] escan done status=%u bsses=%u\n", status, g_wifi->scan_count);
        }
    } else if (evt == kEvtLink) {
        const bool up = (flags & 0x01u) != 0u;
        g_wifi->link_up = up;
        klog("[PI5-WIFI] Event LINK %s (status=%u)\n", up ? "UP" : "DOWN", status);
        if (g_wifi->ifp) {
            kpi_ifnet_set_flags(g_wifi->ifp, up ? kIffRunning : 0u, kIffRunning);
        }
    } else if (evt == kEvtSetSsid) {
        g_wifi->assoc_status = status;
        g_wifi->assoc_done = true;
        klog("[PI5-WIFI] Event SET_SSID status=%u\n", status);
    } else if (evt == kEvtPskSup) {
        // brcmfmac: status 6 (FWSUP_COMPLETED) = 4-way handshake done, data can flow
        g_wifi->psk_sup_status = status;
        klog("[PI5-WIFI] Event PSK_SUP status=%u reason=%u\n", status, rd_be32(msg + 12u));
    } else if (evt == kEvtDisassocInd || evt == kEvtDeauthInd) {
        klog("[PI5-WIFI] Event %s reason=%u\n", evt == kEvtDeauthInd ? "DEAUTH_IND" : "DISASSOC_IND",
             rd_be32(msg + 12u));
        g_wifi->link_up = false;
        if (g_wifi->ifp) kpi_ifnet_set_flags(g_wifi->ifp, 0u, kIffRunning);
    }
}

void deliver_eth_to_bsd(const uint8_t *eth, uint32_t len) noexcept {
    if (len >= 14u && rd_be16(eth + 12u) == 0x888Eu) {
        klog("[PI5-WIFI] EAPOL rx len=%u (handshake frame delivered to host)\n", len);
    }
    if (!g_wifi->ifp || len < 14u || len > 1522u) return;

    // One contiguous buffer: with maxchunks == nullptr xnu may return a chain of small mbufs, and the
    // linear copy below would then overrun into the next mbuf's header (MCHECK m_type panic on free).
    mbuf_t m = nullptr;
    unsigned int one_chunk = 1u;
    if (kpi_mbuf_allocpacket(kMbufDontWait, len + 2u, &one_chunk, &m) != 0 || !m) return;
    if (kpi_mbuf_next(m) != nullptr) {
        kpi_mbuf_freem(m);
        return;
    }

    auto *raw = static_cast<uint8_t *>(kpi_mbuf_data(m));
    uint8_t *hdr = raw + 2u;
    wifi_perf::fast_copy(hdr, eth, len);

    kpi_mbuf_pkthdr_setheader(m, hdr);
    kpi_mbuf_setdata(m, hdr + 14u, len - 14u);
    kpi_mbuf_pkthdr_setlen(m, len - 14u);
    kpi_mbuf_pkthdr_setrcvif(m, g_wifi->ifp);
    kpi_mbuf_setnextpkt(m, nullptr);

    // Callers hold bus_lock. Neither the BPF tap nor the stack may run under it: bpf_tap_in takes BPF's lock,
    // which a BPF writer (the malum-wifi supplicant) holds while its frame reaches wifi_if_output -> bus_lock
    // (ABBA deadlock), and the stack may answer synchronously through wifi_if_output. flush_rx_queue() delivers.
    if (g_wifi->rxq_count >= sizeof(g_wifi->rxq) / sizeof(g_wifi->rxq[0])) {
        kpi_mbuf_freem(m);
        g_wifi->rx_errors++;
        g_wifi->rx_drop_qfull++;
        return;
    }
    g_wifi->rxq[g_wifi->rxq_count++] = m;
    g_wifi->rxq_bytes += len;
    g_wifi->rx_packets++;
}

// Tap and deliver queued receive packets. Must be called WITHOUT bus_lock held.
void flush_rx_queue() noexcept {
    if (!g_wifi || !g_wifi->ifp) return;
    mbuf_t q[sizeof(g_wifi->rxq) / sizeof(g_wifi->rxq[0])];
    kpi_IOLockLock(g_wifi->bus_lock);
    const uint32_t n = g_wifi->rxq_count;
    ifnet_stat_increment_param st{};
    st.packets_in = n;
    st.bytes_in = g_wifi->rxq_bytes;
    for (uint32_t i = 0u; i < n; ++i)
        q[i] = g_wifi->rxq[i];
    g_wifi->rxq_count = 0u;
    g_wifi->rxq_bytes = 0u;
    kpi_IOLockUnlock(g_wifi->bus_lock);
    if (n == 0u) return;
    for (uint32_t i = 0u; i < n; ++i) {
        // mbuf data starts right after the 14-byte Ethernet header (set in deliver_eth_to_bsd)
        kpi_bpf_tap_in(g_wifi->ifp, kDltEn10mb, q[i], static_cast<uint8_t *>(kpi_mbuf_data(q[i])) - 14u, 14u);
        if (i > 0u) kpi_mbuf_setnextpkt(q[i - 1u], q[i]);
    }
    kpi_ifnet_input_extended(g_wifi->ifp, q[0], q[n - 1u], &st);
}

// Poll and drain one pending SDPCM frame from SDIO Function 2 (caller holds bus_lock).
bool poll_one_rx_frame_locked() noexcept {
    constexpr uint32_t kFirstRead = wifi_perf::kSdpcmFirstRead;
    uint8_t *rx = g_wifi->rx_buf;
    if (!sdio::cmd53_read(2u, 0u, false, rx, kFirstRead)) return false;

    const uint16_t len = rd_le16(rx + 0u);
    const uint16_t check = rd_le16(rx + 2u);
    if (len == 0u && check == 0u) return false;
    if (static_cast<uint16_t>(len ^ check) != 0xFFFFu || len < kSdpcmHdrLen || len > kMaxRxFrameBytes) {
        // Abort bad frame cleanly
        g_wifi->rx_errors++;
        g_wifi->rx_bad_hdr++;
        (void)sdio::cmd52_write(1u, kSbFrameCtrl, 0x01u); // SFC_RF_TERM
        return false;
    }

    const uint32_t sw0 = rd_le32(rx + 4u);
    const uint8_t chan = static_cast<uint8_t>((sw0 >> 8) & 0x0Fu);
    const uint8_t doff = static_cast<uint8_t>((sw0 >> 24) & 0xFFu);
    // brcmf_sdio_hdparse: hw header byte 9 = tx window; ignore implausible jumps (> 0x40)
    const uint8_t win = rx[9];
    if (static_cast<uint8_t>(win - g_wifi->tx_seq) <= 0x40u) g_wifi->tx_max = win;

    const uint32_t rd_rem =
        wifi_perf::sdpcm_rx_tail_bytes(len, kFirstRead, kF2BlockBytes, sizeof(g_wifi->rx_buf));
    if (rd_rem > 0u && !sdio::cmd53_read(2u, 0u, false, rx + kFirstRead, rd_rem)) {
        g_wifi->rx_errors++;
        g_wifi->rx_read_fail++;
        (void)sdio::cmd52_write(1u, kSbFrameCtrl, 0x01u);
        return false;
    }

    g_wifi->rx_read_bytes += kFirstRead + rd_rem;
    if (doff < kSdpcmHdrLen || doff > len) return true;
    const uint8_t *payload = rx + doff;
    const uint32_t plen = len - doff;

    if (chan == kSdpcmChanCtrl) {
        if (plen >= sizeof(BcdcDcmdHdr)) {
            const uint32_t copy_len = (plen < sizeof(g_wifi->ctrl_reply)) ? plen : sizeof(g_wifi->ctrl_reply);
            for (uint32_t i = 0u; i < copy_len; ++i)
                g_wifi->ctrl_reply[i] = payload[i];
            g_wifi->ctrl_reply_len = copy_len;
            g_wifi->ctrl_reply_id = static_cast<uint16_t>(rd_le32(payload + 8u) >> 16);
            g_wifi->ctrl_reply_ready = true;
        }
    } else if (chan == kSdpcmChanEvent || chan == kSdpcmChanData) {
        // BCDC 4-byte header + optional firmware signal words (data_offset * 4)
        if (plen > 4u) {
            const uint32_t bcdc_skip = 4u + static_cast<uint32_t>(payload[3]) * 4u;
            if (bcdc_skip < plen) {
                const uint8_t *eth = payload + bcdc_skip;
                const uint32_t eth_len = plen - bcdc_skip;
                if (eth_len >= 14u && rd_be16(eth + 12u) == 0x886Cu) {
                    handle_brcm_event(eth, eth_len);
                } else if (chan == kSdpcmChanData) {
                    deliver_eth_to_bsd(eth, eth_len);
                }
            }
        }
    }
    return true;
}

// Transmit a payload already placed at g_wifi->tx_buf + kSdpcmHdrLen (caller holds bus_lock).
bool send_sdpcm_txbuf_locked(uint8_t chan, uint32_t plen) noexcept {
    const uint32_t raw_len = kSdpcmHdrLen + plen;
    const uint32_t xfer_len = wifi_perf::sdpcm_tx_xfer_len(raw_len, kF2BlockBytes);
    if (xfer_len == 0u || xfer_len > sizeof(g_wifi->tx_buf)) return false;

    // brcmf_sdio_txctl / data_ok: only send while tx_seq is inside the chip's credit window.
    auto has_credit = [] {
        const uint8_t d = static_cast<uint8_t>(g_wifi->tx_max - g_wifi->tx_seq);
        return d != 0u && (d & 0x80u) == 0u;
    };
    if (!has_credit()) {
        g_wifi->tx_credit_waits++;
        for (int i = 0; i < 1000 && !has_credit(); ++i) {
            if (!poll_one_rx_frame_locked()) udelay(100u);
        }
        if (!has_credit()) return false;
    }

    uint8_t *f = g_wifi->tx_buf;
    wr_le16(f + 0u, static_cast<uint16_t>(raw_len));
    wr_le16(f + 2u, static_cast<uint16_t>(~raw_len));
    const uint32_t sw0 = static_cast<uint32_t>(g_wifi->tx_seq) | (static_cast<uint32_t>(chan & 0xFu) << 8) |
                         (static_cast<uint32_t>(kSdpcmHdrLen) << 24);
    wr_le32(f + 4u, sw0);
    wr_le32(f + 8u, 0u);
    if (xfer_len > raw_len) {
        mem_zero(f + raw_len, xfer_len - raw_len);
    }

    if (!sdio::cmd53_write(2u, 0u, false, f, xfer_len)) return false;
    g_wifi->tx_seq = static_cast<uint8_t>(g_wifi->tx_seq + 1u);
    return true;
}

bool send_sdpcm_frame_locked(uint8_t chan, const uint8_t *payload, uint32_t plen) noexcept {
    if (kSdpcmHdrLen + plen > sizeof(g_wifi->tx_buf)) return false;
    wifi_perf::fast_copy(g_wifi->tx_buf + kSdpcmHdrLen, payload, plen);
    return send_sdpcm_txbuf_locked(chan, plen);
}

bool bcdc_dcmd_wait_locked(bool set, uint32_t cmd, void *buf, uint32_t len, uint32_t *out_status,
                           uint32_t *polls) noexcept {
    if (len > kMaxIoctlPayload) return false;
    const uint16_t rid = ++g_wifi->req_id;

    uint8_t req[sizeof(BcdcDcmdHdr) + kMaxIoctlPayload];
    wr_le32(req + 0u, cmd);
    wr_le32(req + 4u, len);
    wr_le32(req + 8u, (static_cast<uint32_t>(rid) << 16) | (set ? kBcdcDcmdSet : 0u));
    wr_le32(req + 12u, 0u);
    if (buf && len > 0u) {
        const auto *src = static_cast<const uint8_t *>(buf);
        for (uint32_t i = 0u; i < len; ++i)
            req[16u + i] = src[i];
    }

    g_wifi->ctrl_reply_ready = false;
    if (!send_sdpcm_frame_locked(kSdpcmChanCtrl, req, 16u + len)) return false;

    for (int wait = 0; wait < 400; ++wait) {
        for (int burst = 0; burst < 16; ++burst) {
            if (!poll_one_rx_frame_locked()) break;
            ++*polls;
            if (g_wifi->ctrl_reply_ready && g_wifi->ctrl_reply_id == rid) {
                const uint32_t rflags = rd_le32(g_wifi->ctrl_reply + 8u);
                const uint32_t rstat = rd_le32(g_wifi->ctrl_reply + 12u);
                if (out_status) *out_status = rstat;
                if (!set && buf && len > 0u && g_wifi->ctrl_reply_len > 16u) {
                    const uint32_t copy =
                        ((g_wifi->ctrl_reply_len - 16u) < len) ? (g_wifi->ctrl_reply_len - 16u) : len;
                    auto *dst = static_cast<uint8_t *>(buf);
                    for (uint32_t i = 0u; i < copy; ++i)
                        dst[i] = g_wifi->ctrl_reply[16u + i];
                }
                return (rflags & kBcdcDcmdError) == 0u;
            }
        }
        udelay(2000u);
    }
    return false;
}

// Firmware ioctl under bus_lock. The receive path cannot hand frames to the stack until this returns, so
// any call slower than 20 ms is logged (iovar name, time, frames polled meanwhile, result).
bool bcdc_dcmd_locked(bool set, uint32_t cmd, void *buf, uint32_t len,
                      uint32_t *out_status = nullptr) noexcept {
    const uint64_t t0 = now_usec();
    uint32_t polls = 0u;
    const bool ok = bcdc_dcmd_wait_locked(set, cmd, buf, len, out_status, &polls);
    const uint64_t dt = now_usec() - t0;
    if (dt > 20000u) {
        char name[17] = {};
        if ((cmd == kWlcSetVar || cmd == kWlcGetVar) && buf) {
            const auto *b = static_cast<const char *>(buf);
            for (int i = 0; i < 16 && b[i] >= 0x20 && b[i] < 0x7f; ++i)
                name[i] = b[i];
        }
        klog("[PI5-WIFI] slow dcmd cmd=%u%s%s set=%d took %llu us polls=%u ok=%d\n", cmd, name[0] ? " " : "",
             name, set ? 1 : 0, static_cast<unsigned long long>(dt), polls, ok ? 1 : 0);
    }
    return ok;
}

bool iovar_set_locked(const char *name, const void *data, uint32_t data_len) noexcept {
    uint32_t nlen = 0u;
    while (name[nlen] != '\0' && nlen < 64u)
        nlen++;
    nlen++; // include NUL
    if (nlen + data_len > kMaxIoctlPayload) return false;

    uint8_t buf[kMaxIoctlPayload];
    for (uint32_t i = 0u; i < nlen; ++i)
        buf[i] = static_cast<uint8_t>(name[i]);
    const auto *src = static_cast<const uint8_t *>(data);
    for (uint32_t i = 0u; i < data_len; ++i)
        buf[nlen + i] = src[i];
    return bcdc_dcmd_locked(true, kWlcSetVar, buf, nlen + data_len);
}

bool iovar_get_locked(const char *name, void *out, uint32_t out_len) noexcept {
    uint32_t nlen = 0u;
    while (name[nlen] != '\0' && nlen < 64u)
        nlen++;
    nlen++;
    const uint32_t total = (nlen > out_len) ? nlen : out_len;
    if (total > kMaxIoctlPayload) return false;

    uint8_t buf[kMaxIoctlPayload];
    mem_zero(buf, total);
    for (uint32_t i = 0u; i < nlen; ++i)
        buf[i] = static_cast<uint8_t>(name[i]);
    if (!bcdc_dcmd_locked(false, kWlcGetVar, buf, total)) return false;
    auto *dst = static_cast<uint8_t *>(out);
    for (uint32_t i = 0u; i < out_len; ++i)
        dst[i] = buf[i];
    return true;
}

bool iovar_set_u32_locked(const char *name, uint32_t val) noexcept {
    uint8_t b[4];
    wr_le32(b, val);
    return iovar_set_locked(name, b, 4u);
}

// =========================================================================
// BSD `en1` Network Interface Integration
// =========================================================================
errno_t wifi_if_output(ifnet_t ifp, mbuf_t m) noexcept {
    if (!m) return 0;
    if (!g_wifi || !g_wifi->fw_booted) {
        kpi_mbuf_freem(m);
        return 0;
    }
    const size_t total = kpi_mbuf_pkthdr_len(m);
    if (total < 14u || total > 1522u) {
        kpi_mbuf_freem(m);
        kpi_ifnet_stat_increment_out(ifp, 0u, 0u, 1u);
        return 0;
    }

    kpi_bpf_tap_out(ifp, kDltEn10mb, m, nullptr, 0u);

    kpi_IOLockLock(g_wifi->bus_lock);
    uint8_t *bcdc = g_wifi->tx_buf + kSdpcmHdrLen;
    // 4-byte BCDC data header: ver=2, priority=0, ifidx=0, data_offset=0
    bcdc[0] = static_cast<uint8_t>(kBcdcProtoVer << 4);
    bcdc[1] = 0u;
    bcdc[2] = 0u;
    bcdc[3] = 0u;

    uint8_t *dst = bcdc + 4u;
    uint32_t copied = 0u;
    for (mbuf_t cur = m; cur && copied < total; cur = kpi_mbuf_next(cur)) {
        const size_t clen = kpi_mbuf_len(cur);
        const auto *src = static_cast<const uint8_t *>(kpi_mbuf_data(cur));
        const size_t take = (copied + clen <= total) ? clen : (total - copied);
        wifi_perf::fast_copy(dst + copied, src, take);
        copied += static_cast<uint32_t>(take);
    }
    const bool eapol = copied >= 14u && rd_be16(dst + 12u) == 0x888Eu;
    bool ok = false;
    if (g_wifi->link_up || eapol) {
        ok = send_sdpcm_txbuf_locked(kSdpcmChanData, 4u + copied);
    }
    kpi_IOLockUnlock(g_wifi->bus_lock);
    kpi_mbuf_freem(m);
    if (eapol) klog("[PI5-WIFI] EAPOL tx len=%u\n", copied);

    if (ok) {
        g_wifi->tx_packets++;
        kpi_ifnet_stat_increment_out(ifp, 1u, copied, 0u);
    } else {
        kpi_ifnet_stat_increment_out(ifp, 0u, 0u, 1u);
    }
    return 0;
}

errno_t wifi_if_ioctl(ifnet_t ifp, unsigned long cmd, void *) noexcept {
    if (cmd == kSiocSifFlags || cmd == kSiocSifAddr || cmd == kSiocAddMulti || cmd == kSiocDelMulti) {
        if (g_wifi && g_wifi->link_up) {
            kpi_ifnet_set_flags(ifp, kIffRunning, kIffRunning);
        }
        return 0;
    }
    return 0;
}

errno_t wifi_if_set_bpf_tap(ifnet_t, uint32_t, void *) noexcept {
    return 0;
}
void wifi_if_detach(ifnet_t) noexcept {}

void attach_bsd_en1() noexcept {
    if (g_wifi->ifp) return;

    ifnet_init_params p{};
    p.uniqueid = "malum-pi5-cyw43455-wifi";
    p.uniqueid_len = 23u;
    p.name = "en";
    p.unit = 1u;
    p.family = kIfFamilyEthernet;
    p.type = kIfTypeEthernet;
    p.output = wifi_if_output;
    p.demux = kpi_ether_demux;
    p.add_proto = kpi_ether_add_proto;
    p.del_proto = kpi_ether_del_proto;
    p.check_multi = kpi_ether_check_multi;
    p.framer = kpi_ether_frameout;
    p.ioctl = wifi_if_ioctl;
    p.set_bpf_tap = wifi_if_set_bpf_tap;
    p.detach = wifi_if_detach;
    p.broadcast_addr = "\xFF\xFF\xFF\xFF\xFF\xFF";
    p.broadcast_len = 6u;

    ifnet_t ifp = nullptr;
    if (kpi_ifnet_allocate(&p, &ifp) != 0 || !ifp) {
        klog("[PI5-WIFI] ifnet_allocate(en1) failed\n");
        return;
    }

    kpi_ifnet_set_mtu(ifp, 1500u);
    kpi_ifnet_set_baudrate(ifp, 150000000ULL);
    kpi_ifnet_set_addrlen(ifp, 6u);
    kpi_ifnet_set_hdrlen(ifp, 14u);
    kpi_ifnet_set_flags(ifp, kIffBroadcast | kIffSimplex | kIffMulticast | kIffUp, 0xFFFFu);

    sockaddr_dl ll{};
    ll.sdl_len = sizeof(ll);
    ll.sdl_family = 18u; // AF_LINK
    ll.sdl_type = kIfTypeEthernet;
    ll.sdl_alen = 6u;
    for (int i = 0; i < 6; ++i)
        ll.sdl_data[i] = static_cast<char>(g_wifi->mac[i]);

    if (kpi_ifnet_attach(ifp, &ll) != 0) {
        klog("[PI5-WIFI] ifnet_attach(en1) failed\n");
        return;
    }
    kpi_bpfattach(ifp, kDltEn10mb, 14u);
    g_wifi->ifp = ifp;
    klog("[PI5-WIFI] Attached native BSD interface en1 MAC=%02x:%02x:%02x:%02x:%02x:%02x\n", g_wifi->mac[0],
         g_wifi->mac[1], g_wifi->mac[2], g_wifi->mac[3], g_wifi->mac[4], g_wifi->mac[5]);
}

inline constexpr uint32_t kRxFramesPerWake = wifi_perf::kRxFramesPerWake;

void wifi_rx_worker(void *) noexcept {
    // Under a saturated userspace (load ~170 at first boot) a timeshare worker woke ~once per 5 s, so EAPOL
    // frames reached the supplicant seconds late and the AP deauthenticated us. 2 ms period, 0.5 ms budget.
    const int rt = make_current_thread_realtime(2000u, 500u);
    klog("[PI5-WIFI] rx worker real-time policy %s (kr=%d)\n", rt == 0 ? "on" : "FAILED", rt);
    uint64_t last_beat = 0u;
    uint32_t consecutive_bursts = 0u;
    while (true) {
        uint32_t drained = 0u;
        const bool active = g_wifi && g_wifi->fw_booted && (g_wifi->link_up || g_wifi->scan_active);
        if (g_wifi && g_wifi->fw_booted) {
            kpi_IOLockLock(g_wifi->bus_lock);
            const bool irq_pending = sdio::card_irq_pending();
            if (irq_pending || g_wifi->scan_active || g_wifi->link_up) {
                uint32_t intst = 0u;
                if (irq_pending && bp_read32_locked(g_wifi->sdio_core.base + kSdRegIntStatus, intst) &&
                    intst != 0u) {
                    (void)bp_write32_locked(g_wifi->sdio_core.base + kSdRegIntStatus, intst);
                }
                const uint64_t r0 = now_usec();
                if (!g_wifi->rx_prof_start_us && g_wifi->link_up) g_wifi->rx_prof_start_us = r0;
                while (drained < kRxFramesPerWake && poll_one_rx_frame_locked())
                    ++drained;
                g_wifi->rx_read_us += now_usec() - r0;
                g_wifi->rx_cycles++;
                if (drained == kRxFramesPerWake) g_wifi->rx_cap_hits++;
            }
            kpi_IOLockUnlock(g_wifi->bus_lock);
            flush_rx_queue();
            // Heartbeat while associated: shows on the UART whether this worker and the credit window are alive.
            const uint64_t now = now_usec();
            if (g_wifi->link_up && now - last_beat >= 5000000u) {
                last_beat = now;
                klog("[PI5-WIFI] beat tx=%u rx=%u rx_err=%u (qfull=%u hdr=%u rd=%u) credit_waits=%u seq=%u "
                     "max=%u "
                     "cycles=%u cap=%u rd_us=%llu rd_bytes=%llu\n",
                     g_wifi->tx_packets, g_wifi->rx_packets, g_wifi->rx_errors, g_wifi->rx_drop_qfull,
                     g_wifi->rx_bad_hdr, g_wifi->rx_read_fail, g_wifi->tx_credit_waits, g_wifi->tx_seq,
                     g_wifi->tx_max, g_wifi->rx_cycles, g_wifi->rx_cap_hits,
                     static_cast<unsigned long long>(g_wifi->rx_read_us),
                     static_cast<unsigned long long>(g_wifi->rx_read_bytes));
            }
        }
        const uint32_t sleep_ms =
            wifi_perf::rx_worker_sleep_ms(active, drained, kRxFramesPerWake, consecutive_bursts);
        if (sleep_ms == 0u) {
            ++consecutive_bursts;
        } else {
            consecutive_bursts = 0u;
            kpi_IOSleep(sleep_ms);
        }
    }
}

// =========================================================================
// Firmware Upload + ARM CR4 Boot + SDIO F2 Activation
// =========================================================================
void upload_clm_locked() noexcept {
    if (!g_wifi->clm_buf || g_wifi->clm_len == 0u) return;
    // brcmf_dload_data_le: flag(2), dload_type(2), len(4), crc(4), data[]
    constexpr uint32_t kChunkMax = 1400u;
    uint8_t msg[8u + 12u + kChunkMax];
    // iovar prefix "clmload\0" (8 bytes)
    const char kVar[8] = {'c', 'l', 'm', 'l', 'o', 'a', 'd', '\0'};
    for (int i = 0; i < 8; ++i)
        msg[i] = static_cast<uint8_t>(kVar[i]);

    uint32_t off = 0u;
    uint16_t flag = 0x0002u; // DL_BEGIN
    while (off < g_wifi->clm_len) {
        uint32_t chunk = g_wifi->clm_len - off;
        if (chunk > kChunkMax) {
            chunk = kChunkMax;
        } else {
            flag |= 0x0004u; // DL_END
        }
        wr_le16(msg + 8u, static_cast<uint16_t>(flag | (1u << 12))); // DLOAD_HANDLER_VER << 12
        wr_le16(msg + 10u, 2u);                                      // DL_TYPE_CLM
        wr_le32(msg + 12u, chunk);
        wr_le32(msg + 16u, 0u);
        for (uint32_t i = 0u; i < chunk; ++i)
            msg[20u + i] = g_wifi->clm_buf[off + i];
        if (!bcdc_dcmd_locked(true, kWlcSetVar, msg, 20u + chunk)) {
            klog("[PI5-WIFI] CLM chunk @ %u failed\n", off);
            return;
        }
        flag = 0u;
        off += chunk;
    }
    klog("[PI5-WIFI] CLM regulatory blob loaded (%u bytes)\n", g_wifi->clm_len);
}

bool boot_firmware() noexcept {
    if (!g_wifi || !g_wifi->hw_ready || !g_wifi->fw_buf || g_wifi->fw_len < 64u || !g_wifi->nvram_buf ||
        g_wifi->nvram_len < 8u) {
        return false;
    }

    kpi_IOLockLock(g_wifi->bus_lock);
    g_wifi->tx_seq = 0u;
    g_wifi->tx_max = 4u; // brcmfmac's initial window until the chip reports one
    g_wifi->scan_status = 0xFFFFFFFFu;
    g_wifi->psk_sup_status = 0xFFFFFFFFu;

    // 1. Put ARM CR4 & D11 into passive reset, ensure ALP clock active
    (void)request_alp_clock_locked();
    (void)cr4_set_passive_locked();
    if (g_wifi->d11_core.wrap != 0u) {
        (void)ai_core_disable_locked(g_wifi->d11_core, kD11PhyReset | kD11PhyClkEn, kD11PhyClkEn);
    }

    const uint32_t rstvec = rd_le32(g_wifi->fw_buf);
    const uint32_t nvram_addr = g_wifi->ram_base + g_wifi->ram_size - g_wifi->nvram_len;

    klog("[PI5-WIFI] Uploading FW (%u B @ 0x%x) + NVRAM (%u B @ 0x%x) rstvec=0x%08x...\n", g_wifi->fw_len,
         g_wifi->ram_base, g_wifi->nvram_len, nvram_addr, rstvec);

    bool ok = bp_ram_xfer_locked(true, g_wifi->ram_base, g_wifi->fw_buf, g_wifi->fw_len) &&
              bp_ram_xfer_locked(true, nvram_addr, g_wifi->nvram_buf, g_wifi->nvram_len);

    if (ok) {
        // Clear SDIO core interrupts & write reset vector to address 0 (brcmf_sdio_buscore_activate)
        (void)bp_write32_locked(g_wifi->sdio_core.base + kSdRegIntStatus, 0xFFFFFFFFu);
        uint8_t rv[4];
        wr_le32(rv, rstvec);
        ok = bp_ram_xfer_locked(true, 0u, rv, 4u);
    }

    if (ok) {
        // Release ARM CR4 reset so CYW43455 FullMAC firmware boots
        ok = ai_core_reset_locked(g_wifi->cr4_core, kArmCr4CpuHalt, 0u, 0u);
    }

    if (ok) {
        udelay(50000u);
        (void)request_ht_clock_locked();
        (void)bp_write32_locked(g_wifi->sdio_core.base + kSdRegToSbMboxData, kSdpcmProtVersion << 16);
        ok = sdio::set_func_enable(2u, true, 3000u);
    }

    if (ok) {
        (void)bp_write32_locked(g_wifi->sdio_core.base + kSdRegHostIntMask, kSdHostIntMask);
        (void)sdio::cmd52_write(1u, kSbWatermark, kCy43455F2Watermark);
        uint8_t devctl = 0u;
        if (sdio::cmd52_read(1u, kSbDeviceCtl, devctl)) {
            (void)sdio::cmd52_write(1u, kSbDeviceCtl, static_cast<uint8_t>(devctl | kDevCtlF2WmEnab));
        }
        (void)sdio::cmd52_write(1u, kSbMesBusyCtrl, kCy43455MesBusyCtrl);
        (void)sdio::cmd52_write(1u, kSbChipClkCsr, kClkHtReq);

        // Drain any boot announcement frames and query factory MAC address
        udelay(50000u);
        for (int i = 0; i < 8; ++i) {
            if (!poll_one_rx_frame_locked()) break;
        }

        uint8_t mac[6] = {};
        if (iovar_get_locked("cur_etheraddr", mac, 6u)) {
            for (int i = 0; i < 6; ++i)
                g_wifi->mac[i] = mac[i];
        }
        // The NVRAM file only carries a placeholder MAC. Raspberry Pi boards assign the Wi-Fi MAC as the
        // board (Ethernet) MAC + 1; the firmware normally passes it to Linux via the device tree.
        uint8_t board[6] = {};
        if (mbox::get_board_mac(board)) {
            uint32_t nic =
                (static_cast<uint32_t>(board[3]) << 16) | (static_cast<uint32_t>(board[4]) << 8) | board[5];
            nic = (nic + 1u) & 0xFFFFFFu;
            uint8_t want[6] = {board[0],
                               board[1],
                               board[2],
                               static_cast<uint8_t>(nic >> 16),
                               static_cast<uint8_t>(nic >> 8),
                               static_cast<uint8_t>(nic)};
            if (iovar_set_locked("cur_etheraddr", want, 6u)) {
                for (int i = 0; i < 6; ++i)
                    g_wifi->mac[i] = want[i];
            } else {
                klog("[PI5-WIFI] cur_etheraddr set failed; keeping NVRAM MAC\n");
            }
        } else {
            klog("[PI5-WIFI] board MAC unavailable from mailbox; keeping NVRAM MAC\n");
        }
        upload_clm_locked();

        // Enable event_msgs for LINK, SET_SSID, DISASSOC_IND, DEAUTH_IND, PSK_SUP, ESCAN_RESULT
        uint8_t evmask[24] = {};
        auto set_evt_bit = [&](uint32_t e) { evmask[e / 8u] |= static_cast<uint8_t>(1u << (e % 8u)); };
        set_evt_bit(kEvtSetSsid);
        set_evt_bit(kEvtDeauthInd);
        set_evt_bit(kEvtDisassocInd);
        set_evt_bit(kEvtLink);
        set_evt_bit(kEvtPskSup);
        set_evt_bit(kEvtEscanResult);
        set_evt_bit(kEvtJoin);
        set_evt_bit(kEvtAuth);
        set_evt_bit(kEvtAssoc);
        set_evt_bit(kEvtReassoc);
        (void)iovar_set_locked("event_msgs", evmask, sizeof(evmask));
        (void)iovar_set_u32_locked("mpc", 0u);
        (void)iovar_set_u32_locked("roam_off", 1u);
        (void)iovar_set_u32_locked("bus:txglom", 0u);
        (void)bcdc_dcmd_locked(true, kWlcUp, nullptr, 0u);

        char ver[128] = {};
        if (iovar_get_locked("ver", ver, sizeof(ver) - 1u)) {
            for (char &c : ver) {
                if (c == '\n' || c == '\r') c = ' ';
            }
            klog("[PI5-WIFI] FW LIVE! ver=\"%s\" MAC=%02x:%02x:%02x:%02x:%02x:%02x\n", ver, g_wifi->mac[0],
                 g_wifi->mac[1], g_wifi->mac[2], g_wifi->mac[3], g_wifi->mac[4], g_wifi->mac[5]);
        }
        char cap[256] = {};
        if (iovar_get_locked("cap", cap, sizeof(cap) - 1u)) {
            for (char &c : cap) {
                if (c == '\n' || c == '\r') c = ' ';
            }
            klog("[PI5-WIFI] cap=\"%s\"\n", cap);
        }
        g_wifi->fw_booted = true;
    }

    kpi_IOLockUnlock(g_wifi->bus_lock);

    if (!ok) {
        klog("[PI5-WIFI] Firmware boot failed\n");
        return false;
    }

    attach_bsd_en1();
    if (g_svc) {
        kpi_IORegistryEntry_setPropU64(g_svc, "FirmwareBooted", 1u, 32u);
    }
    if (!g_wifi->worker_started) {
        g_wifi->worker_started = true;
        (void)kpi_IOCreateThread(wifi_rx_worker, nullptr);
    }
    return true;
}

bool start_escan() noexcept {
    if (!g_wifi || !g_wifi->fw_booted) return false;

    kpi_IOLockLock(g_wifi->scan_lock);
    g_wifi->scan_count = 0u;
    g_wifi->scan_active = true;
    g_wifi->scan_status = 0xFFFFFFFFu;
    kpi_IOLockUnlock(g_wifi->scan_lock);

    // struct brcmf_escan_params_le (version=1, action=START(1), sync_id=0x1234, scan_params_le)
    uint8_t ep[8u + 64u] = {};
    wr_le32(ep + 0u, 1u);      // version
    wr_le16(ep + 4u, 1u);      // WL_ESCAN_ACTION_START
    wr_le16(ep + 6u, 0x1234u); // sync_id
    // scan_params_le starts at ep+8: ssid_le(36B=0), bssid(6B=FF), bss_type(2=ANY), scan_type(0)
    for (int i = 0; i < 6; ++i)
        ep[8u + 36u + i] = 0xFFu;
    ep[8u + 42u] = 2u; // DOT11_BSSTYPE_ANY
    ep[8u + 43u] = 0u;
    wr_le32(ep + 8u + 44u, 0xFFFFFFFFu); // nprobes default
    wr_le32(ep + 8u + 48u, 0xFFFFFFFFu); // active_time default
    wr_le32(ep + 8u + 52u, 0xFFFFFFFFu); // passive_time default
    wr_le32(ep + 8u + 56u, 0xFFFFFFFFu); // home_time default
    wr_le32(ep + 8u + 60u, 0u);          // channel_num=0 -> all 2.4 & 5 GHz channels

    kpi_IOLockLock(g_wifi->bus_lock);
    const bool ok = iovar_set_locked("escan", ep, sizeof(ep));
    kpi_IOLockUnlock(g_wifi->bus_lock);
    if (!ok) g_wifi->scan_active = false;
    return ok;
}

bool join_network(const JoinReqIn &req) noexcept {
    if (!g_wifi || !g_wifi->fw_booted || req.ssid_len == 0u || req.ssid_len > 32u || req.psk_len > 64u) {
        return false;
    }

    kpi_IOLockLock(g_wifi->bus_lock);
    g_wifi->link_up = false;
    g_wifi->psk_sup_status = 0xFFFFFFFFu;
    g_wifi->assoc_done = false;
    g_wifi->assoc_status = 0xFFFFFFFFu;

    uint32_t infra = 1u;
    uint32_t auth = 0u;                                    // Open system 802.11 auth
    uint32_t wsec = (req.security != 0u) ? 4u : 0u;        // AES_ENABLED=4
    uint32_t wpa_auth = (req.security != 0u) ? 0x80u : 0u; // WPA2_AUTH_PSK=0x80

    const bool r_infra = bcdc_dcmd_locked(true, kWlcSetInfra, &infra, 4u);
    const bool r_auth = bcdc_dcmd_locked(true, kWlcSetAuth, &auth, 4u);
    const bool r_wsec = bcdc_dcmd_locked(true, kWlcSetWsec, &wsec, 4u);
    const bool r_sup = iovar_set_u32_locked("sup_wpa", req.security != 0u ? 1u : 0u);
    const bool r_wpa = bcdc_dcmd_locked(true, kWlcSetWpaAuth, &wpa_auth, 4u);
    bool r_ie = true;

    if (req.security != 0u) {
        // No in-dongle supplicant on this firmware (sup_wpa/WSEC_PMK are rejected): the host runs the
        // 4-way handshake, as brcmfmac + wpa_supplicant do; the firmware only needs our RSN IE.
        r_ie = iovar_set_locked("wpaie", kRsnIePskCcmp, sizeof(kRsnIePskCcmp));
    }
    uint8_t ssid_cmd[36] = {};
    wr_le32(ssid_cmd + 0u, req.ssid_len);
    for (uint32_t i = 0u; i < req.ssid_len; ++i) {
        ssid_cmd[4u + i] = static_cast<uint8_t>(req.ssid[i]);
        g_wifi->ssid[i] = req.ssid[i];
    }
    g_wifi->ssid[req.ssid_len] = '\0';

    const bool ok = bcdc_dcmd_locked(true, kWlcSetSsid, ssid_cmd, sizeof(ssid_cmd));
    klog("[PI5-WIFI] join \"%s\": infra=%d auth=%d wsec=%d sup_wpa=%d wpa_auth=%d wpaie=%d set_ssid=%d\n",
         g_wifi->ssid, r_infra, r_auth, r_wsec, r_sup, r_wpa, r_ie, ok);
    kpi_IOLockUnlock(g_wifi->bus_lock);
    return ok;
}

// =========================================================================
// MalumPi5WiFi IOService & Strictly-Validated IOUserClient
// =========================================================================
const OSMetaClass *svc_getMetaClass(const void *) noexcept {
    return g_svc_meta.as_meta();
}
const OSMetaClass *uc_getMetaClass(const void *) noexcept {
    return g_uc_meta.as_meta();
}
OSObject *obj_alloc_null(const OSMetaClass *) noexcept {
    return nullptr;
}
void obj_dtor_noop(void *) noexcept {}

bool uc_initWithTask4(void *self, task_t task, void *sec, uint32_t type, OSDictionary *props) noexcept {
    // kIOClientPrivilegeAdministrator ("root"): firmware upload, raw dcmds and joins are root-only.
    if (kpi_IOUserClient_clientHasPrivilege(task, "root") != kIOReturnSuccess) return false;
    return kpi_IOUserClient_initWithTask4(self, task, sec, type, props);
}
IOReturn uc_clientClose(void *) noexcept {
    return kIOReturnSuccess;
}

IOReturn uc_externalMethod(void *, uint32_t selector, IOExternalMethodArguments *args, void *, void *,
                           void *) noexcept {
    if (!g_wifi || !args) return kIOReturnBadArgument;

    switch (selector) {
    case kSelAssocIes: {
        // brcmf_get_assoc_ies: "assoc_info" = {__le32 req_len, __le32 resp_len}, then "assoc_req_ies".
        // Output: __le32 len + up to 512 bytes of the IEs the firmware actually sent.
        if (!g_wifi->fw_booted || !args->structureOutput || args->structureOutputSize < 4u + 512u)
            return kIOReturnBadArgument;
        auto *out = static_cast<uint8_t *>(args->structureOutput);
        mem_zero(out, 4u + 512u);
        uint8_t info[512];
        mem_zero(info, sizeof(info));
        kpi_IOLockLock(g_wifi->bus_lock);
        bool ok = iovar_get_locked("assoc_info", info, sizeof(info));
        uint32_t req_len = ok ? rd_le32(info) : 0u;
        if (req_len > 512u) req_len = 512u;
        if (ok && req_len > 0u) ok = iovar_get_locked("assoc_req_ies", out + 4u, 512u);
        kpi_IOLockUnlock(g_wifi->bus_lock);
        klog("[PI5-WIFI] assoc_info ok=%d req_len=%u\n", ok, req_len);
        wr_le32(out, ok ? req_len : 0u);
        return ok ? kIOReturnSuccess : kIOReturnError;
    }

    case kSelGetInfo: {
        if (!args->structureOutput || args->structureOutputSize < sizeof(WifiInfoOut))
            return kIOReturnBadArgument;
        auto *out = static_cast<WifiInfoOut *>(args->structureOutput);
        mem_zero(out, sizeof(*out));
        out->chip_id = g_wifi->chip_id;
        out->chip_rev = g_wifi->chip_rev;
        out->ram_base = g_wifi->ram_base;
        out->ram_size = g_wifi->ram_size;
        out->fw_booted = g_wifi->fw_booted ? 1u : 0u;
        out->link_up = g_wifi->link_up ? 1u : 0u;
        out->rssi_dbm = g_wifi->rssi_dbm;
        out->scan_count = g_wifi->scan_count;
        out->scan_active = g_wifi->scan_active ? 1u : 0u;
        out->tx_packets = g_wifi->tx_packets;
        out->rx_packets = g_wifi->rx_packets;
        out->rx_events = g_wifi->rx_events;
        out->rx_errors = g_wifi->rx_errors;
        out->scan_status = g_wifi->scan_status;
        out->psk_sup_status = g_wifi->psk_sup_status;
        out->tx_credit_waits = g_wifi->tx_credit_waits;
        out->rx_drop_qfull = g_wifi->rx_drop_qfull;
        out->rx_bad_hdr = g_wifi->rx_bad_hdr;
        out->rx_read_fail = g_wifi->rx_read_fail;
        out->rx_cycles = g_wifi->rx_cycles;
        out->rx_cap_hits = g_wifi->rx_cap_hits;
        out->rx_read_us = g_wifi->rx_read_us;
        out->rx_read_bytes = g_wifi->rx_read_bytes;
        out->rx_prof_start_us = g_wifi->rx_prof_start_us;
        for (int i = 0; i < 6; ++i)
            out->mac[i] = g_wifi->mac[i];
        for (int i = 0; i < 36; ++i)
            out->ssid[i] = g_wifi->ssid[i];
        args->structureOutputSize = sizeof(WifiInfoOut);
        return kIOReturnSuccess;
    }

    case kSelLoadChunk: {
        // scalarInput[0] = kind (0=fw, 1=nvram, 2=clm)
        // scalarInput[1] = total_size
        // scalarInput[2] = byte_offset
        if (args->scalarInputCount < 3u || !args->scalarInput || !args->structureInput ||
            args->structureInputSize == 0u) {
            return kIOReturnBadArgument;
        }
        const uint64_t kind = args->scalarInput[0];
        const uint64_t total_sz = args->scalarInput[1];
        const uint64_t offset = args->scalarInput[2];
        const uint32_t chunk_len = args->structureInputSize;

        uint32_t max_sz = 0u;
        uint8_t **dst_ptr = nullptr;
        uint32_t *dst_len = nullptr;
        if (kind == 0u) {
            max_sz = kMaxFwBytes;
            dst_ptr = &g_wifi->fw_buf;
            dst_len = &g_wifi->fw_len;
        } else if (kind == 1u) {
            max_sz = kMaxNvramBytes;
            dst_ptr = &g_wifi->nvram_buf;
            dst_len = &g_wifi->nvram_len;
        } else if (kind == 2u) {
            max_sz = kMaxClmBytes;
            dst_ptr = &g_wifi->clm_buf;
            dst_len = &g_wifi->clm_len;
        } else {
            return kIOReturnBadArgument;
        }

        if (total_sz == 0u || total_sz > max_sz || offset > total_sz ||
            static_cast<uint64_t>(chunk_len) > total_sz - offset) {
            return kIOReturnBadArgument;
        }

        kpi_IOLockLock(g_wifi->bus_lock);
        if (!*dst_ptr) {
            *dst_ptr = static_cast<uint8_t *>(kpi_IOMallocData(max_sz));
            if (!*dst_ptr) {
                kpi_IOLockUnlock(g_wifi->bus_lock);
                return kIOReturnError;
            }
            mem_zero(*dst_ptr, max_sz);
        }
        const auto *src = static_cast<const uint8_t *>(args->structureInput);
        for (uint32_t i = 0u; i < chunk_len; ++i)
            (*dst_ptr)[offset + i] = src[i];
        *dst_len = static_cast<uint32_t>(total_sz);
        kpi_IOLockUnlock(g_wifi->bus_lock);
        return kIOReturnSuccess;
    }

    case kSelBootFirmware:
        return boot_firmware() ? kIOReturnSuccess : kIOReturnError;

    case kSelIovar: {
        // scalarInput[0] = set(1)/get(0), scalarInput[1] = cmd
        if (!g_wifi->fw_booted || args->scalarInputCount < 2u || !args->scalarInput)
            return kIOReturnBadArgument;
        const bool is_set = args->scalarInput[0] != 0u;
        const uint32_t cmd = static_cast<uint32_t>(args->scalarInput[1]);
        uint32_t plen = is_set ? args->structureInputSize : args->structureOutputSize;
        if (plen > kMaxIoctlPayload) return kIOReturnBadArgument;
        uint8_t tmp[kMaxIoctlPayload];
        mem_zero(tmp, plen);
        if (args->structureInput && args->structureInputSize > 0u) {
            const uint32_t cp = (args->structureInputSize < plen) ? args->structureInputSize : plen;
            const auto *src = static_cast<const uint8_t *>(args->structureInput);
            for (uint32_t i = 0u; i < cp; ++i)
                tmp[i] = src[i];
        }
        kpi_IOLockLock(g_wifi->bus_lock);
        const bool ok = bcdc_dcmd_locked(is_set, cmd, tmp, plen);
        kpi_IOLockUnlock(g_wifi->bus_lock);
        if (!ok) return kIOReturnError;
        if (!is_set && args->structureOutput && plen > 0u) {
            auto *dst = static_cast<uint8_t *>(args->structureOutput);
            for (uint32_t i = 0u; i < plen; ++i)
                dst[i] = tmp[i];
            args->structureOutputSize = plen;
        }
        return kIOReturnSuccess;
    }

    case kSelScanStart:
        return start_escan() ? kIOReturnSuccess : kIOReturnError;

    case kSelScanResults: {
        if (!args->structureOutput || args->structureOutputSize < sizeof(ScanEntryOut))
            return kIOReturnBadArgument;
        const uint32_t max_out = args->structureOutputSize / sizeof(ScanEntryOut);
        kpi_IOLockLock(g_wifi->scan_lock);
        const uint32_t n = (g_wifi->scan_count < max_out) ? g_wifi->scan_count : max_out;
        auto *dst = static_cast<ScanEntryOut *>(args->structureOutput);
        for (uint32_t i = 0u; i < n; ++i)
            dst[i] = g_wifi->scan_entries[i];
        kpi_IOLockUnlock(g_wifi->scan_lock);
        args->structureOutputSize = n * sizeof(ScanEntryOut);
        if (args->scalarOutput && args->scalarOutputCount >= 2u) {
            args->scalarOutput[0] = n;
            args->scalarOutput[1] = g_wifi->scan_active ? 1u : 0u;
            args->scalarOutputCount = 2u;
        }
        return kIOReturnSuccess;
    }

    case kSelJoin: {
        if (!args->structureInput || args->structureInputSize < sizeof(JoinReqIn))
            return kIOReturnBadArgument;
        JoinReqIn req{};
        const auto *src = static_cast<const uint8_t *>(args->structureInput);
        auto *dst = reinterpret_cast<uint8_t *>(&req);
        for (size_t i = 0u; i < sizeof(req); ++i)
            dst[i] = src[i];
        return join_network(req) ? kIOReturnSuccess : kIOReturnError;
    }

    case kSelSetKey: {
        if (!g_wifi->fw_booted || !args->structureInput || args->structureInputSize < sizeof(KeyIn))
            return kIOReturnBadArgument;
        KeyIn in{};
        const auto *src = static_cast<const uint8_t *>(args->structureInput);
        auto *dst = reinterpret_cast<uint8_t *>(&in);
        for (size_t i = 0u; i < sizeof(in); ++i)
            dst[i] = src[i];
        if (in.len == 0u || in.len > 32u || in.index > 3u || in.algo != kCryptoAlgoAesCcm)
            return kIOReturnBadArgument;
        // struct brcmf_wsec_key_le (fwil_types.h): 164 bytes, sent as the "wsec_key" iovar
        uint8_t k[164] = {};
        wr_le32(k + 0u, in.index);
        wr_le32(k + 4u, in.len);
        for (uint32_t i = 0u; i < in.len; ++i)
            k[8u + i] = in.data[i];
        wr_le32(k + 112u, in.algo);
        wr_le32(k + 116u, in.flags & kWsecPrimaryKey);
        for (int i = 0; i < 6; ++i)
            k[156 + i] = in.ea[i];
        kpi_IOLockLock(g_wifi->bus_lock);
        const bool ok = iovar_set_locked("wsec_key", k, sizeof(k));
        kpi_IOLockUnlock(g_wifi->bus_lock);
        for (uint8_t &b : k)
            b = 0u;
        for (uint8_t &b : in.data)
            b = 0u;
        klog("[PI5-WIFI] wsec_key idx=%u %s -> %d\n", in.index,
             (in.flags & kWsecPrimaryKey) ? "pairwise" : "group", ok);
        return ok ? kIOReturnSuccess : kIOReturnError;
    }

    case kSelLeave: {
        if (!g_wifi->fw_booted) return kIOReturnError;
        kpi_IOLockLock(g_wifi->bus_lock);
        const bool ok = bcdc_dcmd_locked(true, kWlcDisassoc, nullptr, 0u);
        g_wifi->link_up = false;
        g_wifi->ssid[0] = '\0';
        if (g_wifi->ifp) kpi_ifnet_set_flags(g_wifi->ifp, 0u, kIffRunning);
        kpi_IOLockUnlock(g_wifi->bus_lock);
        return ok ? kIOReturnSuccess : kIOReturnError;
    }

    default:
        return kIOReturnBadArgument;
    }
}

IOReturn svc_newUserClient5(void *self, task_t owning_task, void *sec, uint32_t type, OSDictionary *props,
                            IOUserClient **handler) noexcept {
    if (!handler) return kIOReturnBadArgument;
    void *mem = kpi_IOMallocData(kUcInstanceSize);
    if (!mem) return kIOReturnError;
    mem_zero(mem, kUcInstanceSize);
    kpi_IOUserClient_ctor(mem, g_uc_meta.as_meta());
    install_vptr(mem, g_uc_vptr);
    kpi_OSMetaClass_instanceConstructed(g_uc_meta.as_meta());

    auto *uc = static_cast<IOUserClient *>(mem);
    if (!uc_initWithTask4(uc, owning_task, sec, type, props) ||
        !kpi_IOService_attach(reinterpret_cast<IOService *>(uc), static_cast<IOService *>(self)) ||
        !kpi_IOService_start(reinterpret_cast<IOService *>(uc), static_cast<IOService *>(self))) {
        kpi_IOFreeData(mem, kUcInstanceSize);
        return kIOReturnError;
    }
    *handler = uc;
    return kIOReturnSuccess;
}

IOReturn svc_newUserClient4(void *self, task_t owning_task, void *sec, uint32_t type,
                            IOUserClient **handler) noexcept {
    return svc_newUserClient5(self, owning_task, sec, type, nullptr, handler);
}

bool register_service_iokit() noexcept {
    void *mod = kpi_OSMetaClass_preModLoad("com.apple.driver.FairPlayIOKit");
    const bool ok_m =
        g_svc_meta.init("MalumPi5WiFi", &kpi_gMetaClass_IOService, kSvcInstanceSize, obj_alloc_null) &&
        g_uc_meta.init("MalumPi5WiFiUserClient", &kpi_gMetaClass_IOUserClient, kUcInstanceSize,
                       obj_alloc_null);
    if (mod) kpi_OSMetaClass_postModLoad(mod);
    if (!ok_m) return false;

    g_svc_vptr = clone_vtable(kpi_vtable_IOService, kpi::kVtableSlotsIOService);
    g_uc_vptr = clone_vtable(kpi_vtable_IOUserClient, kpi::kVtableSlotsIOUserClient);
    if (!g_svc_vptr || !g_uc_vptr) return false;

    set_vslot(g_svc_vptr, kpi::kSlotDtorD1, obj_dtor_noop);
    set_vslot(g_svc_vptr, kpi::kSlotDtorD0, obj_dtor_noop);
    set_vslot(g_svc_vptr, kpi::kSlotGetMetaClass, svc_getMetaClass);
    set_vslot(g_svc_vptr, kpi::kSlotNewUserClient5, svc_newUserClient5);
    set_vslot(g_svc_vptr, kpi::kSlotNewUserClient4, svc_newUserClient4);

    set_vslot(g_uc_vptr, kpi::kSlotDtorD1, obj_dtor_noop);
    set_vslot(g_uc_vptr, kpi::kSlotDtorD0, obj_dtor_noop);
    set_vslot(g_uc_vptr, kpi::kSlotGetMetaClass, uc_getMetaClass);
    set_vslot(g_uc_vptr, kpi::kSlotUCInitWithTask4, uc_initWithTask4);
    set_vslot(g_uc_vptr, kpi::kSlotUCClientClose, uc_clientClose);
    set_vslot(g_uc_vptr, kpi::kSlotUCExternalMethod, uc_externalMethod);

    void *obj = kpi_IOMallocData(kSvcInstanceSize);
    if (!obj) return false;
    mem_zero(obj, kSvcInstanceSize);
    auto *svc = static_cast<IOService *>(obj);
    kpi_IOService_ctor(svc, g_svc_meta.as_meta());
    install_vptr(svc, g_svc_vptr);
    kpi_OSMetaClass_instanceConstructed(g_svc_meta.as_meta());

    IOService *res = kpi_IOService_getResourceService();
    if (!kpi_IOService_init(svc, nullptr) || !res || !kpi_IOService_attach(svc, res)) {
        kpi_IOFreeData(obj, kSvcInstanceSize);
        return false;
    }

    kpi_IORegistryEntry_setName(svc, "MalumPi5WiFi", nullptr);
    kpi_IORegistryEntry_setPropStr(svc, "IOClass", "MalumPi5WiFi");
    kpi_IORegistryEntry_setPropStr(svc, "IOUserClientClass", "MalumPi5WiFiUserClient");
    kpi_IORegistryEntry_setPropU64(svc, "ChipID", g_wifi->chip_id, 32u);
    kpi_IORegistryEntry_setPropU64(svc, "ChipRev", g_wifi->chip_rev, 32u);
    kpi_IORegistryEntry_setPropU64(svc, "TCMRamBytes", g_wifi->ram_size, 32u);

    kpi_IOService_start(svc, res);
    kpi_IOService_registerService(svc, 0u);
    g_svc = svc;
    return true;
}

} // namespace

bool register_wifi() noexcept {
    if (g_wifi && g_wifi->hw_ready) return true;

    if (!sdio::init()) {
        klog("[PI5-WIFI] BCM2712 SDIO2 bring-up failed; CYW43455 unavailable\n");
        return false;
    }

    g_wifi = static_cast<Driver *>(kpi_IOMallocData(sizeof(Driver)));
    if (!g_wifi) return false;
    mem_zero(g_wifi, sizeof(Driver));
    g_wifi->bus_lock = kpi_IOLockAlloc();
    g_wifi->scan_lock = kpi_IOLockAlloc();
    if (!g_wifi->bus_lock || !g_wifi->scan_lock) return false;

    kpi_IOLockLock(g_wifi->bus_lock);
    if (!request_alp_clock_locked()) {
        kpi_IOLockUnlock(g_wifi->bus_lock);
        klog("[PI5-WIFI] ALP clock request failed\n");
        return false;
    }

    uint32_t cid_reg = 0u;
    if (!bp_read32_locked(kChipCommonBase + kCcRegChipId, cid_reg)) {
        kpi_IOLockUnlock(g_wifi->bus_lock);
        klog("[PI5-WIFI] Failed to read ChipCommon ChipID\n");
        return false;
    }
    g_wifi->chip_id = cid_reg & 0xFFFFu;
    g_wifi->chip_rev = (cid_reg >> 16) & 0xFu;

    if (!scan_erom_cores_locked()) {
        kpi_IOLockUnlock(g_wifi->bus_lock);
        klog("[PI5-WIFI] EROM core scan failed (chip=0x%04x rev=%u)\n", g_wifi->chip_id, g_wifi->chip_rev);
        return false;
    }

    g_wifi->ram_base = kCy43455RamBase;
    g_wifi->ram_size = query_cr4_tcm_ramsize_locked();
    if (g_wifi->ram_size == 0u) g_wifi->ram_size = 0xC8000u; // 800 KiB fallback for CYW43455

    // Place ARM CR4 in clean passive state until firmware is streamed
    (void)cr4_set_passive_locked();
    kpi_IOLockUnlock(g_wifi->bus_lock);

    g_wifi->hw_ready = true;
    (void)register_service_iokit();

    klog("[PI5-WIFI] ONLINE! CYW%04x rev=%u CR4=0x%x SDIO=0x%x D11=0x%x TCM=%uKiB@0x%x (MalumPi5WiFi ready "
         "for FW)\n",
         g_wifi->chip_id, g_wifi->chip_rev, g_wifi->cr4_core.base, g_wifi->sdio_core.base,
         g_wifi->d11_core.base, g_wifi->ram_size / 1024u, g_wifi->ram_base);
    return true;
}

bool is_ready() noexcept {
    return g_wifi && g_wifi->hw_ready;
}

} // namespace malum::wifi
