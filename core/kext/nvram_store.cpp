/* See nvram_store.hpp. FAT layout per Microsoft's FAT32 File System Specification 1.03, GPT per UEFI 2.10. */

#include "nvram_store.hpp"

namespace nvram_store {
namespace {

constexpr uint8_t kMagic[8] = {'P', 'I', '5', 'N', 'V', 'R', 'M', '1'};
constexpr uint8_t kFileName[11] = {'P', 'I', '5', 'N', 'V', 'R', 'A', 'M', 'B', 'I', 'N'};
constexpr uint32_t kCrcOffset = 20u;
constexpr uint32_t kMaxDirectoryBlocks = 4096u;
constexpr uint32_t kEnd = ~0u; /* end of a cluster chain */
constexpr uint32_t kBad = 0u;  /* never a data cluster */
constexpr uint64_t kNothingCached = ~0ull;

constexpr char kNoFile[] = "no PI5NVRAM.BIN on the startup disk";
constexpr char kNoTable[] = "no usable partition table";
constexpr char kBroken[] = "PI5NVRAM.BIN has a broken cluster chain";
constexpr char kUnreadable[] = "could not read PI5NVRAM.BIN";
constexpr char kChanged[] = "PI5NVRAM.BIN was moved or changed by something else";

uint32_t get(const uint8_t *p, uint32_t bytes) noexcept {
    uint32_t value = 0u;
    while (bytes--)
        value = value << 8 | p[bytes];
    return value;
}
uint64_t get64(const uint8_t *p) noexcept {
    return get(p, 4u) | static_cast<uint64_t>(get(p + 4, 4u)) << 32;
}
void put(uint8_t *p, uint64_t value, uint32_t bytes) noexcept {
    for (uint32_t i = 0; i < bytes; ++i)
        p[i] = static_cast<uint8_t>(value >> (8u * i));
}
bool same(const uint8_t *a, const uint8_t *b, uint32_t bytes) noexcept {
    for (uint32_t i = 0; i < bytes; ++i)
        if (a[i] != b[i]) return false;
    return true;
}

struct Volume {
    uint64_t lba;
    uint32_t fat_lba; /* volume relative, like the ones below */
    uint32_t root_lba;
    uint32_t root_blocks;  /* FAT16 only */
    uint32_t root_cluster; /* FAT32 only */
    uint32_t data_lba;
    uint32_t cluster_blocks;
    uint32_t clusters;
    bool fat32;
};

/* One block through the store's one-block cache; nullptr on a read error. */
const uint8_t *load(Store &s, uint64_t lba) noexcept {
    if (s.cached_lba != lba) {
        s.cached_lba = kNothingCached;
        if (lba >= s.disk.blocks || !s.disk.read(s.disk.context, lba, 1u, s.block)) return nullptr;
        s.cached_lba = lba;
    }
    return s.block;
}

bool parse_volume(Store &s, uint64_t lba, uint64_t blocks, Volume &v) noexcept {
    const uint8_t *b = load(s, lba);
    if (!b || get(b + 510, 2u) != 0xAA55u || get(b + 11, 2u) != s.disk.block_size) return false;
    const uint32_t per_cluster = b[13], reserved = get(b + 14, 2u), fats = b[16];
    const uint32_t root_entries = get(b + 17, 2u), total16 = get(b + 19, 2u), fat16 = get(b + 22, 2u);
    const uint32_t total = total16 ? total16 : get(b + 32, 4u);
    const uint64_t fat_blocks = fat16 ? fat16 : get(b + 36, 4u);
    if (!per_cluster || (per_cluster & (per_cluster - 1u)) || !reserved || !fats || !fat_blocks ||
        total > blocks)
        return false;
    const uint32_t root_blocks = (root_entries * 32u + s.disk.block_size - 1u) / s.disk.block_size;
    const uint64_t data = reserved + fats * fat_blocks + root_blocks;
    if (data >= total) return false;
    v.clusters = (total - static_cast<uint32_t>(data)) / per_cluster;
    v.fat32 = v.clusters >= 65525u;
    if (v.clusters < 4085u || v.fat32 != (root_entries == 0u) || v.fat32 != (fat16 == 0u)) return false;
    if (fat_blocks * s.disk.block_size / (v.fat32 ? 4u : 2u) < v.clusters + 2ull) return false;
    /* FAT32 flags: with bit 7 set only one FAT is kept up to date, and bits 0-3 say which. */
    const uint32_t flags = v.fat32 ? get(b + 40, 2u) : 0u, active = flags & 0x80u ? flags & 0xFu : 0u;
    if (active >= fats) return false;
    v.lba = lba;
    v.fat_lba = reserved + active * static_cast<uint32_t>(fat_blocks);
    v.root_lba = static_cast<uint32_t>(data) - root_blocks;
    v.root_blocks = root_blocks;
    v.root_cluster = get(b + 44, 4u);
    v.data_lba = static_cast<uint32_t>(data);
    v.cluster_blocks = per_cluster;
    return true;
}

bool is_data(const Volume &v, uint32_t cluster) noexcept {
    return cluster >= 2u && cluster - 2u < v.clusters;
}
uint64_t cluster_lba(const Volume &v, uint32_t cluster) noexcept {
    return v.lba + v.data_lba + static_cast<uint64_t>(cluster - 2u) * v.cluster_blocks;
}

/* The cluster after the data cluster `cluster`, or kEnd or kBad. */
uint32_t next(Store &s, const Volume &v, uint32_t cluster) noexcept {
    const uint32_t width = v.fat32 ? 4u : 2u, per_block = s.disk.block_size / width;
    const uint8_t *b = load(s, v.lba + v.fat_lba + cluster / per_block);
    if (!b) return kBad;
    uint32_t value = get(b + cluster % per_block * width, width);
    if (v.fat32) value &= 0x0FFFFFFFu;
    if (value >= (v.fat32 ? 0x0FFFFFF8u : 0xFFF8u)) return kEnd;
    return is_data(v, value) ? value : kBad;
}

/* First cluster and size of PI5NVRAM.BIN in the root directory. */
bool find_file(Store &s, const Volume &v, uint32_t &cluster, uint32_t &size) noexcept {
    uint32_t at = v.root_cluster;
    if (v.fat32 && !is_data(v, at)) return false;
    const uint32_t run = v.fat32 ? v.cluster_blocks : v.root_blocks;
    for (uint32_t i = 0; i < kMaxDirectoryBlocks; ++i) {
        if (i && i % run == 0u) {
            if (!v.fat32) return false;
            at = next(s, v, at);
            if (at == kEnd || at == kBad) return false;
        }
        const uint8_t *b = load(s, (v.fat32 ? cluster_lba(v, at) : v.lba + v.root_lba) + i % run);
        if (!b) return false;
        for (const uint8_t *e = b; e < b + s.disk.block_size; e += 32) {
            if (!e[0]) return false;
            if ((e[11] & 0x18u) || !same(e, kFileName, 11u)) continue; /* directory, label or long name */
            cluster = get(e + 20, 2u) << 16 | get(e + 26, 2u);
            size = get(e + 28, 4u);
            return true;
        }
    }
    return false;
}

/* Where the file is now, straight from the disk. `present` tells a bad file from none. */
const char *locate(Store &s, uint64_t lba, uint64_t blocks, Map &map, bool &present) noexcept {
    Volume v;
    uint32_t cluster = 0u, size = 0u;
    s.cached_lba = kNothingCached;
    present = parse_volume(s, lba, blocks, v) && find_file(s, v, cluster, size);
    if (!present) return kNoFile;
    if (size != kFileBytes) return "PI5NVRAM.BIN is not 64 KiB";
    if (!is_data(v, cluster)) return kBroken;
    map.count = 0u;
    for (uint32_t left = kFileBytes / s.disk.block_size;;) {
        const uint64_t at = cluster_lba(v, cluster);
        const uint32_t take = left < v.cluster_blocks ? left : v.cluster_blocks;
        Extent *last = map.count ? &map.extent[map.count - 1u] : nullptr;
        if (last && last->lba + last->blocks == at) {
            last->blocks += take;
        } else {
            if (map.count == kMaxExtents) return "PI5NVRAM.BIN is in too many pieces";
            map.extent[map.count].lba = at;
            map.extent[map.count++].blocks = take;
        }
        left -= take;
        cluster = next(s, v, cluster);
        if (cluster == kBad || (cluster == kEnd) != !left) return kBroken;
        if (!left) return nullptr;
    }
}

/* Reads or writes one whole copy, between s.copy and the file's extents. */
bool transfer(Store &s, uint32_t which, bool write) noexcept {
    uint32_t skip = which * (kCopyStride / s.disk.block_size), left = kCopyBytes / s.disk.block_size;
    uint8_t *data = s.copy;
    for (uint32_t i = 0; i < s.map.count && left; ++i) {
        const Extent &e = s.map.extent[i];
        if (skip >= e.blocks) {
            skip -= e.blocks;
            continue;
        }
        const uint32_t n = left < e.blocks - skip ? left : e.blocks - skip;
        if (!(write ? s.disk.write(s.disk.context, e.lba + skip, n, data)
                    : s.disk.read(s.disk.context, e.lba + skip, n, data)))
            return false;
        data += static_cast<size_t>(n) * s.disk.block_size;
        left -= n;
        skip = 0u;
    }
    return !left;
}

/* CRC-32 of s.copy with its CRC field taken as zero. */
uint32_t seal(Store &s) noexcept {
    const uint32_t stored = get(s.copy + kCrcOffset, 4u);
    put(s.copy + kCrcOffset, 0u, 4u);
    const uint32_t crc = crc32(s.copy, kCopyBytes);
    put(s.copy + kCrcOffset, stored, 4u);
    return crc;
}

const char *load_copies(Store &s) noexcept {
    bool usable = false;
    for (uint32_t i = 0; i < 2u; ++i) {
        if (!transfer(s, i, false)) return kUnreadable;
        s.seen_crc[i] = crc32(s.copy, kCopyBytes);
        uint32_t used = 0u;
        while (used < kCopyBytes && !s.copy[used])
            ++used;
        const uint64_t sequence = get64(s.copy + 8);
        const uint32_t bytes = get(s.copy + 16, 4u);
        if (used == kCopyBytes) {
            usable = true; /* empty */
        } else if (same(s.copy, kMagic, 8u) && sequence && bytes && bytes <= kMaxBlob &&
                   get(s.copy + kCrcOffset, 4u) == seal(s)) {
            usable = true;
            if (sequence > s.sequence) {
                s.sequence = sequence;
                s.newest = i;
                s.blob_bytes = bytes;
            }
        }
    }
    /* Neither ours nor empty: some other file with this name. */
    if (!usable) return "PI5NVRAM.BIN has no usable copy";
    if (!transfer(s, s.newest, false) || crc32(s.copy, kCopyBytes) != s.seen_crc[s.newest])
        return kUnreadable;
    return nullptr;
}

/* Returns true once the file was found, usable or not; `why` says which. */
bool try_volume(Store &s, uint64_t lba, uint64_t blocks, const char *&why) noexcept {
    bool present = false;
    if (!lba || lba >= s.disk.blocks || blocks > s.disk.blocks - lba) return false;
    const char *result = locate(s, lba, blocks, s.map, present);
    if (!present) return false;
    s.volume_lba = lba;
    s.volume_blocks = blocks;
    why = result ? result : load_copies(s);
    s.ready = !why;
    return true;
}

const char *check_unchanged(Store &s, uint32_t target) noexcept {
    Map now;
    bool present;
    if (const char *why = locate(s, s.volume_lba, s.volume_blocks, now, present)) return why;
    if (now.count != s.map.count) return kChanged;
    for (uint32_t i = 0; i < now.count; ++i)
        if (now.extent[i].lba != s.map.extent[i].lba || now.extent[i].blocks != s.map.extent[i].blocks)
            return kChanged;
    if (!transfer(s, target, false)) return kUnreadable;
    return crc32(s.copy, kCopyBytes) == s.seen_crc[target] ? nullptr : kChanged;
}

} // namespace

uint32_t crc32(const uint8_t *data, size_t bytes) noexcept {
    uint32_t crc = ~0u;
    for (size_t i = 0; i < bytes; ++i) {
        crc ^= data[i];
        for (uint32_t bit = 0; bit < 8u; ++bit)
            crc = crc >> 1 ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}

const char *open(Store &s, const Disk &disk) noexcept {
    s.disk = disk;
    s.ready = false;
    s.sequence = 0u;
    s.newest = 0u;
    s.blob_bytes = 0u;
    s.partition = 0u;
    s.cached_lba = kNothingCached;
    if (disk.block_size != 512u && disk.block_size != kPage) return "unsupported block size";
    const char *why = kNoFile;
    const uint8_t *b = load(s, 0u);
    if (!b || get(b + 510, 2u) != 0xAA55u) return kNoTable;
    bool gpt = false;
    for (uint32_t i = 0; i < 4u; ++i)
        gpt |= b[446u + i * 16u + 4u] == 0xEEu;
    if (!gpt) {
        for (uint32_t i = 0; i < 4u; ++i) {
            if (!(b = load(s, 0u))) return kNoTable;
            const uint8_t *e = b + 446u + i * 16u;
            if (try_volume(s, get(e + 8, 4u), get(e + 12, 4u), why)) {
                s.partition = i + 1u;
                break;
            }
        }
        return why;
    }
    b = load(s, 1u);
    if (!b || get64(b) != 0x5452415020494645ull) return kNoTable;
    const uint64_t table = get64(b + 72);
    const uint32_t count = get(b + 80, 4u), width = get(b + 84, 4u);
    if (table < 2u || table >= disk.blocks || width < 128u || width > 512u || (width & (width - 1u)))
        return kNoTable;
    for (uint32_t i = 0; i < count && i < 128u; ++i) {
        const uint32_t offset = i * width;
        if (!(b = load(s, table + offset / disk.block_size))) return kNoTable;
        const uint8_t *e = b + offset % disk.block_size;
        const uint64_t first = get64(e + 32), last = get64(e + 40);
        if (get64(e) && last >= first && last < disk.blocks && try_volume(s, first, last - first + 1u, why)) {
            s.partition = i + 1u;
            break;
        }
    }
    return why;
}

const char *commit(Store &s, const void *data, uint32_t bytes) noexcept {
    if (!s.ready) return "the store is closed";
    if (!data || !bytes || bytes > kMaxBlob) return "bad size";
    s.ready = false; /* until everything below has worked */
    const uint32_t target = s.sequence ? s.newest ^ 1u : 0u;
    if (const char *why = check_unchanged(s, target)) return why;

    const auto *from = static_cast<const uint8_t *>(data);
    for (uint32_t i = 0; i < kCopyBytes; ++i)
        s.copy[i] = i < 8u ? kMagic[i] : i >= kPage && i - kPage < bytes ? from[i - kPage] : uint8_t{0};
    put(s.copy + 8, s.sequence + 1u, 8u);
    put(s.copy + 16, bytes, 4u);
    put(s.copy + kCrcOffset, seal(s), 4u);
    const uint32_t crc = crc32(s.copy, kCopyBytes);
    if (!transfer(s, target, true) || !s.disk.flush(s.disk.context)) return "write failed";
    if (!transfer(s, target, false) || crc32(s.copy, kCopyBytes) != crc) return "the copy did not read back";
    s.seen_crc[target] = crc;
    s.newest = target;
    ++s.sequence;
    s.ready = true;
    return nullptr;
}

} // namespace nvram_store
