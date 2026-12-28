/* Host driver for core/kext/nvram_store.cpp and nvram_vars.hpp, run by test_nvram_store.py on disk images.
 *
 *   open <image> <block size>                 what the store finds
 *   commit <image> <block size> <blob>        one commit, written back to the image; lists the blocks written
 *   powercut <image> <block size>             cuts the power at every point of several commits
 *   behind <image> <block size> <other image> opens <image>, swaps in <other image>, then commits
 *   vars <bank>                               the variables of a bank and which may be restored */

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <memory>
#include <random>
#include <string>
#include <vector>

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>

#include "nvram_store.hpp"
#include "nvram_vars.hpp"

namespace {

using Bytes = std::vector<uint8_t>;

#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                             \
            std::exit(1);                                                                                    \
        }                                                                                                    \
    } while (0)

Bytes read_file(const char *path) {
    std::ifstream f(path, std::ios::binary);
    CHECK(f.good());
    return Bytes(std::istreambuf_iterator<char>(f), {});
}

/* A private copy-on-write view of an image: writes never reach the file, and untouched parts cost nothing. */
struct Image {
    uint8_t *data = nullptr;
    size_t bytes = 0;
    explicit Image(const char *path) {
        const int fd = ::open(path, O_RDONLY);
        struct stat st {};
        CHECK(fd >= 0 && !::fstat(fd, &st));
        bytes = static_cast<size_t>(st.st_size);
        void *at = ::mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
        CHECK(at != MAP_FAILED);
        data = static_cast<uint8_t *>(at);
    }
};

struct Write {
    uint64_t lba;
    Bytes data, old;
};

/* A disk with a write cache: blocks written since the last flush are what a power cut can lose. */
struct FakeDisk {
    Image media;
    uint32_t block;
    std::vector<Write> log; /* every block written, in order */
    std::vector<size_t> flushes;
    bool fail_writes = false, fail_flush = false;

    /* Takes back every write in the log. */
    void rewind() {
        for (; !log.empty(); log.pop_back())
            std::memcpy(media.data + log.back().lba * block, log.back().old.data(), block);
    }

    nvram_store::Disk ops() {
        return {this,
                [](void *c, uint64_t lba, uint32_t n, void *out) noexcept {
                    auto &d = *static_cast<FakeDisk *>(c);
                    CHECK(n && (lba + n) * d.block <= d.media.bytes);
                    std::memcpy(out, d.media.data + lba * d.block, size_t{n} * d.block);
                    return true;
                },
                [](void *c, uint64_t lba, uint32_t n, const void *in) noexcept {
                    auto &d = *static_cast<FakeDisk *>(c);
                    CHECK(n && (lba + n) * d.block <= d.media.bytes);
                    if (d.fail_writes) return false;
                    const auto *p = static_cast<const uint8_t *>(in);
                    const uint8_t *was = d.media.data + lba * d.block;
                    for (uint32_t i = 0; i < n; ++i, p += d.block, was += d.block)
                        d.log.push_back({lba + i, Bytes(p, p + d.block), Bytes(was, was + d.block)});
                    std::memcpy(d.media.data + lba * d.block, in, size_t{n} * d.block);
                    return true;
                },
                [](void *c) noexcept {
                    auto &d = *static_cast<FakeDisk *>(c);
                    d.flushes.push_back(d.log.size());
                    return !d.fail_flush;
                },
                block,
                media.bytes / block};
    }
};

int report(const nvram_store::Store &s, const char *why) {
    if (why) {
        std::printf("none: %s\n", why);
        return 0;
    }
    std::printf(
        "ok sequence=%llu copy=%u bytes=%u crc=%08x extents=", static_cast<unsigned long long>(s.sequence),
        s.newest, s.blob_bytes, nvram_store::crc32(nvram_store::blob(s), s.blob_bytes));
    for (uint32_t i = 0; i < s.map.count; ++i)
        std::printf("%s%llu+%u", i ? "," : "", static_cast<unsigned long long>(s.map.extent[i].lba),
                    s.map.extent[i].blocks);
    std::printf(" partition=%u\n", s.partition);
    return 0;
}

Bytes make_blob(uint32_t n) {
    Bytes b(nvram_store::kMaxBlob);
    std::mt19937 rng(n);
    for (auto &x : b)
        x = static_cast<uint8_t>(rng());
    return b;
}

/* `media` after a power cut must open with the old or the new blob, whole, and take a further commit. */
bool survives(FakeDisk &d, const Bytes &before, const Bytes &after) {
    auto s = std::make_unique<nvram_store::Store>();
    CHECK(nvram_store::open(*s, d.ops()) == nullptr);
    CHECK(s->blob_bytes == nvram_store::kMaxBlob);
    const bool is_new = !std::memcmp(nvram_store::blob(*s), after.data(), after.size());
    CHECK(is_new || !std::memcmp(nvram_store::blob(*s), before.data(), before.size()));
    const Bytes later = make_blob(9999);
    CHECK(nvram_store::commit(*s, later.data(), nvram_store::kMaxBlob) == nullptr);
    CHECK(nvram_store::open(*s, d.ops()) == nullptr);
    CHECK(!std::memcmp(nvram_store::blob(*s), later.data(), later.size()));
    return is_new;
}

