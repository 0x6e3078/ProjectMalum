/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission. */
/* Raspberry Pi 5 (BCM2712) onboard Bluetooth (Broadcom/Infineon CYW43455)
 * H4 UART driver for macOS 27.2.1.
 */

#include "bluetooth_cyw43455.hpp"
#include "bt_h4.hpp"
#include "eth_rp1_macb.hpp"
#include "malum_platform.hpp"
#include "radio_boot_data.hpp"
#include "serial_stream.hpp"
#include "vc_mailbox.hpp"
#include "vma2_kpi.hpp"

namespace ravyn::bt {

namespace {

/* --------------------------------------------------------------------------
 * BCM2712 Bluetooth Hardware Addresses (verified from bcm2712-rpi-5-b.dtb)
 * -------------------------------------------------------------------------- */
inline constexpr uint64_t kPinctrlPhys = 0x107d504100ULL;
inline constexpr uint64_t kGioPhys = 0x107d508500ULL;
inline constexpr uint64_t kUartaPhys = 0x107d50c000ULL;

/* brcmstb-gpio bank 0 registers (BT_ON = GPIO 29, active HIGH) */
inline constexpr uint32_t kGioOden = 0x00u;
inline constexpr uint32_t kGioData = 0x04u;
inline constexpr uint32_t kGioIodir = 0x08u; /* 0 = output, 1 = input */
inline constexpr uint32_t kBtOnBit = 1u << 29;

/* BCM7271 / 16550A UART registers (reg-shift = 2, 32-bit access) */
inline constexpr uint32_t kUartRbrThrDll = 0x00u;
inline constexpr uint32_t kUartIerDlh = 0x04u;
inline constexpr uint32_t kUartIirFcr = 0x08u;
inline constexpr uint32_t kUartLcr = 0x0cu;
inline constexpr uint32_t kUartMcr = 0x10u;
inline constexpr uint32_t kUartLsr = 0x14u;
inline constexpr uint32_t kUartMsr = 0x18u;

inline constexpr uint32_t kUartClkHz = 96000000u; /* clk_sw_baud = 0x5b8d800 */
inline constexpr uint32_t kBaudInit = 115200u;
inline constexpr uint32_t kBaudHigh = 3000000u;

inline constexpr uint32_t kLcr8n1 = 0x03u;
inline constexpr uint32_t kLcrDlab = 0x80u;
inline constexpr uint32_t kFcrEnableRst = 0x07u; /* FIFO enable + RX/TX FIFO clear */
inline constexpr uint32_t kMcrRtsAfe = 0x22u;    /* RTS (bit 1) | Auto Flow Control (bit 5) */
inline constexpr uint32_t kLsrDr = 0x01u;
inline constexpr uint32_t kLsrThre = 0x20u;
inline constexpr uint32_t kLsrTemt = 0x40u;

/* Mach thread sleep constants */
inline constexpr uint32_t kThreadUnint = 0u;
inline constexpr uint32_t kThreadAbortsafe = 2u;
inline constexpr int kThreadInterrupted = 1;

using namespace ravyn::serial;

/* Dynamic ring buffer capacities (allocated via IOMallocData to keep static RW tiny) */
inline constexpr uint32_t kRxRingSize = 16384u;
inline constexpr uint32_t kTxRingSize = 8192u;

inline bool str_eq(const char *a, const char *b) noexcept {
    if (!a || !b) return false;
    while (*a && *b) {
        if (*a != *b) return false;
        ++a;
        ++b;
    }
    return *a == *b;
}

/* --------------------------------------------------------------------------
 * Driver state (dynamically allocated; static RW holds only pointers/meta)
 * -------------------------------------------------------------------------- */
struct alignas(8) BtUartService {
    uint8_t base[256]; /* sizeof(IORS232SerialStreamSync) == 152 */
    IOLock *lock;
    MmioRegion pinctrl;
    MmioRegion gio;
    MmioRegion uarta;

    uint8_t *rx_buf;
    uint32_t rx_head;
    uint32_t rx_tail;
    uint32_t rx_count;

    uint8_t *tx_buf;
    uint32_t tx_head;
    uint32_t tx_tail;
    uint32_t tx_count;

    uint32_t port_state;
    uint32_t reported_baud;
    uint32_t data_size;
    uint32_t parity;
    uint32_t stop_bits;
    uint32_t flow_ctrl;
    uint32_t latency_us;
    uint8_t xon_char;
    uint8_t xoff_char;
    bool acquired;
    bool active;
    bool is_bluetool;
    bool hw_ready;

    /* BlueTool H4 command assembler (used only while proc_selfname() == "BlueTool") */
    uint8_t bt_cmd[264];
    uint32_t bt_cmd_len;

    H4Receive receiver;
    H4Commands sent;
    ChipReports reports;

    /* IOLockSleep wait channels */
    uint32_t acquire_chan;
    uint32_t state_chan;
    uint32_t rx_chan;
    uint32_t tx_chan;
    uint32_t worker_chan;

