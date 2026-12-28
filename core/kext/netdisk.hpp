#pragma once
/* A disk that is an image file on another computer, reached over the RP1 Ethernet port.
 *
 *   malum_netdisk=1  attach it after the startup disk, as an extra disk
 *   malum_netdisk=2  it is the startup disk. The microSD driver is not started at all and no other
 *                    disk is published before root, so nothing else can become root. Without the
 *                    server, macOS waits.
 *   malum_netdisk_ip, malum_netdisk_server   IPv4 addresses as hex numbers
 *                    (defaults 0xC0A84D03 = 192.168.77.3 and 0xC0A84D01 = 192.168.77.1)
 *
 * The disk has its own IP address next to macOS's own on the same port. eth_rp1_macb.cpp gives
 * receive() every frame before macOS sees it, and keeps the hardware on while macOS takes en0 down.
 * Server: malum-bmc/host/pi5_netdisk_server.py. Protocol: netdisk_core.hpp. */

#include <stdint.h>

namespace malum::netdisk {

/* True in mode 2. Reads the boot-arg, so it can be asked before start(). */
bool is_root() noexcept;
/* True once start() has set the client up. */
bool enabled() noexcept;
void start() noexcept;
/* One received Ethernet frame. True: it was for the disk and macOS must not get it. */
bool receive(const uint8_t *frame, uint32_t length) noexcept;
void root_device_resolved() noexcept;
/* Halt/restart, before the Ethernet hardware stops: finish what is outstanding and flush. */
void quiesce() noexcept;

} // namespace malum::netdisk
