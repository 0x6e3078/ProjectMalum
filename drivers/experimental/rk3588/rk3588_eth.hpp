/* SPDX-License-Identifier: MIT */
#pragma once
/* What the RK3588 Ethernet drivers share: Darwin's interface constants and the way en0 is attached. */

#include "rk3588_eth_mac.hpp"
#include "vma2_kpi.hpp"

namespace malum::rk3588_eth {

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
inline constexpr unsigned long kSiocGifMedia =
    0xC02C6938UL; /* Darwin ARM64 packed struct ifmediareq (44 B) */
inline constexpr unsigned long kSiocGifXMedia = 0xC02C6948UL;
inline constexpr unsigned long kSiocGifMedia64 = 0xC0306938UL;
inline constexpr unsigned long kSiocGifMedia32 = 0xC0286938UL;
inline constexpr unsigned long kSiocGifXMedia32 = 0xC0286948UL;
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
    uint64_t ifm_ulist;
};
static_assert(sizeof(IfMediaReq64) == 48 && offsetof(IfMediaReq64, ifm_ulist) == 40);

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

/* The PHY uses autonegotiation. Forced speeds are not selectable. */
inline errno_t set_media(const void *data) noexcept {
    if (!data) return 22;
    int media;
    __builtin_memcpy(&media, static_cast<const uint8_t *>(data) + 16, sizeof(media));
    return media == (kIfmEther | kIfmAuto) ? 0 : 45; /* EOPNOTSUPP */
}

/* XNU net/if.h and if_private.h. Only the first 36 bytes are common. The packed
 * 64-bit pointer is unaligned and the 32-bit address must be zero extended. */
inline errno_t fill_media(unsigned long command, void *data, bool up, uint32_t speed_mbps, bool full_duplex,
                          bool pause) noexcept {
    if (!data) return 22;
    auto *bytes = static_cast<uint8_t *>(data);
    int count;
    __builtin_memcpy(&count, bytes + 32, sizeof(count));
    if (count < 0) return 22;
    uint64_t user = 0;
    switch (command) {
    case kSiocGifMedia32:
    case kSiocGifXMedia32:
        __builtin_memcpy(&user, bytes + 36, 4);
        break;
    case kSiocGifMedia:
    case kSiocGifXMedia:
        __builtin_memcpy(&user, bytes + 36, 8);
        break;
    case kSiocGifMedia64:
    case kSiocGifXMedia64:
        __builtin_memcpy(&user, bytes + 40, 8);
        break;
    default:
        return 22;
    }
    IfMediaReq64 req{};
    req.ifm_current = kIfmEther | kIfmAuto;
    req.ifm_mask = 0;
    req.ifm_status = kIfmAvalid | (up ? kIfmActive : 0);
    int active = kIfmEther;
    if (up) {
        if (speed_mbps == 2500u)
            active |= kIfm2500T;
        else if (speed_mbps == 1000u)
            active |= kIfm1000T;
        else if (speed_mbps == 100u)
            active |= kIfm100Tx;
        else
            active |= kIfm10T;
        active |= full_duplex ? (kIfmFdx | (pause ? kIfmFlow : 0)) : kIfmHdx;
    }
    req.ifm_active = active;
    req.ifm_count = 1;
    __builtin_memcpy(bytes + 16, &req.ifm_current, 5 * sizeof(int));
    if (!user || !count) return 0;
    return kpi_copyout(&req.ifm_current, user, sizeof(int));
}

struct Interface {
    const char *id; /* unique name of the driver */
    void *softc;
    errno_t (*output)(ifnet_t, mbuf_t);
    errno_t (*ioctl)(ifnet_t, unsigned long, void *);
    const uint8_t *mac;
    uint32_t mtu;
    uint64_t baudrate; /* 0 while the link is down */
};

/* Creates en0. `ifp` is set before macOS can call output() or ioctl(). */
bool attach_en0(const Interface &config, ifnet_t &ifp) noexcept;

/* The IOEthernetInterface that lets configd find en0 and start DHCP. IOTimeSync waits for one too, and WindowServer
 * for IOTimeSync. Works once, and starts without a link. Returns whether the entry is there. */
bool register_io_ethernet_registry(ifnet_t ifp, const uint8_t mac[6]) noexcept;
void update_registry_link(bool up, uint32_t speed_mbps) noexcept;
void update_registry_mac(const uint8_t mac[6]) noexcept;

} // namespace malum::rk3588_eth
