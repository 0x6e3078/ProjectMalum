#pragma once
/* Keeps one small blob (the NVRAM bank) in a preallocated file on a FAT16 or FAT32 partition.
 *
 * PI5NVRAM.BIN is exactly 64 KiB, made once by the installer or a script and filled with zeros. This code
 * finds the clusters it occupies and only ever writes inside them, never to a FAT, a directory entry or any
 * other file system structure.
 *
 * The file holds two 32 KiB copies. A copy starts with a header (magic, sequence, length, CRC-32) in its own
 * 4 KiB page, followed by the blob. A commit overwrites the older copy and flushes, so a power cut leaves the
 * newer one intact. An all-zero copy counts as empty.
 *
 * Before each write the file is looked up again on the disk and the copy about to be overwritten must still hold
 * what was last seen there. If not (file deleted, moved or replaced, clusters reused) the store closes itself
 * and writes nothing more until the next open(). That does not make commit() safe while the partition is
 * mounted: a file system can give the clusters to another file between the check and the write. The caller
 * must not commit then.
 *
 * No allocation, no locks, no kernel types: the caller supplies the disk and the memory and serializes calls. */

#include <stddef.h>
#include <stdint.h>

namespace nvram_store {

/* A whole disk. Transfers are synchronous, in blocks; flush empties the drive's write cache. */
struct Disk {
    void *context;
    bool (*read)(void *context, uint64_t lba, uint32_t count, void *buffer) noexcept;
    bool (*write)(void *context, uint64_t lba, uint32_t count, const void *buffer) noexcept;
    bool (*flush)(void *context) noexcept;
    uint32_t block_size; /* 512 or 4096 */
    uint64_t blocks;
};

inline constexpr uint32_t kPage = 4096u;
inline constexpr uint32_t kFileBytes = 64u * 1024u;
inline constexpr uint32_t kCopyStride = kFileBytes / 2u;
inline constexpr uint32_t kMaxBlob = 16u * 1024u;
inline constexpr uint32_t kCopyBytes =
    kPage + kMaxBlob; /* written at once; the rest of the stride is spare */
inline constexpr uint32_t kMaxExtents = 16u;

struct Extent {
    uint64_t lba;
    uint32_t blocks;
};

struct Map {
    uint32_t count;
    Extent extent[kMaxExtents];
};

struct Store {
    Disk disk;
    uint64_t volume_lba; /* the FAT volume the file was found on */
    uint64_t volume_blocks;
    uint32_t partition; /* its number, from 1 */
    uint64_t sequence;  /* of the newest good copy, 0 = both empty */
    uint64_t cached_lba;
    uint32_t newest;
    uint32_t seen_crc[2]; /* CRC-32 of each copy's raw bytes on the disk */
    uint32_t blob_bytes;  /* length of the blob open() found, 0 = none */
    bool ready;
    Map map;
    alignas(8) uint8_t block[kPage];
    alignas(8) uint8_t copy[kCopyBytes];
};

/* Finds the file on the first FAT volume that has it (GPT or MBR) and loads the newest good copy.
 * Reads only. Returns nullptr on success, otherwise why there is no store. */
const char *open(Store &store, const Disk &disk) noexcept;

/* The blob loaded by open(), valid until the next commit(). */
inline const uint8_t *blob(const Store &store) noexcept {
    return store.copy + kPage;
}

/* Writes `bytes` (1..kMaxBlob) over the older copy, flushes and reads it back. Returns nullptr on success.
 * Any failure closes the store: ready becomes false and the newest good copy stays on the disk. */
const char *commit(Store &store, const void *data, uint32_t bytes) noexcept;

uint32_t crc32(const uint8_t *data, size_t bytes) noexcept;

} // namespace nvram_store
