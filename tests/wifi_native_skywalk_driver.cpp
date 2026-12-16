/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission. */
#include "wifi_native_skywalk.hpp"

#include <array>
#include <cassert>
#include <cstdio>

struct IOSkywalkMemorySegment {
    std::array<uint8_t, 2048> storage{};
};
struct IOSkywalkPacketBuffer {
    IOSkywalkMemorySegment *segment;
    size_t segment_offset;
    unsigned capacity;
    unsigned length;
    uint16_t data_offset;
};
struct IOSkywalkPacket {
    IOSkywalkPacketBuffer *buffers[2];
    unsigned count;
};
struct IOSkywalkNetworkPacket : IOSkywalkPacket {
    uint8_t header_length = 0;
};
struct IOSkywalkPacketBufferPool {
    IOSkywalkPacket *packet;
    unsigned allocated = 0;
    unsigned recycled = 0;
};
struct IOSkywalkRxCompletionQueue {
    IOSkywalkPacket *received = nullptr;
    int32_t error = 0;
};
struct IOSkywalkTxCompletionQueue {
    IOSkywalkPacket *completed = nullptr;
    unsigned count = 0;
};

extern "C" int32_t kpi_SkywalkPool_allocatePacket(IOSkywalkPacketBufferPool *pool, IOSkywalkPacket **packet,
                                                unsigned flags) {
    assert(!flags);
    if (!pool->packet) return 1;
    ++pool->allocated;
    *packet = pool->packet;
    return 0;
}

extern "C" void kpi_SkywalkPool_deallocatePacket(IOSkywalkPacketBufferPool *pool, IOSkywalkPacket *packet) {
    assert(packet == pool->packet);
    ++pool->recycled;
}

extern "C" int32_t kpi_SkywalkPacket_prepare(IOSkywalkPacket *, struct IOSkywalkPacketQueue *, uint64_t, unsigned) {
    return 0;
}

extern "C" unsigned kpi_SkywalkPacket_getPacketBuffers(const IOSkywalkPacket *packet,
                                                       IOSkywalkPacketBuffer **buffers, unsigned capacity) {
    const unsigned count = packet->count < capacity ? packet->count : capacity;
    for (unsigned index = 0; index < count; ++index) buffers[index] = packet->buffers[index];
    return count;
}

extern "C" unsigned kpi_SkywalkPacket_getPacketBufferCount(const IOSkywalkPacket *packet) {
    return packet->count;
}

extern "C" int32_t kpi_SkywalkPacket_setDataOffsetAndLength(IOSkywalkPacket *packet, uint16_t offset,
                                                           unsigned length) {
    packet->buffers[0]->data_offset = offset;
    packet->buffers[0]->length = length;
    return 0;
}

extern "C" int32_t kpi_SkywalkNetworkPacket_setLinkHeaderLength(IOSkywalkNetworkPacket *packet, uint8_t length) {
    packet->header_length = length;
    return 0;
}

extern "C" unsigned kpi_SkywalkBuffer_getDataLength(const IOSkywalkPacketBuffer *buffer) {
    return buffer->length;
}

extern "C" unsigned kpi_SkywalkBuffer_getBufferSize(const IOSkywalkPacketBuffer *buffer) {
    return buffer->capacity;
}

extern "C" uint16_t kpi_SkywalkBuffer_getDataOffset(const IOSkywalkPacketBuffer *buffer) {
    return buffer->data_offset;
}

extern "C" const IOSkywalkMemorySegment *kpi_SkywalkBuffer_getMemorySegment(const IOSkywalkPacketBuffer *buffer) {
    return buffer->segment;
}

extern "C" size_t kpi_SkywalkBuffer_getMemorySegmentOffset(const IOSkywalkPacketBuffer *buffer) {
    return buffer->segment_offset;
}

extern "C" uint8_t *kpi_SkywalkMemorySegment_getVirtualAddress(const IOSkywalkMemorySegment *segment) {
    return const_cast<uint8_t *>(segment->storage.data());
}

extern "C" int32_t kpi_SkywalkRxQueue_enqueuePackets(IOSkywalkRxCompletionQueue *queue,
                                                   IOSkywalkPacket *const *packets, unsigned count,
                                                   unsigned flags) {
    assert(count == 1 && !flags);
    if (!queue->error) queue->received = packets[0];
    return queue->error;
}

