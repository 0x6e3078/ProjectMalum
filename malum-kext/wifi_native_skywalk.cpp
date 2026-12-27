/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission. */
#include "wifi_native_skywalk.hpp"
#include "cyw43455_station.hpp"
#include "wifi_sdio_perf.hpp"

struct IOSkywalkNetworkPacket;
struct IOSkywalkPacketQueue;
struct IOSkywalkPacketBuffer;
struct IOSkywalkMemorySegment;

extern "C" {
int32_t kpi_SkywalkPool_allocatePacket(IOSkywalkPacketBufferPool *, IOSkywalkPacket **, unsigned);
void kpi_SkywalkPool_deallocatePacket(IOSkywalkPacketBufferPool *, IOSkywalkPacket *);
int32_t kpi_SkywalkPacket_prepare(IOSkywalkPacket *, IOSkywalkPacketQueue *, uint64_t, unsigned);
unsigned kpi_SkywalkPacket_getPacketBuffers(const IOSkywalkPacket *, IOSkywalkPacketBuffer **, unsigned);
unsigned kpi_SkywalkPacket_getPacketBufferCount(const IOSkywalkPacket *);
int32_t kpi_SkywalkPacket_setDataOffsetAndLength(IOSkywalkPacket *, uint16_t, unsigned);
int32_t kpi_SkywalkNetworkPacket_setLinkHeaderLength(IOSkywalkNetworkPacket *, uint8_t);
unsigned kpi_SkywalkBuffer_getBufferSize(const IOSkywalkPacketBuffer *);
unsigned kpi_SkywalkBuffer_getDataLength(const IOSkywalkPacketBuffer *);
uint16_t kpi_SkywalkBuffer_getDataOffset(const IOSkywalkPacketBuffer *);
const IOSkywalkMemorySegment *kpi_SkywalkBuffer_getMemorySegment(const IOSkywalkPacketBuffer *);
size_t kpi_SkywalkBuffer_getMemorySegmentOffset(const IOSkywalkPacketBuffer *);
uint8_t *kpi_SkywalkMemorySegment_getVirtualAddress(const IOSkywalkMemorySegment *);
int32_t kpi_SkywalkRxQueue_enqueuePackets(IOSkywalkRxCompletionQueue *, IOSkywalkPacket *const *, unsigned,
                                          unsigned);
int32_t kpi_SkywalkTxQueue_enqueuePackets(IOSkywalkTxCompletionQueue *, IOSkywalkPacket *const *, unsigned,
                                          unsigned);
void kpi_SkywalkTxQueue_completePackets(IOSkywalkTxCompletionQueue *, IOSkywalkPacket **, unsigned);
}

