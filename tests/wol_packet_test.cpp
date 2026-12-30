// wol_packet.h against a plain search, and the note with every single bit wrong. Run by test_wol.py.
#include "wake_on_lan_pi5.hpp"
#include "wol_packet.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <vector>

#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                             \
            std::exit(1);                                                                                    \
        }                                                                                                    \
    } while (0)

namespace {

std::mt19937 rng(7);
unsigned rnd(unsigned n) {
    return rng() % n;
}

bool plain_search(const std::vector<uint8_t> &f, const uint8_t *mac) {
    std::vector<uint8_t> want(6, 0xff);
    for (int i = 0; i < 16; ++i)
        want.insert(want.end(), mac, mac + 6);
    return f.size() >= 14 && memmem(f.data() + 14, f.size() - 14, want.data(), want.size());
}

void note() {
    const uint8_t mac[6] = {0x02, 0x4d, 0x61, 0x6c, 0x75, 0x6d};
    uint8_t got[6];
    uint32_t words[WOL_NOTE_WORDS] = {};
    CHECK(!wol_note_read(words, got));
    wol_note_write(words, mac);
    CHECK(wol_note_read(words, got) && !std::memcmp(mac, got, 6));
    for (unsigned bit = 0; bit < 32 * WOL_NOTE_WORDS; ++bit) {
        words[bit / 32] ^= 1u << (bit % 32);
        CHECK(!wol_note_read(words, got));
        words[bit / 32] ^= 1u << (bit % 32);
    }
    wol_note_erase(words);
    CHECK(!wol_note_read(words, got));
    const uint8_t none[6] = {}, group[6] = {1, 0, 0x5e, 0, 0, 1};
    for (const uint8_t *m : {none, group}) {
        wol_note_write(words, m);
        CHECK(!wol_note_read(words, got));
    }
    CHECK(wol_crc(reinterpret_cast<const uint8_t *>("123456789"), 9) == 0xcbf43926u);
    // The panic counter has the three words at 0x20000000, and the notes never touch them.
    CHECK(WOL_NOTE_PA == 0x20000040u && WOL_NOTE_COPY_PA + sizeof words < 0x42f04000u);
}

void search() {
    unsigned found = 0;
    for (int round = 0; round < 300000; ++round) {
        uint8_t mac[6];
        const unsigned kind = rnd(4); // ordinary, and addresses that look like a piece of themselves
        for (int i = 0; i < 6; ++i)
            mac[i] = static_cast<uint8_t>(kind == 0   ? rnd(256)
                                          : kind == 1 ? 2
                                          : kind == 2 ? 2 + 2 * (i & 1)
                                                      : 2 + (i % 3));
        mac[0] &= 0xfe;
        if (!wol_mac_ok(mac)) mac[5] = 1;
        alignas(8) static uint8_t buffer[2048];
        const unsigned length = 60 + rnd(1459);
        std::vector<uint8_t> f(length);
        for (auto &b : f)
            b = static_cast<uint8_t>(rnd(3) ? mac[rnd(6)] : rnd(2) ? 0xff : rnd(256));
        const unsigned at = rnd(length);
        for (unsigned i = 0; i < 102 && at + i < length; ++i)
            f[at + i] = i < 6 ? 0xff : mac[(i - 6) % 6];
        if (rnd(2)) f[rnd(length)] ^= static_cast<uint8_t>(1 + rnd(255));
        std::memcpy(buffer, f.data(), length);
        const bool want = plain_search(f, mac);
        CHECK(static_cast<bool>(wol_find(buffer, length, mac)) == want);
        found += want;
    }
    std::printf("magic packets: %u of 300000 frames, as a plain search says\n", found);
    CHECK(found > 50000);
}

void option() {
    using malum::wol::wanted;
    CHECK(!wanted(nullptr, nullptr) && !wanted("", "") && !wanted("-v", "quiet"));
    CHECK(wanted("-v malum_wol=1", "quiet") && wanted("-v", "root=PARTUUID=1 malum_wol=1 quiet\n"));
    CHECK(!wanted("malum_wol=0", "") && !wanted("malum_wol=11", "") && !wanted("xmalum_wol=1", ""));
    CHECK(!wanted("malum_wol=1", "malum_wol=2") && wanted("malum_wol=2", "malum_wol=1"));
}

void energy_switch() {
    using malum::wol::switched_off;
    constexpr int kIOReturnInvalid = static_cast<int>(0xe0000001u); // powerd never set it
    CHECK(switched_off(0, 0) && !switched_off(0, 1) && !switched_off(kIOReturnInvalid, 0));
}

} // namespace

int main() {
    option();
    energy_switch();
    note();
    search();
}
