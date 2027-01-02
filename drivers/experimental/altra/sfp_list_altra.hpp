// SPDX-License-Identifier: MIT
#pragma once

#include <stdint.h>

namespace malum::sfp_altra {

struct ListedPort; /* one port's objects in the I/O Registry */

/* Lists a BSD Ethernet interface where macOS looks for network services. One call at a time; nullptr if it fails. */
ListedPort *list_port(void *ifnet, const char *prefix, uint32_t unit, const uint8_t mac[6]) noexcept;
void list_link(ListedPort *port, bool up, uint64_t bits_per_second) noexcept;

} // namespace malum::sfp_altra
