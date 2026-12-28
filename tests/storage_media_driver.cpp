/* Host test for core/kext/storage_media.hpp. */

#include <cstdint>
#include <cstdio>
#include <cstring>

#include "storage_media.hpp"

namespace {

int g_failures = 0;

#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                             \
            ++g_failures;                                                                                    \
        }                                                                                                    \
    } while (0)

struct FakeDisk {
    malum::storage::Media media{};
    int flush_calls = 0;
    malum::IOReturn flush_ret = malum::kIOReturnSuccess;
};

malum::storage::Media fake_describe(void *self) noexcept {
    return static_cast<FakeDisk *>(self)->media;
}

malum::IOReturn fake_flush(void *self) noexcept {
    auto *d = static_cast<FakeDisk *>(self);
    ++d->flush_calls;
    return d->flush_ret;
}

void test_storage_media() {
    using namespace malum;
    using Removable = storage::BlockService<fake_describe, fake_flush, kIOReturnSuccess>;
    using Fixed = storage::BlockService<fake_describe, fake_flush, kIOReturnUnsupported>;

    // every slot holds the method that belongs to it
    static uint64_t slots[4096];
    Removable::install(slots);
    const struct {
        uint32_t slot;
        uint64_t method;
    } expected[] = {
        {kpi::kSlotBlkGetVendorString, reinterpret_cast<uint64_t>(&Removable::text<&storage::Media::vendor>)},
        {kpi::kSlotBlkGetProductString,
         reinterpret_cast<uint64_t>(&Removable::text<&storage::Media::product>)},
        {kpi::kSlotBlkGetRevisionString,
         reinterpret_cast<uint64_t>(&Removable::text<&storage::Media::revision>)},
        {kpi::kSlotBlkGetAdditionalInfo,
         reinterpret_cast<uint64_t>(&Removable::text<&storage::Media::details>)},
        {kpi::kSlotBlkDoGetFormatCapacities, reinterpret_cast<uint64_t>(&Removable::capacities)},
        {kpi::kSlotBlkReportBlockSize, reinterpret_cast<uint64_t>(&Removable::block_size)},
        {kpi::kSlotBlkReportMaxValidBlock, reinterpret_cast<uint64_t>(&Removable::last_block)},
        {kpi::kSlotBlkReportMediaState, reinterpret_cast<uint64_t>(&Removable::state)},
        {kpi::kSlotBlkReportPollRequirements, reinterpret_cast<uint64_t>(&Removable::poll)},
        {kpi::kSlotBlkReportEjectability,
         reinterpret_cast<uint64_t>(&Removable::flag<&storage::Media::removable>)},
        {kpi::kSlotBlkReportRemovability,
         reinterpret_cast<uint64_t>(&Removable::flag<&storage::Media::removable>)},
        {kpi::kSlotBlkReportLockability, reinterpret_cast<uint64_t>(&Removable::disabled)},
        {kpi::kSlotBlkReportWriteProtection, reinterpret_cast<uint64_t>(&Removable::disabled)},
        {kpi::kSlotBlkGetWriteCacheState,
         reinterpret_cast<uint64_t>(&Removable::flag<&storage::Media::cache>)},
        {kpi::kSlotBlkSetWriteCacheState, reinterpret_cast<uint64_t>(&Removable::acknowledge)},
        {kpi::kSlotBlkDoEjectMedia, reinterpret_cast<uint64_t>(&Removable::eject)},
        {kpi::kSlotBlkDoFormatMedia, reinterpret_cast<uint64_t>(&Removable::format)},
        {kpi::kSlotBlkDoLockUnlockMedia, reinterpret_cast<uint64_t>(&Removable::acknowledge)},
        {kpi::kSlotBlkDoSynchronizeCache, reinterpret_cast<uint64_t>(&fake_flush)},
        {kpi::kSlotBlkDoSynchronize, reinterpret_cast<uint64_t>(&Removable::sync)},
    };
    for (const auto &e : expected)
        CHECK(slots[e.slot] == e.method);

    // Detached disk: name/policy/state still work, geometry & capacities fail cleanly
    FakeDisk d{};
    d.media = {"Acme", "Disk1", "1.0", "Details", 1024, 512, false, false, true, false};
    uint64_t sz = 0xdeadbeefULL;
    CHECK(Removable::capacities(&d, &sz, 1) == 0u);
    CHECK(sz == 0xdeadbeefULL);
    uint64_t out = 0xdeadbeefULL;
    CHECK(Removable::block_size(&d, &out) == kIOReturnBadArgument);
    CHECK(Removable::last_block(&d, &out) == kIOReturnBadArgument);
    CHECK(out == 0xdeadbeefULL);
    bool present = true, changed = true;
    CHECK(Removable::state(&d, &present, &changed) == kIOReturnSuccess);
    CHECK(!present && !changed);
    d.media.attached = true; // a reader with no card: attached, nothing present
    CHECK(Removable::state(&d, &present, &changed) == kIOReturnSuccess && !present);
    d.media.attached = false;
    CHECK(std::strcmp(Removable::text<&storage::Media::vendor>(&d), "Acme") == 0);
    CHECK(std::strcmp(Removable::text<&storage::Media::product>(&d), "Disk1") == 0);
    CHECK(std::strcmp(Removable::text<&storage::Media::revision>(&d), "1.0") == 0);
    CHECK(std::strcmp(Removable::text<&storage::Media::details>(&d), "Details") == 0);

    // Attached with 0 blocks: block_size succeeds, last_block fails, capacity is 0
    d.media.attached = true;
    d.media.present = true;
    d.media.blocks = 0;
    CHECK(Removable::capacities(&d, &sz, 1) == 1u && sz == 0u);
    CHECK(Removable::block_size(&d, &out) == kIOReturnSuccess && out == 512u);
    CHECK(Removable::last_block(&d, &out) == kIOReturnBadArgument);

    // Attached with 1 block (edge case: last block index is 0)
    d.media.blocks = 1;
    CHECK(Removable::last_block(&d, &out) == kIOReturnSuccess && out == 0u);
    CHECK(Removable::capacities(&d, &sz, 1) == 1u && sz == 512u);

    // Attached with 1024 x 4096
    d.media.blocks = 1024;
    d.media.sector = 4096;
    d.media.cache = true;
    CHECK(Removable::block_size(&d, &out) == kIOReturnSuccess && out == 4096u);
    CHECK(Removable::last_block(&d, &out) == kIOReturnSuccess && out == 1023u);
    CHECK(Removable::capacities(&d, &sz, 1) == 1u && sz == 4194304u);

    // Null / zero-count guards
    CHECK(Removable::capacities(&d, nullptr, 1) == 0u);
    CHECK(Removable::capacities(&d, &sz, 0) == 0u);
    CHECK(Removable::geometry(&d, nullptr, false) == kIOReturnBadArgument);
    CHECK(Removable::geometry(&d, nullptr, true) == kIOReturnBadArgument);
    CHECK(Removable::state(&d, nullptr, nullptr) == kIOReturnSuccess);
    CHECK(Removable::flag<&storage::Media::removable>(&d, nullptr) == kIOReturnSuccess);
    CHECK(Removable::poll(&d, nullptr, nullptr) == kIOReturnSuccess);

    // Flags, poll, format, acknowledge, eject policy, sync forwarding
    bool rem = false, cache = false, req = true, exp = true, dis = true;
    CHECK(Removable::flag<&storage::Media::removable>(&d, &rem) == kIOReturnSuccess && rem);
    CHECK(Removable::flag<&storage::Media::cache>(&d, &cache) == kIOReturnSuccess && cache);
    CHECK(Removable::poll(&d, &req, &exp) == kIOReturnSuccess && !req && !exp);
    CHECK(Removable::disabled(&d, &dis) == kIOReturnSuccess && !dis);
    CHECK(Removable::format(&d, 4096) == kIOReturnUnsupported);
    CHECK(Removable::acknowledge(&d, true) == kIOReturnSuccess);
    CHECK(Removable::eject(&d) == kIOReturnSuccess);
    CHECK(Fixed::eject(&d) == kIOReturnUnsupported);
    d.flush_ret = kIOReturnIOError;
    CHECK(Removable::sync(&d, 0, 16, 0) == kIOReturnIOError && d.flush_calls == 1);
}

} // namespace

int main() {
    test_storage_media();
    return g_failures ? 1 : 0;
}
