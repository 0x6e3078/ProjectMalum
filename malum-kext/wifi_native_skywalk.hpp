#pragma once
/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission. */

#include "cyw43455_scan.hpp"

struct IOSkywalkPacket;
struct IOSkywalkPacketBufferPool;
struct IOSkywalkRxCompletionQueue;
struct IOSkywalkTxCompletionQueue;

namespace malum::wifi_native {
class ControlLink;
}

namespace malum::wifi_native::native {

enum class PacketTransmission : uint8_t { Sent, Retry, Dropped };
using SendFrame = PacketTransmission (*)(void *, ByteView) noexcept;

// Use the registered IOSkywalkNetworkPacket pool on its owning worker. Returns a packet with a copy of the
// frame, or null if the pool is empty or the frame does not fit.
::IOSkywalkPacket *fill_skywalk_packet(::IOSkywalkPacketBufferPool &pool, ByteView frame) noexcept;
// Hands filled packets to macOS in order. On error all of them go back to the pool. A successful enqueue
// transfers ownership. The count must be smaller than the queue's capacity.
bool deliver_skywalk_packets(::IOSkywalkPacketBufferPool &pool, ::IOSkywalkRxCompletionQueue &queue,
                             ::IOSkywalkPacket *const *packets, unsigned count) noexcept;

// A submitted TX packet belongs to the caller until completion. Retry keeps
// it pending and leaves the queue untouched. Sent and Dropped both complete it.
PacketTransmission transmit_skywalk_packet(::IOSkywalkTxCompletionQueue &queue, ::IOSkywalkPacket &packet,
                                           SendFrame send, void *context) noexcept;
PacketTransmission transmit_skywalk_packet(ControlLink &radio, ::IOSkywalkTxCompletionQueue &queue,
                                           ::IOSkywalkPacket &packet) noexcept;
// Copy packet payload directly into caller-provided buffer (up to kStationFrameMax). Returns 0 on failure.
unsigned copy_skywalk_tx_payload(const ::IOSkywalkPacket &packet, uint8_t *dst, unsigned capacity) noexcept;
// Batch-complete Sent/Dropped TX packets with a single Skywalk queue KPI call.
void complete_skywalk_tx_packets(::IOSkywalkTxCompletionQueue &queue, ::IOSkywalkPacket **packets,
                                 unsigned count) noexcept;

} // namespace malum::wifi_native::native
