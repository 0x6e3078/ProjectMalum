#pragma once
/* Clean-room RP1 Cadence GEM Gigabit Ethernet (0x1f00100000) driver for macOS 27.2.1. */

#include "eth_tx.hpp"

#include <stdint.h>

namespace malum::eth {

void register_timesync_ethernet_stub() noexcept;
void update_ethernet_stub_link(bool up, uint32_t speed_mbps) noexcept;
/* A counter for the health check, on the en0 controller in the registry. */
void publish_ethernet_counter(const char *key, uint64_t value) noexcept;
/* Publish a MAC found after the stub registered (SA1B/SA1T fallback). */
void update_ethernet_stub_mac(const uint8_t mac[6]) noexcept;
/* Board MAC from the VideoCore mailbox, else the firmware FDT (ethernet@100000). */
bool board_mac(uint8_t out_mac[6]) noexcept;
bool register_ethernet() noexcept;
bool is_online() noexcept;
void get_mac_address(uint8_t out_mac[6]) noexcept;
void *get_ifnet() noexcept;
uint64_t rp1_bar1_phys() noexcept;
eth_tx::Counters get_tx_counters() noexcept;
/* Halt/restart path only: stop GEM TX/RX DMA (THALT, then TE/RE off). */
void quiesce() noexcept;

/* For the network disk (netdisk.hpp), which shares the port with en0. raw_prepare() reserves a
 * pool of transmit frames; from then on the hardware stays on while macOS takes en0 down, and
 * every received frame is offered to netdisk::receive() first. raw_tx() copies one complete
 * Ethernet frame into the pool (false: no room now), raw_kick() starts the transmitter. */
bool raw_prepare() noexcept;
bool raw_tx(const void *head, uint32_t head_len, const void *body, uint32_t body_len) noexcept;
void raw_kick() noexcept;
bool link_is_up() noexcept;

} // namespace malum::eth
