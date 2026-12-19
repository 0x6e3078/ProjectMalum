#include "transfer.h"
#include <assert.h>
#include <stdio.h>

int main(void) {
    MalumLevel compressed = {192, 0, 64, 16, 17, 19, 1};
    MalumBox edge = {8, 16, 0, 9, 3, 1};
    MalumTransfer blocks;
    assert(!malum_block_range(1, 16, 17, 8));
    assert(!malum_block_range(8, 7, 17, 8));
    assert(!malum_block_range(8, 10, 17, 8));
    assert(malum_block_region(&compressed, &edge, 8));
    assert(malum_transfer_plan(compressed, edge, (MalumStrides){32, 0}, &blocks));
    assert(blocks.offset == 144 && blocks.rows == 1 && blocks.bytes == 32);

    // All nonempty boxes in a three-plane view starting partway into a BO.
    // Derive expectations per pixel, independently of the copy loop.
    const MalumLevel level = {199, 9, 16, 2, 7, 4, 3};
    uint8_t input[199], output[199], host[256];
    for (size_t i = 0; i < sizeof input; ++i) input[i] = i + 1;
    MalumTransfer p;
    unsigned cases = 0;
    for (size_t z = 0; z < 3; ++z)
    for (size_t y = 0; y < 4; ++y)
    for (size_t x = 0; x < 7; ++x)
    for (size_t d = 1; d <= 3 - z; ++d)
    for (size_t h = 1; h <= 4 - y; ++h)
    for (size_t w = 1; w <= 7 - x; ++w)
    for (size_t pad = 0; pad <= 2; pad += 2) {
        const MalumBox box = {x, y, z, w, h, d};
        const size_t row = w * 2 + pad, plane = row * h + pad;
        const MalumStrides stride = pad ? (MalumStrides){row, plane} : (MalumStrides){0};
        assert(malum_transfer_plan(level, box, stride, &p));
        memset(host, 0, sizeof host);
        malum_copy_rows(p, host, p.host, input + p.offset, p.texture);
        for (size_t i = 0; i < sizeof host; ++i) {
            const size_t a = i / plane, b = (i % plane) / row, c = i % plane % row;
            const size_t src = 9 + (z + a) * 64 + (y + b) * 16 + 2 * x + c;
            assert(host[i] == (a < d && b < h && c < 2 * w ? input[src] : 0));
        }
        memset(output, 0, sizeof output);
        malum_copy_rows(p, output + p.offset, p.texture, host, p.host);
        for (size_t i = 0; i < sizeof output; ++i) {
            const size_t a = (i - 9) / 64 - z, b = (i - 9) % 64 / 16 - y, c = (i - 9) % 16 - x * 2;
            assert(output[i] == (a < d && b < h && c < 2 * w ? input[i] : 0));
        }
        ++cases;
    }
    const MalumBox all = {0, 0, 0, 7, 4, 3};
    const MalumStrides packed = {0};
    MalumLevel l = level;
    --l.capacity;
    assert(!malum_transfer_plan(l, all, packed, &p));
    l = level;
    l.offset = SIZE_MAX - 100;
    assert(!malum_transfer_plan(l, all, packed, &p));
    l = level;
    l.pitch = SIZE_MAX;
    assert(!malum_transfer_plan(l, all, packed, &p));
    assert(!malum_transfer_plan(level, (MalumBox){0,0,1,7,4,SIZE_MAX}, packed, &p));
    assert(!malum_transfer_plan(level, all, (MalumStrides){SIZE_MAX,0}, &p));
    assert(!malum_transfer_plan(level, all, (MalumStrides){14,SIZE_MAX}, &p));
    assert(!malum_transfer_plan(level, all, (MalumStrides){14,55}, &p));
    assert(!malum_transfer_plan(level, all, (MalumStrides){13,0}, &p));
    l = level;
    l.pitch = 14;
    assert(malum_transfer_plan(l, all, packed, &p));
    malum_copy_rows(p, host, p.host, input + p.offset, p.texture);
    assert(!memcmp(host, input + 9, 168));
    printf("PASS %u texture boxes and stride, overflow and contiguous checks\n", cases);

    // TFU copies address the image a texture view starts at, not its
    // root's first byte: slice 1 of a 2D array, then mip 1 of a chain.
    MalumTfuCopy tfu;
    const MalumTfuImage root = {0x100000, 0, 1024}, slice = {0x100000, 1024 * 300, 1024},
                        mip = {0x200000, 0x4c000, 512};
    assert(malum_tfu_copy_plan(root, root, 256, 300, &tfu));
    assert(tfu.iia == 0x100000 && tfu.ioa == 0x100000 && tfu.iis == 256);
    assert(tfu.ios == (300u << 16 | 256u) && tfu.ioc == 256u << 16);
    assert(malum_tfu_copy_plan(slice, mip, 128, 150, &tfu));
    assert(tfu.iia == 0x100000 + 1024 * 300 && tfu.ioa == 0x200000 + 0x4c000);
    assert(tfu.iis == 256 && tfu.ioc == 128u << 16 && tfu.ios == (150u << 16 | 128u));
    // Unaligned starts, short or odd pitches, empty, oversized and
    // wrapping copies are left to the shader copy.
    assert(!malum_tfu_copy_plan((MalumTfuImage){0x100000, 4, 1024}, root, 16, 16, &tfu));
    assert(!malum_tfu_copy_plan(root, (MalumTfuImage){0x100000, 1024 * 300, 1022}, 16, 16, &tfu));
    assert(!malum_tfu_copy_plan(root, root, 257, 1, &tfu));
    assert(!malum_tfu_copy_plan(root, root, 0, 1, &tfu) && !malum_tfu_copy_plan(root, root, 1, 0, &tfu));
    assert(!malum_tfu_copy_plan((MalumTfuImage){0x100000, 0, 4 << 16}, root, 1, 1, &tfu));
    assert(!malum_tfu_copy_plan(root, root, 1, 0x10000, &tfu));
    const MalumTfuImage top = {0xfff00000u, 0xffc00, 1024};
    assert(!malum_tfu_copy_plan(top, root, 256, 2, &tfu));
    assert(!malum_tfu_copy_plan((MalumTfuImage){0, 0, 1024}, root, 1, 1, &tfu));
    assert(malum_tfu_copy_plan(top, root, 256, 1, &tfu) && tfu.iia == 0xfffffc00u);
    puts("PASS TFU copies of texture views start at the view");
}
