/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission. */
#include "wifi_native_skywalk.hpp"
#include "cyw43455_station.hpp"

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

namespace ravyn::wifi_native::native {
namespace {

constexpr unsigned kEthernetHeaderBytes = 14;
constexpr unsigned kTxFragments = 8;

uint8_t *buffer_address(const IOSkywalkPacketBuffer *buffer) noexcept {
    const auto *segment = kpi_SkywalkBuffer_getMemorySegment(buffer);
    if (!segment) return nullptr;
    auto *base = kpi_SkywalkMemorySegment_getVirtualAddress(segment);
    return base ? base + kpi_SkywalkBuffer_getMemorySegmentOffset(buffer) : nullptr;
}

void copy_bytes(uint8_t *target, const uint8_t *source, size_t count) noexcept {
    for (size_t index = 0; index < count; ++index)
        target[index] = source[index];
}

ByteView copy_tx_frame(const ::IOSkywalkPacket &packet, uint8_t (&frame)[kStationFrameMax]) noexcept {
    const unsigned count = kpi_SkywalkPacket_getPacketBufferCount(&packet);
    IOSkywalkPacketBuffer *buffers[kTxFragments];
    if (!count || count > kTxFragments ||
        kpi_SkywalkPacket_getPacketBuffers(&packet, buffers, count) != count)
        return {};

    unsigned copied = 0;
    for (unsigned index = 0; index < count; ++index) {
        const auto *buffer = buffers[index];
        if (!buffer) return {};
        const unsigned length = kpi_SkywalkBuffer_getDataLength(buffer);
        const unsigned offset = kpi_SkywalkBuffer_getDataOffset(buffer);
        const unsigned capacity = kpi_SkywalkBuffer_getBufferSize(buffer);
        if (offset > capacity || length > capacity - offset || length > sizeof(frame) - copied) return {};
        if (!length) continue;
        const auto *bytes = buffer_address(buffer);
        if (!bytes) return {};
        copy_bytes(frame + copied, bytes + offset, length);
        copied += length;
    }
    return copied >= kEthernetHeaderBytes ? ByteView{frame, copied} : ByteView{};
}

} // namespace

bool receive_skywalk_frame(::IOSkywalkPacketBufferPool &pool, ::IOSkywalkRxCompletionQueue &queue,
                           ByteView frame) noexcept {
    if (!frame.bytes || frame.count < kEthernetHeaderBytes || frame.count > kStationFrameMax) return false;
    ::IOSkywalkPacket *packet = nullptr;
    if (kpi_SkywalkPool_allocatePacket(&pool, &packet, 0) || !packet) return false;

    IOSkywalkPacketBuffer *buffer = nullptr;
    if (!kpi_SkywalkPacket_prepare(packet, nullptr, 0, 0) &&
        kpi_SkywalkPacket_getPacketBuffers(packet, &buffer, 1) == 1 && buffer &&
        frame.count <= kpi_SkywalkBuffer_getBufferSize(buffer)) {
        auto *bytes = buffer_address(buffer);
        if (bytes &&
            !kpi_SkywalkPacket_setDataOffsetAndLength(packet, 0, static_cast<unsigned>(frame.count))) {
            copy_bytes(bytes, frame.bytes, frame.count);
            if (!kpi_SkywalkRxQueue_enqueuePackets(&queue, &packet, 1, 0)) return true;
        }
    }
    kpi_SkywalkPool_deallocatePacket(&pool, packet);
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

} // namespace ravyn::wifi_native::native