namespace malum::wifi_native::native {
namespace {

constexpr unsigned kEthernetHeaderBytes = 14;
constexpr unsigned kTxFragments = 8;

uint8_t *buffer_address(const IOSkywalkPacketBuffer *buffer) noexcept {
    const auto *segment = kpi_SkywalkBuffer_getMemorySegment(buffer);
    if (!segment) return nullptr;
    auto *base = kpi_SkywalkMemorySegment_getVirtualAddress(segment);
    return base ? base + kpi_SkywalkBuffer_getMemorySegmentOffset(buffer) : nullptr;
}

unsigned copy_tx_into(const ::IOSkywalkPacket &packet, uint8_t *dst, unsigned dst_cap) noexcept {
    const unsigned count = kpi_SkywalkPacket_getPacketBufferCount(&packet);
    IOSkywalkPacketBuffer *buffers[kTxFragments];
    if (!count || count > kTxFragments ||
        kpi_SkywalkPacket_getPacketBuffers(&packet, buffers, count) != count)
        return 0;

    unsigned copied = 0;
    for (unsigned index = 0; index < count; ++index) {
        const auto *buffer = buffers[index];
        if (!buffer) return 0;
        const unsigned length = kpi_SkywalkBuffer_getDataLength(buffer);
        const unsigned offset = kpi_SkywalkBuffer_getDataOffset(buffer);
        const unsigned capacity = kpi_SkywalkBuffer_getBufferSize(buffer);
        if (offset > capacity || length > capacity - offset || length > dst_cap - copied) return 0;
        if (!length) continue;
        const auto *bytes = buffer_address(buffer);
        if (!bytes) return 0;
        wifi_perf::fast_copy(dst + copied, bytes + offset, length);
        copied += length;
    }
    return copied >= kEthernetHeaderBytes ? copied : 0;
}

ByteView copy_tx_frame(const ::IOSkywalkPacket &packet, uint8_t (&frame)[kStationFrameMax]) noexcept {
    const unsigned copied = copy_tx_into(packet, frame, sizeof(frame));
    return copied ? ByteView{frame, copied} : ByteView{};
}

} // namespace

::IOSkywalkPacket *fill_skywalk_packet(::IOSkywalkPacketBufferPool &pool, ByteView frame) noexcept {
    if (!frame.bytes || frame.count < kEthernetHeaderBytes || frame.count > kStationFrameMax) return nullptr;
    ::IOSkywalkPacket *packet = nullptr;
    if (kpi_SkywalkPool_allocatePacket(&pool, &packet, 0) || !packet) return nullptr;

    IOSkywalkPacketBuffer *buffer = nullptr;
    if (!kpi_SkywalkPacket_prepare(packet, nullptr, 0, 0) &&
        kpi_SkywalkPacket_getPacketBuffers(packet, &buffer, 1) == 1 && buffer &&
        frame.count <= kpi_SkywalkBuffer_getBufferSize(buffer)) {
        auto *bytes = buffer_address(buffer);
        if (bytes &&
            !kpi_SkywalkPacket_setDataOffsetAndLength(packet, 0, static_cast<unsigned>(frame.count))) {
            wifi_perf::fast_copy(bytes, frame.bytes, frame.count);
            return packet;
        }
    }
    kpi_SkywalkPool_deallocatePacket(&pool, packet);
    return nullptr;
}

bool deliver_skywalk_packets(::IOSkywalkPacketBufferPool &pool, ::IOSkywalkRxCompletionQueue &queue,
                             ::IOSkywalkPacket *const *packets, unsigned count) noexcept {
    if (!kpi_SkywalkRxQueue_enqueuePackets(&queue, packets, count, 0)) return true;
    for (unsigned index = 0; index < count; ++index)
        kpi_SkywalkPool_deallocatePacket(&pool, packets[index]);
    return false;
}

PacketTransmission transmit_skywalk_packet(::IOSkywalkTxCompletionQueue &queue, ::IOSkywalkPacket &packet,
                                           SendFrame send, void *context) noexcept {
    uint8_t frame[kStationFrameMax];
    const auto bytes = copy_tx_frame(packet, frame);
    const auto result = bytes.count && send ? send(context, bytes) : PacketTransmission::Dropped;
    if (result != PacketTransmission::Retry) {
        auto *completed = &packet;
        if (kpi_SkywalkTxQueue_enqueuePackets(&queue, &completed, 1, 0))
            kpi_SkywalkTxQueue_completePackets(&queue, &completed, 1);
    }
    return result;
}

unsigned copy_skywalk_tx_payload(const ::IOSkywalkPacket &packet, uint8_t *dst, unsigned capacity) noexcept {
    return copy_tx_into(packet, dst, capacity);
}

void complete_skywalk_tx_packets(::IOSkywalkTxCompletionQueue &queue, ::IOSkywalkPacket **packets,
                                 unsigned count) noexcept {
    if (!count) return;
    if (kpi_SkywalkTxQueue_enqueuePackets(&queue, packets, count, 0))
        kpi_SkywalkTxQueue_completePackets(&queue, packets, count);
}

} // namespace malum::wifi_native::native
