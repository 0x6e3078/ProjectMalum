#include <assert.h>
#include <stdio.h>
#include "arguments.h"

static void records(void) {
    uint8_t bytes[1024] = {0};
    assert(malum_argument_offset(7, 1) == 519);
    assert(malum_argument_offset(7, SIZE_MAX) == SIZE_MAX);
    assert(malum_argument_offset(SIZE_MAX - 100, 1) == SIZE_MAX);
    assert(!malum_argument_slot(NULL, 1024, 0, 0));
    assert(!malum_argument_slot(bytes, sizeof bytes, SIZE_MAX, 0));
    assert(!malum_argument_slot(bytes, sizeof bytes, 0, SIZE_MAX));
    for (size_t base = 0; base < sizeof bytes; ++base) {
        size_t count = (sizeof bytes - base) / 8;
        assert(!malum_argument_slot(bytes, sizeof bytes, base, count));
        for (size_t i = 0; i < count; ++i) {
            uint8_t *field = malum_argument_slot(bytes, sizeof bytes, base, i);
            assert(field == bytes + base + i * 8);
            uint64_t value = 0x1122334455667788ULL + i, copy;
            malum_encode(field, value);
            memcpy(&copy, bytes + base + 8*i, 8);
            assert(copy == value);
        }
    }
}

static void tokens(void) {
    static MalumTextureTable table;
    static unsigned objects[65536];
    uint64_t previous = 0;
    for (uint32_t n = 2; n < 65536; ++n) {
        uint64_t token = malum_publish_texture(&table, &objects[n]);
        unsigned slot = n % 4096;
        unsigned gen = n / 4096;
        const uint64_t expected = 0x5241565900000000ULL + (gen ? gen : 1) * 4096 + (slot ? slot : 1);
        assert(token == expected && malum_find_texture(&table, token) == &objects[n]);
        assert(!malum_find_texture(&table, token ^ (1ULL << 42)));
        if (n >= 8192) assert(!malum_find_texture(&table, token - 4096));
        if (slot == 1) {
            // Sequence values ending in 0 and 1 address the same slot.
            assert(previous == token);
            malum_retire_texture(&table, previous, &objects[n-1]);
            assert(malum_find_texture(&table, token) == &objects[n]);
        }
        previous = token;
    }
    malum_retire_texture(&table, previous, &objects[65535]);
    assert(!malum_find_texture(&table, previous));
    table.issued = UINT32_MAX - 2;
    assert(malum_publish_texture(&table, objects) == 0x52415659ffffffffULL);
    assert(malum_publish_texture(&table, objects) == 0x5241565900001001ULL);
}

int main(void) {
    records();
    tokens();
    puts("PASS unaligned argument records, texture identifiers, slot reuse and retirement");
}
