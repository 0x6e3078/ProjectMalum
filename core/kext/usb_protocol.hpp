#pragma once
/* Clean-room USB 2.0/3.0, xHCI 1.1, Hub, and Mass Storage BOT/SCSI protocol definitions. */

#include <stdint.h>

namespace malum::usb {

inline constexpr uint8_t kClassAudio = 0x01u;
inline constexpr uint8_t kClassCdc = 0x02u;
inline constexpr uint8_t kClassHid = 0x03u;
inline constexpr uint8_t kClassMassStorage = 0x08u;
inline constexpr uint8_t kClassHub = 0x09u;
inline constexpr uint8_t kClassCdcData = 0x0Au;
inline constexpr uint8_t kClassVideo = 0x0Eu;
inline constexpr uint8_t kClassWireless = 0xE0u;
inline constexpr uint8_t kClassVendor = 0xFFu;

inline constexpr uint8_t kMscSubScsi = 0x06u;
inline constexpr uint8_t kMscProtoBbb = 0x50u;
inline constexpr uint8_t kMscProtoUasp = 0x62u;

inline constexpr uint32_t kTrbDisableSlot = 10u;
inline constexpr uint32_t kTrbEvaluateCtx = 13u;
inline constexpr uint32_t kTrbResetEp = 14u;
inline constexpr uint32_t kTrbStopEp = 15u;
inline constexpr uint32_t kTrbSetTrDeq = 16u;
inline constexpr uint32_t kTrbResetDev = 17u;

inline constexpr uint32_t kCompSuccess = 1u;
inline constexpr uint32_t kCompStall = 6u;
inline constexpr uint32_t kCompShortPkt = 13u;

inline constexpr uint16_t kHubFeatPortReset = 4u;
inline constexpr uint16_t kHubFeatPortPower = 8u;
inline constexpr uint16_t kHubFeatCPortConn = 16u;
inline constexpr uint16_t kHubFeatCPortReset = 20u;

inline constexpr uint16_t kHubPortChangeConn = (1u << 0); /* wPortChange */
inline constexpr uint16_t kHubPortStatConn = (1u << 0);
inline constexpr uint16_t kHubPortStatEnable = (1u << 1);
inline constexpr uint16_t kHubPortStatReset = (1u << 4);
inline constexpr uint16_t kHubPortStatLowSpeed = (1u << 9);
inline constexpr uint16_t kHubPortStatHighSpeed = (1u << 10);

inline constexpr uint32_t kCbwSignature = 0x43425355u;
inline constexpr uint32_t kCswSignature = 0x53425355u;

struct __attribute__((packed)) BulkCbw {
    uint32_t signature;
    uint32_t tag;
    uint32_t data_xfer_len;
    uint8_t flags;
    uint8_t lun;
    uint8_t cb_len;
    uint8_t cb[16];
};
static_assert(sizeof(BulkCbw) == 31u, "USB BOT CBW must be 31 bytes");

struct __attribute__((packed)) BulkCsw {
    uint32_t signature;
    uint32_t tag;
    uint32_t data_residue;
    uint8_t status;
};
static_assert(sizeof(BulkCsw) == 13u, "USB BOT CSW must be 13 bytes");

inline constexpr uint8_t kScsiTestUnitReady = 0x00u;
inline constexpr uint8_t kScsiRequestSense = 0x03u;
inline constexpr uint8_t kScsiInquiry = 0x12u;
inline constexpr uint8_t kScsiReadCapacity10 = 0x25u;
inline constexpr uint8_t kScsiRead10 = 0x28u;
inline constexpr uint8_t kScsiWrite10 = 0x2Au;
inline constexpr uint8_t kScsiSyncCache10 = 0x35u;
inline constexpr uint8_t kScsiRead16 = 0x88u;
inline constexpr uint8_t kScsiWrite16 = 0x8Au;
inline constexpr uint8_t kScsiServiceActionIn16 = 0x9Eu;
inline constexpr uint8_t kScsiSaReadCapacity16 = 0x10u;

inline const char *class_name(uint8_t cls) noexcept {
    switch (cls) {
    case kClassAudio:
        return "Audio";
    case kClassCdc:
        return "CDC/Net";
    case kClassHid:
        return "HID";
    case kClassMassStorage:
        return "MassStorage";
    case kClassHub:
        return "Hub";
    case kClassCdcData:
        return "CDC-Data";
    case kClassVideo:
        return "Video/UVC";
    case kClassWireless:
        return "Wireless";
    case kClassVendor:
        return "Vendor";
    default:
        return "Other";
    }
}

} // namespace malum::usb
