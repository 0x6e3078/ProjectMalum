#pragma once
/* Internal IOKit IOHIDDevice bridge shared between rk3588_usb2_ohci.cpp and rk3588_usb2_hid.cpp. */

#include <stdint.h>

#include "vma2_kpi.hpp"

namespace malum::rk3588_usb2 {

inline constexpr uint32_t kMaxHidPerHc = 8u;
inline constexpr uint32_t kTdsPerHidSlot = 4u;
inline constexpr uint32_t kHidBufStride = 64u;

struct HidSlot {
    bool active;
    uint8_t hc_idx;
    uint8_t slot_idx;
    uint8_t dev_addr;
    uint8_t hub_port; /* 0 = root port device, 1..8 = downstream hub port */
    uint8_t if_num;
    uint8_t proto; /* 1=keyboard, 2=mouse, 0=generic HID */
    uint8_t ep_addr;
    uint8_t active_td; /* 0..3 ring index of currently active TD */
    uint8_t tail_td;   /* 0..3 ring index of current dummy tail TD */
    bool low_speed;
    bool got_report;
    bool logged_set_report;
    uint16_t vid;
    uint16_t pid;
    uint16_t dev_mps0;
    uint16_t ep_mps;
    uint16_t report_desc_len;
    uint8_t err_logs;
    uint8_t fail_count;
    uint32_t report_count;
    uint8_t out_report_id;
    uint8_t out_len;
    uint8_t out_report[8];
    volatile bool out_pending;
    IOBufferMemoryDescriptor *report_bmd;
    uint8_t *report_kbuf;
    void *iohid_obj;
    uint8_t report_desc[512];
};

bool publish_iohid_device(HidSlot &h) noexcept;
void terminate_iohid_device(HidSlot &h) noexcept;

} // namespace malum::rk3588_usb2
