#pragma once
/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission.
 *
 * Shared chunked block I/O helper for synchronous bounce-buffered storage drivers.
 */

#include <stdint.h>

namespace ravyn::storage {

struct Chunk {
    uint64_t lba;
    uint64_t offset;
    uint32_t blocks;
    uint64_t bytes;
};

struct Progress {
    uint64_t bytes;
    bool complete;
};

// Controllers finish chunks synchronously while holding the per-device lock.
// Count a chunk only after both DMA and any copy finish. Deliver the completion
// to IOKit later, outside that lock.
template <class Transfer>
Progress issue(uint64_t first, uint64_t count, uint32_t sector, uint32_t maximum,
               Transfer transfer) noexcept {
    if (!sector || !maximum) return {0, false};
    uint64_t offset = 0;
    while (count) {
        const uint32_t n = count > maximum ? maximum : static_cast<uint32_t>(count);
        const uint64_t bytes = static_cast<uint64_t>(n) * sector;
        if (!transfer(Chunk{first, offset, n, bytes})) return {offset, false};
        offset += bytes;
        first += n;
        count -= n;
    }
    return {offset, true};
}

// Read and write share the same bounce buffer but reverse the copy order.
// The controller supplies the copy result policy and liveness checks.
template <class Copy, class Device>
bool buffered(Chunk chunk, bool write, Copy copy, Device device) noexcept {
    if (write && !copy(chunk.offset, chunk.bytes)) return false;
    if (!device(chunk.lba, chunk.blocks)) return false;
    return write || copy(chunk.offset, chunk.bytes);
}

} // namespace ravyn::storage