    uint64_t total_tx_bytes;
    uint64_t total_rx_bytes;
};

bool g_vmm_hide_for_bluetoothd = false;
CustomMetaClass g_bt_meta{};
uint64_t *g_bt_vptr = nullptr;
BtUartService *g_bt = nullptr;

/* --------------------------------------------------------------------------
 * Low-level BCM2712 pinctrl, GIO, and 16550A uarta helpers
 * -------------------------------------------------------------------------- */
void rwm32(const MmioRegion &r, uint32_t off, uint32_t mask, uint32_t val) noexcept {
    const uint32_t cur = r.rd32(off);
    r.wr32(off, (cur & ~mask) | (val & mask));
}

void configure_pinctrl(const MmioRegion &pinctrl, bool is_d0) noexcept {
    if (is_d0) {
        /* BCM2712 D0 (Pi 5 rev 1.1+):
         *   mux reg 2 (+0x08): GPIO 24..27 (bits 0..15) -> fsel=4 (uart0); GPIO 29 (bits 20..23) -> 0 (gpio)
         *   pad reg 5 (+0x14): GPIO 24 (12..13)=NONE(0), 25 (14..15)=UP(2), 26 (16..17)=NONE(0), 27 (18..19)=UP(2) */
        rwm32(pinctrl, 0x08u, 0x00f0ffffu, 0x00004444u);
        rwm32(pinctrl, 0x14u, 0x000ff000u, (0u << 12) | (2u << 14) | (0u << 16) | (2u << 18));
    } else {
        /* BCM2712 C0 (Pi 5 rev 1.0):
         *   mux reg 3 (+0x0c): GPIO 24 (0..3)=3 (uart0), 25..27 (4..15)=4 (uart0), 29 (20..23)=0 (gpio)
         *   pad reg 9 (+0x24): GPIO 24 (2..3)=NONE(0), 25 (4..5)=UP(2), 26 (6..7)=NONE(0), 27 (8..9)=UP(2) */
        rwm32(pinctrl, 0x0cu, 0x00f0ffffu, 0x00004443u);
        rwm32(pinctrl, 0x24u, 0x000003fcu, (0u << 2) | (2u << 4) | (0u << 6) | (2u << 8));
    }
}

void power_cycle_cyw43455(const MmioRegion &gio) noexcept {
    /* Push-pull output on GPIO 29 (BT_ON, active HIGH): LOW 50 ms -> HIGH 150 ms */
    rwm32(gio, kGioOden, kBtOnBit, 0u);
    rwm32(gio, kGioData, kBtOnBit, 0u);
    rwm32(gio, kGioIodir, kBtOnBit, 0u);
    kpi_IOSleep(50u);
    rwm32(gio, kGioData, kBtOnBit, kBtOnBit);
    kpi_IOSleep(150u);
}

void uarta_set_baud(const MmioRegion &uarta, uint32_t baud) noexcept {
    uint32_t div = (kUartClkHz + baud * 8u) / (baud * 16u);
    if (div == 0u) div = 1u;
    /* Wait briefly for TX shift register empty before changing divisor */
    const uint64_t t0 = now_usec();
    while ((uarta.rd32(kUartLsr) & kLsrTemt) == 0u) {
        if (now_usec() - t0 > 50000ULL) break;
        udelay(10u);
    }
    uarta.wr32(kUartIerDlh, 0x00u);
    uarta.wr32(kUartLcr, kLcr8n1 | kLcrDlab);
    uarta.wr32(kUartRbrThrDll, div & 0xffu);
    uarta.wr32(kUartIerDlh, (div >> 8) & 0xffu);
    uarta.wr32(kUartLcr, kLcr8n1);
    uarta.wr32(kUartIirFcr, kFcrEnableRst);
    uarta.wr32(kUartMcr, kMcrRtsAfe);
    /* Drain any stale bytes */
    for (uint32_t i = 0; i < 64u; ++i) {
        if ((uarta.rd32(kUartLsr) & kLsrDr) == 0u) break;
        (void)uarta.rd32(kUartRbrThrDll);
    }
}

bool uarta_tx_byte_poll(const MmioRegion &uarta, uint8_t b, uint32_t timeout_us) noexcept {
    const uint64_t t0 = now_usec();
    for (;;) {
        if ((uarta.rd32(kUartLsr) & kLsrThre) != 0u) {
            uarta.wr32(kUartRbrThrDll, b);
            return true;
        }
        if ((now_usec() - t0) >= timeout_us) return false;
        udelay(2u);
    }
}

bool uarta_rx_byte_poll(const MmioRegion &uarta, uint8_t *out, uint32_t timeout_us) noexcept {
    const uint64_t t0 = now_usec();
    for (;;) {
        if ((uarta.rd32(kUartLsr) & kLsrDr) != 0u) {
            *out = static_cast<uint8_t>(uarta.rd32(kUartRbrThrDll) & 0xffu);
            return true;
        }
        if ((now_usec() - t0) >= timeout_us) return false;
        if ((now_usec() - t0) > 2000ULL) {
            kpi_IOSleep(1u);
        } else {
            udelay(10u);
        }
    }
}

/* Synchronous H4 HCI command exchange used exclusively during kernel firmware bringup.
 * Writes [0x01, op_lo, op_hi, len, payload...] and waits for Command Complete (0x04 0x0E)
 * matching opcode. Copies event parameters [num_pkts, op_lo, op_hi, status, ...] to resp. */
bool hci_cmd_sync(const MmioRegion &uarta, uint16_t opcode, const uint8_t *params, uint8_t param_len,
                  uint8_t *resp, uint32_t resp_cap, uint32_t *resp_len, uint32_t timeout_ms) noexcept {
    const uint8_t hdr[4] = {
        0x01u,
        static_cast<uint8_t>(opcode & 0xffu),
        static_cast<uint8_t>((opcode >> 8) & 0xffu),
        param_len,
    };
    for (uint32_t i = 0; i < 4u; ++i) {
        if (!uarta_tx_byte_poll(uarta, hdr[i], 200000u)) return false;
    }
    for (uint32_t i = 0; i < param_len; ++i) {
        if (!uarta_tx_byte_poll(uarta, params[i], 200000u)) return false;
    }

    const uint64_t deadline = now_usec() + static_cast<uint64_t>(timeout_ms) * 1000ULL;
    while (now_usec() < deadline) {
        const uint64_t rem = deadline - now_usec();
        uint8_t pkt_type = 0;
        if (!uarta_rx_byte_poll(uarta, &pkt_type, static_cast<uint32_t>(rem > 500000ULL ? 500000ULL : rem))) {
            continue;
        }
        if (pkt_type != 0x04u) continue; /* Wait for H4 Event */

        uint8_t evt_code = 0, evt_len = 0;
        if (!uarta_rx_byte_poll(uarta, &evt_code, 200000u)) return false;
        if (!uarta_rx_byte_poll(uarta, &evt_len, 200000u)) return false;

        uint8_t buf[256];
        for (uint32_t i = 0; i < evt_len; ++i) {
            if (!uarta_rx_byte_poll(uarta, &buf[i], 200000u)) return false;
        }

        if (evt_code == 0x0eu && evt_len >= 4u) {
            const uint16_t rsp_op = static_cast<uint16_t>(buf[1]) | (static_cast<uint16_t>(buf[2]) << 8);
            if (rsp_op == opcode) {
                if (resp && resp_cap > 0u) {
                    const uint32_t n = (evt_len < resp_cap) ? evt_len : resp_cap;
                    mem_copy(resp, buf, n);
                }
                if (resp_len) *resp_len = evt_len;
                return buf[3] == 0x00u; /* status == Success */
            }
        }
    }
    return false;
}

bool hci_reset_retry(const MmioRegion &uarta, uint32_t attempts) noexcept {
    uint8_t resp[16];
    uint32_t rlen = 0;
    for (uint32_t i = 0; i < attempts; ++i) {
        if (hci_cmd_sync(uarta, 0x0c03u, nullptr, 0u, resp, sizeof(resp), &rlen, 350u)) {
            return true;
        }
        kpi_IOSleep(50u);
    }
    return false;
}

bool hci_set_baud(const MmioRegion &uarta, uint32_t baud) noexcept {
    const uint8_t p[6] = {
        0x00u,
        0x00u,
        static_cast<uint8_t>(baud & 0xffu),
        static_cast<uint8_t>((baud >> 8) & 0xffu),
        static_cast<uint8_t>((baud >> 16) & 0xffu),
        static_cast<uint8_t>((baud >> 24) & 0xffu),
    };
    uint8_t resp[16];
    uint32_t rlen = 0;
    if (!hci_cmd_sync(uarta, 0xfc18u, p, 6u, resp, sizeof(resp), &rlen, 500u)) {
        return false;
    }
    kpi_IOSleep(10u);
    uarta_set_baud(uarta, baud);
    kpi_IOSleep(10u);
    return true;
}

bool map_hcd(MmioRegion &hcd, boot::BluetoothHcdDescriptor &desc) noexcept {
    IORegistryEntry *chosen = kpi_IOBSDRegistryEntryForDeviceTree(const_cast<char *>("/chosen"));
    if (!chosen) return false;
    OSObject *property = kpi_IORegistryEntry_copyProperty(chosen, "pi5-bluetooth-hcd");
    kpi_OSObject_release(reinterpret_cast<const OSObject *>(chosen));
    if (!property) return false;
    bool valid = false;
    if (kpi_OSMetaClassBase_metaCast(property, "OSData")) {
        valid = boot::parse_bluetooth_hcd_descriptor(
            static_cast<const uint8_t *>(kpi_OSData_getBytesNoCopy(property)), kpi_OSData_getLength(property),
            desc);
    }
    kpi_OSObject_release(property);
    if (!valid) return false;
    const uint32_t map_size = (desc.size + 3u) & ~3u;
    if (!hcd.map(desc.pa, map_size)) return false;
    const auto crc = boot::firmware_crc32([&hcd](uint32_t off) { return hcd.rd32(off); }, desc.size);
    if (crc != desc.crc32) return false;
    klog("[RAVYN-BT] HCD handoff verified (bytes=%u crc32=%08x)\n", desc.size, crc);
    return true;
}

bool upload_cyw43455_firmware(const MmioRegion &uarta, const MmioRegion &hcd, uint32_t hcd_bytes) noexcept {
    uint8_t resp[32];
    uint32_t rlen = 0;

    /* 1. Initial HCI_Reset in ROM at 115200 */
    if (!hci_reset_retry(uarta, 6u)) {
        klog("[RAVYN-BT] CYW43455 ROM HCI_Reset failed (LSR=0x%x MSR=0x%x)\n", uarta.rd32(kUartLsr),
             uarta.rd32(kUartMsr));
        return false;
    }

    /* 2. Switch ROM UART to 3 Mbps for fast (~250 ms) firmware upload */
    const bool fast_dl = hci_set_baud(uarta, kBaudHigh);
    klog("[RAVYN-BT] CYW43455 ROM ready (download baud=%u)\n", fast_dl ? kBaudHigh : kBaudInit);

    /* 3. Enter Broadcom minidriver download mode (0xfc2e) + required 50 ms settle */
    if (!hci_cmd_sync(uarta, 0xfc2eu, nullptr, 0u, resp, sizeof(resp), &rlen, 500u)) {
        klog("[RAVYN-BT] BCM_DOWNLOAD_MINIDRIVER (0xfc2e) failed\n");
        return false;
    }
    kpi_IOSleep(50u);

    /* 4. Stream the verified HCD records from the boot reservation. */
    uint32_t off = 0u;
    uint32_t rec = 0u;
    auto word = [&hcd](uint32_t offset) { return hcd.rd32(offset); };
    uint8_t parameter[255];
    while (off < hcd_bytes) {
        uint8_t header[3];
        if (hcd_bytes - off < sizeof(header)) return false;
        boot::copy_bytes(word, off, header, sizeof(header));
        const uint16_t op = static_cast<uint16_t>(header[0]) | (static_cast<uint16_t>(header[1]) << 8);
        const uint8_t plen = header[2];
        if (off + 3u + plen > hcd_bytes) {
            klog("[RAVYN-BT] HCD truncated at rec=%u off=%u\n", rec, off);
            return false;
        }
        boot::copy_bytes(word, off + 3u, parameter, plen);
        if (!hci_cmd_sync(uarta, op, parameter, plen, resp, sizeof(resp), &rlen, 1000u)) {
            klog("[RAVYN-BT] HCD record %u (op=0x%04x len=%u) failed\n", rec, op, plen);
            return false;
        }
        off += 3u + plen;
        ++rec;
    }

    /* 5. RAM firmware launches at 115200 baud after Launch_RAM (0xfc4e) */
    uarta_set_baud(uarta, kBaudInit);
    kpi_IOSleep(250u);
    uarta_set_baud(uarta, kBaudInit);

    if (!hci_reset_retry(uarta, 6u)) {
        klog("[RAVYN-BT] Post-firmware HCI_Reset failed at 115200\n");
        return false;
    }

    /* 6. Read and log active firmware version */
    if (hci_cmd_sync(uarta, 0x1001u, nullptr, 0u, resp, sizeof(resp), &rlen, 500u) && rlen >= 12u) {
        const uint16_t hci_rev = static_cast<uint16_t>(resp[5]) | (static_cast<uint16_t>(resp[6]) << 8);
        const uint16_t mfr = static_cast<uint16_t>(resp[8]) | (static_cast<uint16_t>(resp[9]) << 8);
        const uint16_t lmp_sub = static_cast<uint16_t>(resp[10]) | (static_cast<uint16_t>(resp[11]) << 8);
        klog("[RAVYN-BT] CYW43455 firmware live (%u records, %u B): HCI=0x%02x rev=0x%04x mfr=0x%04x "
             "LMP_sub=0x%04x\n",
             rec, hcd_bytes, resp[4], hci_rev, mfr, lmp_sub);
    }

    /* 7. Program unique Raspberry Pi 5 BD_ADDR (LSB-first per Broadcom 0xfc01) */
    uint8_t mac[6] = {0x02u, 0x27u, 0x12u, 0x43u, 0x45u, 0x55u};
    bool have_mac = mbox::get_board_mac(mac);
    if (!have_mac) {
        uint8_t eth_mac[6] = {};
        eth::get_mac_address(eth_mac);
        if ((eth_mac[0] | eth_mac[1] | eth_mac[2] | eth_mac[3] | eth_mac[4] | eth_mac[5]) != 0u) {
            mem_copy(mac, eth_mac, 6u);
            have_mac = true;
        }
    }
    if (have_mac) {
        mac[5] ^= 0x01u; /* Preserve Raspberry Pi OUI; distinct from en0 Ethernet MAC */
    }
    const uint8_t bd_le[6] = {mac[5], mac[4], mac[3], mac[2], mac[1], mac[0]};
    if (hci_cmd_sync(uarta, 0xfc01u, bd_le, 6u, resp, sizeof(resp), &rlen, 500u)) {
        klog("[RAVYN-BT] BD_ADDR=%02x:%02x:%02x:%02x:%02x:%02x\n", mac[0], mac[1], mac[2], mac[3], mac[4],
             mac[5]);
    }

    /* 8. Switch operational H4 UART link to 3,000,000 baud (matches macOS BM3UART) */
    if (!hci_set_baud(uarta, kBaudHigh)) {
        klog("[RAVYN-BT] Failed to switch CYW43455 operational baud to 3000000\n");
        return false;
    }
    if (!hci_reset_retry(uarta, 4u)) {
        klog("[RAVYN-BT] HCI_Reset verification failed at 3000000 baud\n");
        return false;
    }
    klog("[RAVYN-BT] Operational 3,000,000 baud H4 link verified\n");
    return true;
}

/* --------------------------------------------------------------------------
 * Ring buffer helpers (caller holds g_bt->lock)
 * -------------------------------------------------------------------------- */
void rx_push_locked(BtUartService *s, const uint8_t *data, uint32_t len) noexcept {
    bool pushed = false;
    for (uint32_t i = 0; i < len; ++i) {
        if (s->rx_count >= kRxRingSize) break;
        s->rx_buf[s->rx_tail] = data[i];
        s->rx_tail = (s->rx_tail + 1u) % kRxRingSize;
        ++s->rx_count;
        ++s->total_rx_bytes;
        pushed = true;
    }
    if (pushed) {
        s->port_state &= ~kPdSRxqEmpty;
        s->port_state |= kPdSRxEvent;
        if (s->rx_count >= kRxRingSize) s->port_state |= kPdSRxqFull;
        kpi_IOLockWakeup(s->lock, &s->rx_chan, false);
        kpi_IOLockWakeup(s->lock, &s->state_chan, false);
    }
}

void tx_update_state_locked(BtUartService *s) noexcept {
    if (s->tx_count == 0u) {
        s->port_state |= (kPdSTxqEmpty | kPdSTxqLowWater);
        s->port_state &= ~(kPdSTxqFull | kPdSTxqHighWater | kPdSTxBusy);
        kpi_IOLockWakeup(s->lock, &s->state_chan, false);
    } else {
        s->port_state &= ~kPdSTxqEmpty;
        if (s->tx_count < (kTxRingSize / 4u)) {
            s->port_state |= kPdSTxqLowWater;
        } else {
            s->port_state &= ~kPdSTxqLowWater;
        }
        if (s->tx_count >= kTxRingSize) {
            s->port_state |= kPdSTxqFull;
        } else {
            s->port_state &= ~kPdSTxqFull;
        }
        s->port_state |= kPdSTxBusy;
    }
    if (s->tx_count < kTxRingSize) {
        kpi_IOLockWakeup(s->lock, &s->tx_chan, false);
    }
}

/* BlueTool probe shim (ONLY active when /usr/sbin/BlueTool holds /dev/cu.BLTH).
 * Stock macOS BlueTool's updateFirmwareInSerialFlash() sends 0x0c03, 0xfc79, and 0x1001
 * and fails with rc=10 unless it recognizes an Apple chip ID; returning chip=0x5c / fw=0x86
 * takes its "Firmware update not needed" early-exit path (rc=0) without touching CYW43455 RAM. */
void handle_bluetool_tx_locked(BtUartService *s, const uint8_t *data, uint32_t len) noexcept {
    for (uint32_t i = 0; i < len; ++i) {
        if (s->bt_cmd_len < sizeof(s->bt_cmd)) {
            s->bt_cmd[s->bt_cmd_len++] = data[i];
        }
        while (s->bt_cmd_len > 0u) {
            if (s->bt_cmd[0] != 0x01u) {
                /* Unexpected non-command byte: drop to resync */
                for (uint32_t j = 1u; j < s->bt_cmd_len; ++j)
                    s->bt_cmd[j - 1u] = s->bt_cmd[j];
                --s->bt_cmd_len;
                continue;
            }
            if (s->bt_cmd_len < 4u) break;
            const uint32_t pkt_len = 4u + static_cast<uint32_t>(s->bt_cmd[3]);
            if (pkt_len > sizeof(s->bt_cmd)) {
                s->bt_cmd_len = 0u;
                break;
            }
            if (s->bt_cmd_len < pkt_len) break;

            const uint16_t opcode =
                static_cast<uint16_t>(s->bt_cmd[1]) | (static_cast<uint16_t>(s->bt_cmd[2]) << 8);
            if (opcode == 0x0c03u) {
                static constexpr uint8_t kRspReset[7] = {0x04u, 0x0eu, 0x04u, 0x01u, 0x03u, 0x0cu, 0x00u};
                rx_push_locked(s, kRspReset, sizeof(kRspReset));
            } else if (opcode == 0xfc79u) {
                static constexpr uint8_t kRspVerInfo[13] = {0x04u, 0x0eu, 0x0au, 0x01u, 0x79u, 0xfcu, 0x00u,
                                                            0x5cu, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u};
                rx_push_locked(s, kRspVerInfo, sizeof(kRspVerInfo));
                klog("[RAVYN-BT] BlueTool probe 0xfc79 -> chip=0x5c (fw already loaded)\n");
            } else if (opcode == 0x1001u) {
                static constexpr uint8_t kRspLocalVer[15] = {0x04u, 0x0eu, 0x0cu, 0x01u, 0x01u,
                                                             0x10u, 0x00u, 0x08u, 0x00u, 0x00u,
                                                             0x08u, 0x0fu, 0x00u, 0x86u, 0x00u};
                rx_push_locked(s, kRspLocalVer, sizeof(kRspLocalVer));
                klog("[RAVYN-BT] BlueTool probe 0x1001 -> LMP_sub=0x0086 (no flash needed)\n");
            } else {
                /* Forward any other command transparently to CYW43455 */
                for (uint32_t j = 0; j < pkt_len && s->tx_count < kTxRingSize; ++j) {
                    s->tx_buf[s->tx_tail] = s->bt_cmd[j];
                    s->tx_tail = (s->tx_tail + 1u) % kTxRingSize;
                    ++s->tx_count;
                    ++s->total_tx_bytes;
                }
            }

            const uint32_t rem = s->bt_cmd_len - pkt_len;
            for (uint32_t j = 0; j < rem; ++j)
                s->bt_cmd[j] = s->bt_cmd[pkt_len + j];
            s->bt_cmd_len = rem;
        }
    }
    tx_update_state_locked(s);
}

// The worker is the sole publisher. Never call into IOKit under the UART lock.
void publish_chip_report(BtUartService *s, ChipReports report) noexcept {
    kpi_IORegistryEntry_setPropU64(s, "MalumChipQueries", report.queries, 32u);
    kpi_IORegistryEntry_setPropU64(s, "MalumChipReplies", report.replies, 32u);
    kpi_IORegistryEntry_setPropU64(s, "MalumChipSubstitutions", report.substituted, 32u);
    if (!report.replies) return;
    kpi_IORegistryEntry_setPropU64(s, "MalumLastChipStatus", report.status, 8u);
    kpi_IORegistryEntry_setPropU64(s, "MalumLastChipID", report.chip, 8u);
    kpi_IORegistryEntry_setPropU64(s, "MalumLastChipLength", report.length, 8u);
}

/* --------------------------------------------------------------------------
 * Background UART I/O pump thread (0% CPU when closed; instant TX wakeup)
 * -------------------------------------------------------------------------- */
void bt_io_worker(void *arg) {
    auto *s = static_cast<BtUartService *>(arg);
    uint64_t last_io_us = now_usec();

    for (;;) {
        kpi_IOLockLock(s->lock);
        while (!s->acquired || !s->active) {
            kpi_IOLockSleep(s->lock, &s->worker_chan, kThreadUnint);
        }

        bool did_work = false;
        const uint32_t queries = s->reports.queries, replies = s->reports.replies;
        const bool bluetool_mode = s->is_bluetool;

        /* 1. Drain HW RX FIFO -> H4 filter -> RX ring (leave >=260 B headroom for atomic CC event;
         * hardware auto-RTS/CTS pauses CYW43455 cleanly whenever ring approaches full) */
        if (!bluetool_mode) {
            uint32_t rx_n = 0u;
            while (rx_n < 64u && (kRxRingSize - s->rx_count) >= 260u) {
                if ((s->uarta.rd32(kUartLsr) & kLsrDr) == 0u) break;
                const uint8_t b = static_cast<uint8_t>(s->uarta.rd32(kUartRbrThrDll) & 0xffu);
                s->receiver.receive(b, s->reports, [s](const uint8_t *bytes, uint32_t count) {
                    rx_push_locked(s, bytes, count);
                });
                ++rx_n;
            }
            if (rx_n > 0u) {
                did_work = true;
            }
        }

        /* 2. Pump TX ring -> HW TX FIFO (hardware AFE handles CTS pacing automatically) */
        if (s->tx_count > 0u) {
            uint32_t pumped = 0u;
            while (s->tx_count > 0u && pumped < 64u) {
                if ((s->uarta.rd32(kUartLsr) & kLsrThre) == 0u) break;
                const uint8_t b = s->tx_buf[s->tx_head];
                s->tx_head = (s->tx_head + 1u) % kTxRingSize;
                --s->tx_count;
                s->uarta.wr32(kUartRbrThrDll, b);
                if (s->sent.chipQuery(b)) ++s->reports.queries;
                ++pumped;
                did_work = true;
            }
            if (pumped > 0u) {
                tx_update_state_locked(s);
            }
        }

        if (did_work) {
            last_io_us = now_usec();
            const auto report = s->reports;
            kpi_IOLockUnlock(s->lock);
            if (report.queries != queries || report.replies != replies) publish_chip_report(s, report);
            continue;
        }

        /* Idle while port open: 1 ms during active bursts, 4 ms steady-state.
         * Auto-RTS/CTS guarantees zero RX drops during sleep; TX wakes instantly. */
        const uint64_t idle_us = now_usec() - last_io_us;
        const uint64_t sleep_ns = (idle_us < 50000ULL) ? 1000000ULL : 4000000ULL;
        uint64_t now_abs = 0, delta_abs = 0;
        kpi_clock_get_uptime(&now_abs);
        kpi_nanoseconds_to_absolutetime(sleep_ns, &delta_abs);
        kpi_IOLockSleepDeadline(s->lock, &s->worker_chan, now_abs + delta_abs, kThreadUnint);
        kpi_IOLockUnlock(s->lock);
    }
}

/* --------------------------------------------------------------------------
 * IORS232SerialStreamSync virtual method implementations
 * -------------------------------------------------------------------------- */
const OSMetaClass *bt_get_metaclass(void *) {
    return g_bt_meta.as_meta();
}
void bt_free(void *) {}
OSObject *bt_meta_alloc(const OSMetaClass *) {
    return reinterpret_cast<OSObject *>(g_bt);
}

IOReturn bt_acquire_port(void *self, bool sleep) {
    auto *s = static_cast<BtUartService *>(self);
    kpi_IOLockLock(s->lock);
    while (s->acquired) {
        if (!sleep) {
            kpi_IOLockUnlock(s->lock);
            return kIOReturnExclusiveAccess;
        }
        const int r = kpi_IOLockSleep(s->lock, &s->acquire_chan, kThreadAbortsafe);
        if (r == kThreadInterrupted) {
            kpi_IOLockUnlock(s->lock);
            return kIOReturnAborted;
        }
    }

    char pname[32];
    mem_zero(pname, sizeof(pname));
    kpi_proc_selfname(pname, static_cast<int>(sizeof(pname)));

    s->acquired = true;
    s->is_bluetool = str_eq(pname, "BlueTool");
    s->bt_cmd_len = 0u;
    s->receiver = {};
    s->sent = {};
    s->port_state |= kPdSAcquired;
    kpi_IOLockWakeup(s->lock, &s->state_chan, false);
    kpi_IOLockWakeup(s->lock, &s->worker_chan, false);
    kpi_IOLockUnlock(s->lock);

    klog("[RAVYN-BT] acquirePort by '%s' (bluetool_shim=%u)\n", pname[0] ? pname : "?",
         s->is_bluetool ? 1u : 0u);
    return kIOReturnSuccess;
}

IOReturn bt_release_port(void *self) {
    auto *s = static_cast<BtUartService *>(self);
    kpi_IOLockLock(s->lock);
    if (!s->acquired) {
        kpi_IOLockUnlock(s->lock);
        return kIOReturnNotOpen;
    }
    s->active = false;
    s->acquired = false;
    s->is_bluetool = false;
    s->bt_cmd_len = 0u;
    s->receiver = {};
    s->sent = {};
    s->port_state &= ~(kPdSAcquired | kPdSActive | kPdSTxBusy);
    s->port_state |= (kPdSTxqEmpty | kPdSTxqLowWater);
    kpi_IOLockWakeup(s->lock, &s->state_chan, false);
    kpi_IOLockWakeup(s->lock, &s->rx_chan, false);
    kpi_IOLockWakeup(s->lock, &s->tx_chan, false);
    kpi_IOLockWakeup(s->lock, &s->acquire_chan, false);
    kpi_IOLockUnlock(s->lock);
    klog("[RAVYN-BT] releasePort (tx=%llu rx=%llu)\n", static_cast<unsigned long long>(s->total_tx_bytes),
         static_cast<unsigned long long>(s->total_rx_bytes));
    return kIOReturnSuccess;
}

IOReturn bt_set_state(void *self, uint32_t state, uint32_t mask) {
    auto *s = static_cast<BtUartService *>(self);
    kpi_IOLockLock(s->lock);
    if (!s->acquired) {
        kpi_IOLockUnlock(s->lock);
        return kIOReturnNotOpen;
    }
    /* Allow IOSerialBSDClient to control TX/RX enable, TX/RX event flags, DTR, and RTS */
    constexpr uint32_t kWritableMask =
        kPdSTxEnable | kPdSRxEnable | kPdSTxEvent | kPdSRxEvent | kPdRs232SDtr | kPdRs232SRts;
    const uint32_t m = mask & kWritableMask;
    s->port_state = (s->port_state & ~m) | (state & m);
    kpi_IOLockWakeup(s->lock, &s->state_chan, false);
    kpi_IOLockUnlock(s->lock);
    return kIOReturnSuccess;
}

uint32_t bt_get_state(void *self) {
    auto *s = static_cast<BtUartService *>(self);
    kpi_IOLockLock(s->lock);
    const uint32_t st = s->port_state;
    kpi_IOLockUnlock(s->lock);
    return st;
}

IOReturn bt_watch_state(void *self, uint32_t *state, uint32_t mask) {
    if (!state) return kIOReturnBadArgument;
    auto *s = static_cast<BtUartService *>(self);
    const uint32_t desired = *state;

    kpi_IOLockLock(s->lock);
    for (;;) {
        if (!s->acquired || !s->active) {
            *state = s->port_state;
            kpi_IOLockUnlock(s->lock);
            return kIOReturnNotOpen;
        }
        const uint32_t cur = s->port_state;
        if ((mask & ~(desired ^ cur)) != 0u) {
            *state = cur;
            kpi_IOLockUnlock(s->lock);
            return kIOReturnSuccess;
        }
        const int r = kpi_IOLockSleep(s->lock, &s->state_chan, kThreadAbortsafe);
        if (r == kThreadInterrupted) {
            *state = s->port_state;
            kpi_IOLockUnlock(s->lock);
            return kIOReturnAborted;
        }
    }
}

uint32_t bt_next_event(void *self) {
    auto *s = static_cast<BtUartService *>(self);
    kpi_IOLockLock(s->lock);
    const uint32_t ev = (s->acquired && s->active && s->rx_count > 0u) ? kPdEValidDataByte : kPdEEoq;
    kpi_IOLockUnlock(s->lock);
    return ev;
}

IOReturn bt_execute_event(void *self, uint32_t event, uint32_t data) {
    auto *s = static_cast<BtUartService *>(self);
    kpi_IOLockLock(s->lock);
    if (!s->acquired && event != kPdEActive) {
        kpi_IOLockUnlock(s->lock);
        return kIOReturnNotOpen;
    }

    IOReturn ret = kIOReturnSuccess;
    switch (event) {
    case kPdEActive:
        if (data != 0u) {
            s->active = true;
            s->port_state |= (kPdSActive | kPdSTxqEmpty | kPdSTxqLowWater | kPdRs232SDtr | kPdRs232SRts |
                              kPdRs232SCts | kPdRs232SCar | kPdRs232SDsr);
            s->port_state &= ~kPdSTxBusy;
            kpi_IOLockWakeup(s->lock, &s->worker_chan, false);
        } else {
            s->active = false;
            s->port_state &= ~(kPdSActive | kPdSTxBusy);
            kpi_IOLockWakeup(s->lock, &s->state_chan, false);
            kpi_IOLockWakeup(s->lock, &s->rx_chan, false);
            kpi_IOLockWakeup(s->lock, &s->tx_chan, false);
        }
        break;

    case kPdETxqFlush:
        s->sent = {};
        s->tx_head = 0u;
        s->tx_tail = 0u;
        s->tx_count = 0u;
        s->bt_cmd_len = 0u;
        tx_update_state_locked(s);
        break;

    case kPdERxqFlush:
        s->rx_head = 0u;
        s->rx_tail = 0u;
        s->rx_count = 0u;
        s->receiver = {};
        s->port_state |= kPdSRxqEmpty;
        s->port_state &= ~(kPdSRxqFull | kPdSRxqHighWater);
        /* Also drain hardware RX FIFO if not in BlueTool mode */
        if (!s->is_bluetool) {
            for (uint32_t i = 0; i < 64u; ++i) {
                if ((s->uarta.rd32(kUartLsr) & kLsrDr) == 0u) break;
                (void)s->uarta.rd32(kUartRbrThrDll);
            }
        }
        break;

    case kPdEDataRate:
    case kPdERxDataRate:
        /* Keep CYW43455 + uarta locked at 3,000,000 baud 8N1+AFE; record requested rate */
        if (data != 0u) s->reported_baud = data >> 1;
        break;

    case kPdEDataSize:
    case kPdERxDataSize:
        s->data_size = data;
        break;

    case kPdEDataIntegrity:
    case kPdERxDataIntegrity:
        s->parity = data;
        break;

    case kPdRs232EStopBits:
    case kPdRs232ERxStopBits:
        s->stop_bits = data;
        break;

    case kPdEFlowControl:
        s->flow_ctrl = data;
        break;

    case kPdEDataLatency:
    case kPdEDelay:
        s->latency_us = data;
        break;

    case kPdRs232EXonByte:
        s->xon_char = static_cast<uint8_t>(data & 0xffu);
        break;

    case kPdRs232EXoffByte:
        s->xoff_char = static_cast<uint8_t>(data & 0xffu);
        break;

    case kPdRs232EMinLatency:
    case kPdRs232ELineBreak:
    case kPdEExtClockMode:
    case kPdETxqSize:
    case kPdERxqSize:
    case kPdETxqLowWater:
    case kPdERxqLowWater:
    case kPdETxqHighWater:
    case kPdERxqHighWater:
        break;

    default:
        break;
    }

    kpi_IOLockUnlock(s->lock);
    return ret;
}

IOReturn bt_request_event(void *self, uint32_t event, uint32_t *data) {
    if (!data) return kIOReturnBadArgument;
    auto *s = static_cast<BtUartService *>(self);
    kpi_IOLockLock(s->lock);

    IOReturn ret = kIOReturnSuccess;
    switch (event) {
    case kPdEActive:
        *data = s->active ? 1u : 0u;
        break;
    case kPdETxqSize:
        *data = kTxRingSize;
        break;
    case kPdERxqSize:
        *data = kRxRingSize;
        break;
    case kPdETxqAvailable:
        *data = (s->tx_count < kTxRingSize) ? (kTxRingSize - s->tx_count) : 0u;
        break;
    case kPdERxqAvailable:
        *data = s->rx_count;
        break;
    case kPdEDataRate:
    case kPdERxDataRate:
        *data = s->reported_baud << 1;
        break;
    case kPdEDataSize:
    case kPdERxDataSize:
        *data = s->data_size;
        break;
    case kPdEDataIntegrity:
    case kPdERxDataIntegrity:
        *data = s->parity;
        break;
    case kPdRs232EStopBits:
    case kPdRs232ERxStopBits:
        *data = s->stop_bits;
        break;
    case kPdEFlowControl:
        *data = s->flow_ctrl;
        break;
    case kPdEDataLatency:
    case kPdEDelay:
        *data = s->latency_us;
        break;
    case kPdRs232EXonByte:
        *data = s->xon_char;
        break;
    case kPdRs232EXoffByte:
        *data = s->xoff_char;
        break;
    default:
        *data = 0u;
        break;
    }

    kpi_IOLockUnlock(s->lock);
    return ret;
}

IOReturn bt_enqueue_event(void *self, uint32_t event, uint32_t data, bool) {
    return bt_execute_event(self, event, data);
}

IOReturn bt_dequeue_event(void *self, uint32_t *event, uint32_t *data, bool sleep) {
    if (!event || !data) return kIOReturnBadArgument;
    auto *s = static_cast<BtUartService *>(self);
    kpi_IOLockLock(s->lock);
    while (s->rx_count == 0u) {
        if (!s->acquired || !s->active) {
            *event = kPdEEoq;
            *data = 0u;
            kpi_IOLockUnlock(s->lock);
            return kIOReturnNotOpen;
        }
        if (!sleep) {
            *event = kPdEEoq;
            *data = 0u;
            kpi_IOLockUnlock(s->lock);
            return kIOReturnSuccess;
        }
        const int r = kpi_IOLockSleep(s->lock, &s->rx_chan, kThreadAbortsafe);
        if (r == kThreadInterrupted) {
            *event = kPdEEoq;
            *data = 0u;
            kpi_IOLockUnlock(s->lock);
            return kIOReturnAborted;
        }
    }
    *event = kPdEValidDataByte;
    *data = s->rx_buf[s->rx_head];
    s->rx_head = (s->rx_head + 1u) % kRxRingSize;
    --s->rx_count;
    if (s->rx_count == 0u) s->port_state |= kPdSRxqEmpty;
    kpi_IOLockUnlock(s->lock);
    return kIOReturnSuccess;
}

IOReturn bt_enqueue_data(void *self, uint8_t *buffer, uint32_t size, uint32_t *count, bool sleep) {
    if (!count || (!buffer && size > 0u)) return kIOReturnBadArgument;
    *count = 0u;
    if (size == 0u) return kIOReturnSuccess;

    auto *s = static_cast<BtUartService *>(self);
    kpi_IOLockLock(s->lock);
    if (!s->acquired || !s->active) {
        kpi_IOLockUnlock(s->lock);
        return kIOReturnNotOpen;
    }

    if (s->is_bluetool) {
        handle_bluetool_tx_locked(s, buffer, size);
        *count = size;
        if (s->tx_count > 0u) {
            kpi_IOLockWakeup(s->lock, &s->worker_chan, false);
        }
        kpi_IOLockUnlock(s->lock);
        return kIOReturnSuccess;
    }

    uint32_t sent = 0u;
    while (sent < size) {
        if (!s->acquired || !s->active) {
            *count = sent;
            kpi_IOLockUnlock(s->lock);
            return kIOReturnNotOpen;
        }
        while (sent < size && s->tx_count < kTxRingSize) {
            s->tx_buf[s->tx_tail] = buffer[sent++];
            s->tx_tail = (s->tx_tail + 1u) % kTxRingSize;
            ++s->tx_count;
            ++s->total_tx_bytes;
        }
        tx_update_state_locked(s);
        kpi_IOLockWakeup(s->lock, &s->worker_chan, false);

        if (sent >= size || !sleep) break;
        const int r = kpi_IOLockSleep(s->lock, &s->tx_chan, kThreadAbortsafe);
        if (r == kThreadInterrupted) {
            *count = sent;
            kpi_IOLockUnlock(s->lock);
            return kIOReturnAborted;
        }
    }

    *count = sent;
    kpi_IOLockUnlock(s->lock);
    return kIOReturnSuccess;
}

IOReturn bt_dequeue_data(void *self, uint8_t *buffer, uint32_t size, uint32_t *count, uint32_t min) {
    if (!count || (!buffer && size > 0u)) return kIOReturnBadArgument;
    *count = 0u;
    if (size == 0u) return kIOReturnSuccess;

    auto *s = static_cast<BtUartService *>(self);
    const uint32_t target_min = (min < size) ? min : size;

    kpi_IOLockLock(s->lock);
    while (s->rx_count < target_min) {
        if (!s->acquired || !s->active) {
            kpi_IOLockUnlock(s->lock);
            return kIOReturnNotOpen;
        }
        if (target_min == 0u) break;
        const int r = kpi_IOLockSleep(s->lock, &s->rx_chan, kThreadAbortsafe);
        if (r == kThreadInterrupted) {
            kpi_IOLockUnlock(s->lock);
            return kIOReturnAborted;
        }
    }

    uint32_t got = 0u;
    while (got < size && s->rx_count > 0u) {
        buffer[got++] = s->rx_buf[s->rx_head];
        s->rx_head = (s->rx_head + 1u) % kRxRingSize;
        --s->rx_count;
    }
    if (s->rx_count == 0u) {
        s->port_state |= kPdSRxqEmpty;
        s->port_state &= ~(kPdSRxqFull | kPdSRxqHighWater);
    } else if (s->rx_count < kRxRingSize) {
        s->port_state &= ~kPdSRxqFull;
    }

    *count = got;
    kpi_IOLockUnlock(s->lock);
    return kIOReturnSuccess;
}

/* --------------------------------------------------------------------------
 * Async bringup thread (zero impact on IOFindBSDRoot / APFS mount latency)
 * -------------------------------------------------------------------------- */
void bt_bringup_thread(void *arg) {
    auto *s = static_cast<BtUartService *>(arg);
    MmioRegion hcd;
    boot::BluetoothHcdDescriptor desc{};
    if (!map_hcd(hcd, desc)) {
        klog("[RAVYN-BT] HCD handoff missing or invalid (stage via malum_pack.py --bt-hcd)\n");
        return;
    }

    mbox::Telemetry tel{};
    mbox::query_telemetry(tel);
    const bool is_d0 = board::is_bcm2712_d0(tel.board_rev);
    klog("[RAVYN-BT] Bringing up CYW43455 Bluetooth (BCM2712 %s, board_rev=0x%x)\n", is_d0 ? "D0" : "C0",
         tel.board_rev);

    configure_pinctrl(s->pinctrl, is_d0);
    power_cycle_cyw43455(s->gio);
    uarta_set_baud(s->uarta, kBaudInit);

    if (!upload_cyw43455_firmware(s->uarta, hcd, desc.size)) {
        klog("[RAVYN-BT] CYW43455 bringup failed; BLTH serial port not registered\n");
        return;
    }
    s->hw_ready = true;

    auto *svc = reinterpret_cast<IOService *>(s);
    IOService *resources = kpi_IOService_getResourceService();
    if (!resources || !kpi_IOService_attach(svc, resources)) {
        klog("[RAVYN-BT] Failed to attach BLTH to IOResources\n");
        return;
    }

    /* Start UART RX/TX pump thread before publishing BLTH to IOSerialBSDClient */
    kpi_IOCreateThread(bt_io_worker, s);
    kpi_IOService_registerService(svc, 0u);
    klog("[RAVYN-BT] Registered IORS232SerialStreamSync 'BLTH' -> /dev/cu.BLTH ready\n");
}

} // namespace

bool enabled() noexcept {
    int bt = 0;
    return kpi_PE_parse_boot_argn("malum_bt", &bt, sizeof(bt)) && bt == 1;
}

bool register_bluetooth() noexcept {
    if (!enabled()) return false;
    if (g_bt) return true;

    /* Enable per-process kern.hv_vmm_present=0 override for bluetoothd */
    g_vmm_hide_for_bluetoothd = true;

    auto *s = static_cast<BtUartService *>(kpi_IOMallocData(sizeof(BtUartService)));
    if (!s) return false;
    mem_zero(s, sizeof(BtUartService));

    s->lock = kpi_IOLockAlloc();
    s->rx_buf = static_cast<uint8_t *>(kpi_IOMallocData(kRxRingSize));
    s->tx_buf = static_cast<uint8_t *>(kpi_IOMallocData(kTxRingSize));
    if (!s->lock || !s->rx_buf || !s->tx_buf) {
        klog("[RAVYN-BT] Failed to allocate lock/ring buffers\n");
        return false;
    }

    if (!s->pinctrl.map(kPinctrlPhys, 0x40u) || !s->gio.map(kGioPhys, 0x40u) ||
        !s->uarta.map(kUartaPhys, 0x40u)) {
        klog("[RAVYN-BT] Failed to map BCM2712 pinctrl/gio/uarta MMIO\n");
        return false;
    }

    /* Register OSMetaClass synchronously during single-threaded bsd_init using
     * FairPlayIOKit (the host kext module), so postModLoad converts className
     * from raw C-string to OSSymbol* cleanly with zero concurrent kext-load races. */
    void *mod = kpi_OSMetaClass_preModLoad("com.apple.driver.FairPlayIOKit");
    const bool meta_ok = g_bt_meta.init("RavynPi5BluetoothUART", &kpi_gMetaClass_IORS232SerialStreamSync,
                                        static_cast<uint32_t>(sizeof(BtUartService)), bt_meta_alloc);
    kpi_OSMetaClass_postModLoad(mod);
    if (!meta_ok) {
        klog("[RAVYN-BT] Failed to initialize OSMetaClass\n");
        return false;
    }

    g_bt_vptr = clone_vtable(kpi_vtable_IORS232SerialStreamSync, kpi::kVtableSlotsIORS232SerialStreamSync);
    if (!g_bt_vptr) {
        klog("[RAVYN-BT] Failed to clone IORS232SerialStreamSync vtable\n");
        return false;
    }

    set_vslot(g_bt_vptr, kpi::kSlotGetMetaClass, bt_get_metaclass);
    set_vslot(g_bt_vptr, kpi::kSlotFree, bt_free);
    set_vslot(g_bt_vptr, kpi::kSlotSerAttach, kpi_IOService_attach);
    set_vslot(g_bt_vptr, kpi::kSlotSerAcquirePort, bt_acquire_port);
    set_vslot(g_bt_vptr, kpi::kSlotSerReleasePort, bt_release_port);
    set_vslot(g_bt_vptr, kpi::kSlotSerSetState, bt_set_state);
    set_vslot(g_bt_vptr, kpi::kSlotSerGetState, bt_get_state);
    set_vslot(g_bt_vptr, kpi::kSlotSerWatchState, bt_watch_state);
    set_vslot(g_bt_vptr, kpi::kSlotSerNextEvent, bt_next_event);
    set_vslot(g_bt_vptr, kpi::kSlotSerExecuteEvent, bt_execute_event);
    set_vslot(g_bt_vptr, kpi::kSlotSerRequestEvent, bt_request_event);
    set_vslot(g_bt_vptr, kpi::kSlotSerEnqueueEvent, bt_enqueue_event);
    set_vslot(g_bt_vptr, kpi::kSlotSerDequeueEvent, bt_dequeue_event);
    set_vslot(g_bt_vptr, kpi::kSlotSerEnqueueData, bt_enqueue_data);
    set_vslot(g_bt_vptr, kpi::kSlotSerDequeueData, bt_dequeue_data);

    kpi_IORS232SerialStreamSync_ctor(s, g_bt_meta.as_meta());
    install_vptr(s, g_bt_vptr);
    kpi_OSMetaClass_instanceConstructed(g_bt_meta.as_meta());

    auto *svc = reinterpret_cast<IOService *>(s);
    if (!kpi_IOService_init(svc, nullptr)) {
        klog("[RAVYN-BT] IOService::init failed\n");
        return false;
    }

    kpi_IORegistryEntry_setName(svc, "BLTH", nullptr);
    kpi_IORegistryEntry_setPropStr(svc, "IOTTYBaseName", "BLTH");
    kpi_IORegistryEntry_setPropStr(svc, "IOTTYSuffix", "");

    s->reported_baud = kBaudHigh;
    s->data_size = 16u; /* 8 bits in half-bit units */
    s->parity = 1u;     /* PD_RS232_PARITY_NONE */
    s->stop_bits = 2u;  /* 1 stop bit in half-bit units */
    s->xon_char = 0x11u;
    s->xoff_char = 0x13u;
    s->port_state = kPdSTxqEmpty | kPdSTxqLowWater | kPdSRxqEmpty | kPdRs232SDtr | kPdRs232SRts |
                    kPdRs232SCts | kPdRs232SCar | kPdRs232SDsr;

    g_bt = s;
    kpi_IOCreateThread(bt_bringup_thread, s);
    return true;
}

} // namespace ravyn::bt