int powercut(FakeDisk &d) {
    auto s = std::make_unique<nvram_store::Store>();
    std::mt19937 rng(1);
    unsigned cuts = 0, kept_old = 0, kept_new = 0;
    CHECK(nvram_store::open(*s, d.ops()) == nullptr);
    Bytes before = make_blob(0);
    CHECK(nvram_store::commit(*s, before.data(), nvram_store::kMaxBlob) == nullptr);
    for (unsigned round = 1; round <= 4; ++round) {
        const Bytes after = make_blob(round);
        d.log.clear();
        d.flushes.clear();
        CHECK(nvram_store::commit(*s, after.data(), nvram_store::kMaxBlob) == nullptr);
        const auto log = d.log;
        CHECK(log.size() == nvram_store::kCopyBytes / d.block &&
              d.flushes == std::vector<size_t>{log.size()});
        auto cut = [&](auto landed, size_t torn) {
            d.rewind();
            for (size_t i = 0; i < log.size(); ++i) {
                Bytes data = log[i].data;
                if (i == torn)
                    for (auto &x : data)
                        x = static_cast<uint8_t>(rng());
                if (landed(i) || i == torn) CHECK(d.ops().write(&d, log[i].lba, 1u, data.data()));
            }
            ++cuts;
            ++(survives(d, before, after) ? kept_new : kept_old);
        };
        for (size_t n = 0; n <= log.size(); ++n) {
            cut([&](size_t i) { return i < n; }, log.size()); /* in order */
            cut([&](size_t i) { return i < n; }, n);          /* and the block being written is garbage */
        }
        for (unsigned k = 0; k < 40; ++k)
            cut([&](size_t) { return (rng() & 1u) != 0u; }, log.size()); /* any order */
        d.rewind();
        CHECK(nvram_store::open(*s, d.ops()) == nullptr);
        CHECK(nvram_store::commit(*s, after.data(), nvram_store::kMaxBlob) == nullptr);
        before = after;
    }
    CHECK(kept_old && kept_new >= 4u);

    /* A failed write or flush closes the store and leaves the last good copy. */
    for (bool FakeDisk::*fault : {&FakeDisk::fail_writes, &FakeDisk::fail_flush}) {
        CHECK(nvram_store::open(*s, d.ops()) == nullptr);
        const Bytes good(nvram_store::blob(*s), nvram_store::blob(*s) + s->blob_bytes), next = make_blob(77);
        const uint64_t sequence = s->sequence;
        d.*fault = true;
        CHECK(nvram_store::commit(*s, next.data(), nvram_store::kMaxBlob) != nullptr && !s->ready);
        d.*fault = false;
        d.log.clear();
        CHECK(nvram_store::commit(*s, next.data(), nvram_store::kMaxBlob) != nullptr && d.log.empty());
        CHECK(nvram_store::open(*s, d.ops()) == nullptr && s->sequence >= sequence);
        CHECK(!std::memcmp(nvram_store::blob(*s), good.data(), good.size()) || s->sequence == sequence + 1u);
    }
    std::printf("cuts=%u old=%u new=%u\n", cuts, kept_old, kept_new);
    return 0;
}

int vars(const Bytes &bank) {
    const bool whole = nvram_store::for_each_variable(
        bank.data(), static_cast<uint32_t>(bank.size()),
        [](bool system, const char *name, const uint8_t *value, uint32_t bytes) {
            uint8_t out[4096];
            const uint32_t n = nvram_store::decode_value(value, bytes, out, sizeof(out));
            std::printf("%s %s %s ", system ? "system" : "common", name,
                        nvram_store::restorable(name) ? "keep" : "drop");
            for (uint32_t i = 0; n != ~0u && i < n; ++i)
                std::printf("%02x", out[i]);
            std::printf(n == ~0u ? "malformed\n" : "\n");
        });
    std::printf("%s\n", whole ? "end" : "broken");
    return 0;
}

} // namespace

int main(int argc, char **argv) {
    const std::string mode = argc > 2 ? argv[1] : "";
    if (mode == "vars") return vars(read_file(argv[2]));
    CHECK(argc > 3);
    FakeDisk d{Image(argv[2]), static_cast<uint32_t>(std::atoi(argv[3])), {}, {}};
    if (mode == "powercut") return powercut(d);
    auto s = std::make_unique<nvram_store::Store>();
    std::memset(static_cast<void *>(s.get()), 0xA5, sizeof(*s)); /* the kext does not clear it either */
    const char *why = nvram_store::open(*s, d.ops());
    CHECK(d.log.empty() && d.flushes.empty() && s->ready == !why);
    if (mode == "open") return report(*s, why);
    CHECK(argc > 4 && !why);
    if (mode == "behind") {
        d.media = Image(argv[4]);
        const Bytes blob = make_blob(5);
        why = nvram_store::commit(*s, blob.data(), nvram_store::kMaxBlob);
        std::printf("%s writes=%zu\n", why ? why : "committed", d.log.size());
        return 0;
    }
    CHECK(mode == "commit");
    const Bytes blob = read_file(argv[4]);
    CHECK(nvram_store::commit(*s, blob.data(), static_cast<uint32_t>(blob.size())) == nullptr);
    std::fstream image(argv[2], std::ios::binary | std::ios::in | std::ios::out);
    for (const Write &w : d.log) {
        std::printf("%llu ", static_cast<unsigned long long>(w.lba));
        image.seekp(static_cast<std::streamoff>(w.lba * d.block));
        image.write(reinterpret_cast<const char *>(w.data.data()),
                    static_cast<std::streamsize>(w.data.size()));
    }
    std::printf("\n");
    return image.good() ? 0 : 1;
}
