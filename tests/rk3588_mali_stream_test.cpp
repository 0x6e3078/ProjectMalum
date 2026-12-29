// SPDX-License-Identifier: MIT
#include "g610_selftest.hpp"
#include <cstdio>
#include <cstdlib>
using namespace malum::g610;
#define CHECK(x)                                                                                             \
    do {                                                                                                     \
        if (!(x)) {                                                                                          \
            std::fprintf(stderr, "line %d: %s\n", __LINE__, #x);                                             \
            std::abort();                                                                                    \
        }                                                                                                    \
    } while (0)

int main() {
    alignas(4096) uint32_t p[shared_bytes / 4]{};
    alignas(4096) uint8_t io[8192]{};
    alignas(4096) uint64_t ring[512]{};
    uint64_t fence[2]{};
    Space client{3, 0x800000, reinterpret_cast<uint8_t *>(ring), fence, false, 1};
    Channel q{};
    auto *c = p + 1024;
    CHECK(!q.layout(c, p, io));
    c[1] = shared_va + 0x3000;
    c[2] = shared_va + 0x7000;
    c[16] = 0x7085f;
    c[17] = shared_va + 0x3400;
    c[18] = shared_va + 0xff40;
    CHECK(!q.layout(c, p, io));
    c[18] = shared_va + 0x7200;
    CHECK(q.layout(c, p, io) && q.address_reg == 92);
    q.program(2, client, 0x50005, suspend_va, false, 0);
    CHECK(!(q.group[1] & (kCsgSyncUpdate | kCsgIdle)) && (q.group[1] & kCsgProgressTimerEvent));
    CHECK(q.group[20] == 3 && q.group[0] == 17 && q.group[2] == 1);
    CHECK(q.group[13] == 0xa0010404 && q.stream[1] == 0x300);
    CHECK(get64(q.stream + 4) == kGpuCs0RingVa && get64(q.stream + 12) == queue_va + 16384);
    CHECK(get64(q.stream + 14) == queue_va + 20480 && q.stream[6] == 4096);
    unsigned priorities = 0;
    for (unsigned level = 0; level < 2; ++level) {
        client.priority = level;
        for (unsigned slot = 0; slot < queue_count; ++slot) {
            q.program(slot, client, 15, suspend_va, level != 0, 0);
            unsigned priority = q.group[13] >> 28;
            CHECK(priority / 8 == level && !(priorities & (1u << priority)));
            priorities |= 1u << priority;
        }
    }
    alignas(4096) uint64_t pool[2048]{};
    Tables tables(pool, 0x802000, 4, 40);
    CHECK(test_maps(tables, 0x800000));
    CHECK(!test_maps(tables, 0x800000));
    q.emit(client, {test_words, sizeof(test_words) / 8, 0, 0});
    CHECK(q.end == 192 && ring[0] == cs_move48(0, kGpuSyncVa + 64));
    uint64_t data[18]{};
    CHECK(!test_values(data));
    data[8] = 0x358800000610ULL;
    data[16] = 0x12345678abcdef01ULL;
    CHECK(test_values(data));
    data[17] = 1;
    CHECK(!test_values(data));
    q.program(2, client, 0x50005, suspend_va, false, 0);
    JobPayload call{nullptr, 0, 0x21000, 64, 123};
    CHECK(!Channel::valid_job({nullptr, 0, 0, 8}) && !Channel::valid_job({nullptr, 0, 0x1001, 8}));
    CHECK(!Channel::valid_job({nullptr, 0, (1ULL << 47) - 8, 16}));
    CHECK(!Channel::valid_job({ring, 503, 0, 0}));
    CHECK(q.room(call));
    q.emit(client, call);
    CHECK(q.end == 128 && ring[0] == 0x025e00000000007bULL && ring[5] == 0x20005c5e00000000ULL);
    CHECK(q.poll(1, 0) == JobState::Running);
    q.output[0] = 128;
    CHECK(q.poll(0, 0) == JobState::Running);
    CHECK(q.poll(1, 0) == JobState::Done);
    CHECK(q.poll(1, 1) == JobState::Fault);
    q.response[0] = kCsgSyncUpdate | kCsgIdle;
    CHECK(q.poll(1, 0) == JobState::Done);
    q.response[0] = kCsgProgressTimerEvent;
    CHECK(q.poll(1, 0) == JobState::Fault);
    q.response[0] = 0;
    q.result[0] = kCsTilerOom;
    CHECK(q.poll(1, 0) == JobState::TilerOom);
    q.result[0] = kCsFault;
    CHECK(q.poll(1, 0) == JobState::Fault);
    q.result[0] = 0;
    q.response[0] = 2;
    q.program(0, client, 0x50005, suspend_va, true, 4032);
    CHECK((q.group[0] & 7) == 3 && q.room(call));
    q.emit(client, call);
    CHECK(q.end == 4160 && ring[504] == 0x025e00000000007bULL && ring[7] == cs_error_barrier());
    q.output[0] = 0;
    CHECK(!q.room(call));
    q.output[0] = q.end + 8;
    CHECK(!q.room(call));
}