/* Hooked at sysctl_hv_vmm_present (resolved dynamically from the kernelcache by
 * gen_vma2_kpi.find_sysctl_hv_vmm_present in build_malum_kext.py).
 * Returns 0 ONLY for /usr/sbin/bluetoothd when malum_bt=1 is active so stock macOS bluetoothd
 * enables real hardware UART transport (H4BC) while every other process continues to see
 * the global /defaults vmm-present value unchanged. */
extern "C" int ravyn_hv_vmm_present_hook(void *oidp, void *arg1, int arg2, void *req) {
    (void)arg1;
    (void)arg2;
    int vmm_present = 0;
    bool hide = false;
    if (ravyn::bt::g_vmm_hide_for_bluetoothd) {
        char pname[32];
        ravyn::mem_zero(pname, sizeof(pname));
        kpi_proc_selfname(pname, static_cast<int>(sizeof(pname)));
        hide = ravyn::bt::str_eq(pname, "bluetoothd");
    }
    if (!hide) {
        uint32_t def_val = 0u;
        (void)kpi_PE_get_default("vmm-present", &def_val, sizeof(def_val));
        vmm_present = (def_val != 0u) ? 1 : 0;
    }
    return kpi_sysctl_handle_int(oidp, &vmm_present, 0, req);
}
