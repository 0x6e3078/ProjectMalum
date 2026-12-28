/* Host test for core/kext/hot_memory.hpp: every size up to 300 bytes at every pair of alignments, against
 * the byte loops (malum::plain). test_hot_memory.py builds it with -fsanitize=alignment, which reports any
 * unaligned word access: those fault on Device memory. */
#include "hot_memory.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>

namespace {

constexpr size_t kMargin = 32, kMost = 300, kRoom = kMost + 2 * kMargin;
alignas(16) uint8_t source[kRoom], want[kRoom], got[kRoom];

void expect_same(const char *what, size_t len, size_t to, size_t from) {
    if (std::memcmp(want, got, kRoom) == 0) return;
    std::fprintf(stderr, "%s: %zu bytes, alignment %zu from %zu differs\n", what, len, to, from);
    std::exit(1);
}

void start(uint8_t *buffer) {
    for (size_t i = 0; i < kRoom; ++i)
        buffer[i] = static_cast<uint8_t>(i * 73u + 5u);
}

} // namespace

int main() {
    for (size_t i = 0; i < kRoom; ++i)
        source[i] = static_cast<uint8_t>(i * 167u + 13u);
    for (size_t len = 0; len <= kMost; ++len) {
        for (size_t to = 0; to < 16; ++to) {
            for (auto *zero : {malum::mem_zero, malum::ram_zero}) {
                start(want);
                start(got);
                malum::plain::zero(want + to, len);
                zero(got + to, len);
                expect_same("zero", len, to, 0);
            }
            for (size_t from = 0; from < 16; ++from) {
                for (auto *copy : {malum::mem_copy, malum::ram_copy}) {
                    start(want);
                    start(got);
                    malum::plain::copy(want + to, source + from, len);
                    copy(got + to, source + from, len);
                    expect_same("copy", len, to, from);
                }
                /* down within one buffer: mem_copy only, memcpy does not promise it */
                if (from <= to) continue;
                start(want);
                start(got);
                malum::plain::copy(want + to, want + from, len);
                malum::mem_copy(got + to, got + from, len);
                expect_same("copy down", len, to, from);
            }
        }
    }
    std::puts("ALL PASSED");
    return 0;
}
