#pragma once
/* Clean-room RP1 Cadence GEM Gigabit Ethernet (0x1f00100000) driver for macOS 27.2.1. */

#include "eth_tx.hpp"

#include <stdint.h>

namespace ravyn::eth {

void register_timesync_ethernet_stub() noexcept;
void update_ethernet_stub_link(bool up, uint32_t speed_mbps) noexcept;
bool register_ethernet() noexcept;
bool is_online() noexcept;
void get_mac_address(uint8_t out_mac[6]) noexcept;
void *get_ifnet() noexcept;
uint64_t rp1_bar1_phys() noexcept;
eth_tx::Counters get_tx_counters() noexcept;

} // namespace ravyn::eth
