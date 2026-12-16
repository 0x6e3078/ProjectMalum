#pragma once
/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission. */

#include "cyw43455_scan.hpp"

struct IOSkywalkPacket;
struct IOSkywalkPacketBufferPool;
struct IOSkywalkRxCompletionQueue;
struct IOSkywalkTxCompletionQueue;

namespace ravyn::wifi_native {
class ControlLink;
}

namespace ravyn::wifi_native::native {

enum class PacketTransmission : uint8_t { Sent, Retry, Dropped };
using SendFrame = PacketTransmission (*)(void *, ByteView) noexcept;

// Use the registered IOSkywalkNetworkPacket pool on its owning worker. On error the
// packet is returned to its pool. A successful enqueue transfers ownership.
bool receive_skywalk_frame(::IOSkywalkPacketBufferPool &pool, ::IOSkywalkRxCompletionQueue &queue,
                           ByteView frame) noexcept;

// A submitted TX packet belongs to the caller until completion. Retry keeps
// it pending and leaves the queue untouched. Sent and Dropped both complete it.
PacketTransmission transmit_skywalk_packet(::IOSkywalkTxCompletionQueue &queue, ::IOSkywalkPacket &packet,
                                           SendFrame send, void *context) noexcept;
PacketTransmission transmit_skywalk_packet(ControlLink &radio, ::IOSkywalkTxCompletionQueue &queue,
                                           ::IOSkywalkPacket &packet) noexcept;

} // namespace ravyn::wifi_native::native