extern "C" int32_t kpi_SkywalkTxQueue_enqueuePackets(IOSkywalkTxCompletionQueue *queue,
                                                   IOSkywalkPacket *const *packets, unsigned count,
                                                   unsigned flags) {
    assert(count == 1 && !flags);
    queue->completed = packets[0];
    ++queue->count;
    return 0;
}

extern "C" void kpi_SkywalkTxQueue_completePackets(IOSkywalkTxCompletionQueue *queue,
                                                 IOSkywalkPacket **packets, unsigned count) {
    assert(count == 1);
    queue->completed = packets[0];
    ++queue->count;
}

namespace {

using namespace ravyn::wifi_native;
using namespace ravyn::wifi_native::native;

void test_receive() {
    IOSkywalkMemorySegment segment{};
    IOSkywalkPacketBuffer buffer{&segment, 32, 1600, 0, 1};
    IOSkywalkNetworkPacket packet{{{&buffer, nullptr}, 1}};
    IOSkywalkPacketBufferPool pool{&packet};
    IOSkywalkRxCompletionQueue queue{};
    std::array<uint8_t, 1514> frame{};
    frame.front() = 0x02;
    frame.back() = 0xff;
    assert(receive_skywalk_frame(pool, queue, {frame.data(), frame.size()}));
    assert(queue.received == &packet && pool.allocated == 1 && pool.recycled == 0);
    assert(buffer.length == frame.size() && !buffer.data_offset);
    assert(segment.storage[32] == 0x02 && segment.storage[32 + frame.size() - 1] == 0xff);

    queue.received = nullptr;
    queue.error = 5;
    assert(!receive_skywalk_frame(pool, queue, {frame.data(), frame.size()}));
    assert(!queue.received && pool.allocated == 2 && pool.recycled == 1);
    buffer.capacity = 20;
    assert(!receive_skywalk_frame(pool, queue, {frame.data(), frame.size()}));
    assert(pool.allocated == 3 && pool.recycled == 2);
    assert(!receive_skywalk_frame(pool, queue, {frame.data(), 13}));
    assert(pool.allocated == 3);
    pool.packet = nullptr;
    assert(!receive_skywalk_frame(pool, queue, {frame.data(), frame.size()}));
    assert(pool.recycled == 2);
}

struct SendState {
    PacketTransmission result = PacketTransmission::Retry;
    unsigned called = 0;
};

PacketTransmission send_frame(void *context, ByteView frame) noexcept {
    auto &state = *static_cast<SendState *>(context);
    assert(frame.count == 18);
    for (size_t byte = 0; byte < frame.count; ++byte) assert(frame.bytes[byte] == byte);
    ++state.called;
    return state.result;
}

void test_transmit() {
    IOSkywalkMemorySegment segment{};
    IOSkywalkPacketBuffer header{&segment, 16, 64, 10, 4};
    IOSkywalkPacketBuffer payload{&segment, 512, 64, 8, 6};
    for (unsigned byte = 0; byte < 10; ++byte) segment.storage[20 + byte] = byte;
    for (unsigned byte = 0; byte < 8; ++byte) segment.storage[518 + byte] = 10 + byte;
    IOSkywalkPacket packet{{&header, &payload}, 2};
    IOSkywalkTxCompletionQueue queue{};
    SendState state{};
    assert(transmit_skywalk_packet(queue, packet, send_frame, &state) == PacketTransmission::Retry);
    assert(!queue.count && state.called == 1);

    state.result = PacketTransmission::Sent;
    assert(transmit_skywalk_packet(queue, packet, send_frame, &state) == PacketTransmission::Sent);
    assert(queue.completed == &packet && queue.count == 1 && state.called == 2);

    // A bad offset or length consumes the Skywalk packet without sending it.
    payload.data_offset = 60;
    assert(transmit_skywalk_packet(queue, packet, send_frame, &state) == PacketTransmission::Dropped);
    assert(queue.count == 2 && state.called == 2);
}

} // namespace

int main() {
    test_receive();
    test_transmit();
    std::puts("PASS: Skywalk RX transfer and cleanup, TX fragment offsets and backpressure");
}
