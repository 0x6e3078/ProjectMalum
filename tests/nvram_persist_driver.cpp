// SPDX-License-Identifier: MIT
/* Host test: when the NVRAM store may write to the boot partition. It compiles the functions of
 * nvram_persist.cpp that decide it (cut out by test_nvram_persist.py) against a mock kernel and store. */

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

namespace {

int g_failures = 0;

#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                             \
            ++g_failures;                                                                                    \
        }                                                                                                    \
    } while (0)

struct OSObject {};
struct OSString : OSObject {
    const char *text;
};
struct OSDictionary {};
struct IOService {};
struct IORegistryEntry {};

OSObject g_true, g_false, *g_false_pointer = &g_false;
OSObject *const *const kpi_kOSBooleanFalse = &g_false_pointer;
OSObject *g_open = &g_false; /* the partition's "Open" property */
IOService g_media;
bool g_media_there = true;
std::string g_looked_for;
uint64_t g_now = 10'000'000u;

OSDictionary *kpi_IOBSDNameMatching(const char *name, OSDictionary *) {
    static OSDictionary d;
    g_looked_for = name;
    return &d;
}
IOService *kpi_IOService_copyMatchingService(OSDictionary *) {
    return g_media_there ? &g_media : nullptr;
}
OSString g_disk_name;
OSObject *kpi_OSMetaClassBase_metaCast(OSObject *object, const char *) {
    return object;
}
const char *kpi_OSString_getCStringNoCopy(OSObject *name) {
    return static_cast<OSString *>(name)->text;
}
OSObject *kpi_IORegistryEntry_copyProperty(const void *media, const char *key) {
    if (!std::strcmp(key, "BSD Name")) return g_disk_name.text ? &g_disk_name : nullptr;
    CHECK(media == &g_media && !std::strcmp(key, "Open"));
    return g_open;
}
void kpi_IORegistryEntry_setPropStr(void *, const char *, const char *) {}
void release(const void *) {}
uint64_t now_usec() {
    return g_now;
}
template <typename... A> void klog(const char *, A...) {}

namespace apple_block {
struct Disk {};
} // namespace apple_block

namespace nvram_store {
struct Store {
    unsigned newest;
    unsigned long long sequence;
};
int g_commits;
const char *g_error;
uint32_t crc32(const uint8_t *p, size_t n) {
    uint32_t sum = 1u;
    while (n--)
        sum = sum * 31u + *p++;
    return sum;
}
const char *commit(Store &, const void *, uint32_t) {
    CHECK(g_open == &g_false); /* never while the partition is in use */
    ++g_commits;
    return g_error;
}
} // namespace nvram_store

constexpr uint64_t kMinGapUs = 1000000u;
constexpr uint32_t kBankHeader = 32u;
constexpr char kStoreKey[] = "MalumNVRAMStore";

#include "nvram_persist.inc"

} // namespace

int main() {
    using nvram_store::g_commits;
    static nvram_store::Store store{};
    uint8_t bank[64]{};
    const auto change = [&] { ++bank[40]; };

    const auto named = [](const char *disk, uint32_t partition) {
        static const IORegistryEntry whole;
        g_disk_name.text = disk;
        name_disk(&whole);
        name_partition(partition);
        return std::string(g.boot_name);
    };
    CHECK(named("disk0", 1u) == "disk0s1");
    CHECK(named("disk12", 128u) == "disk12s128");
    CHECK(named(nullptr, 1u) == "s1"); /* no name: no such partition, so nothing is written */
    CHECK(named("disk3", 10u) == "disk3s10");

    save(bank, sizeof(bank)); /* no store */
    CHECK(g_commits == 0);
    g.store = &store;

    g_media_there = false; /* cannot tell: no write */
    change();
    save(bank, sizeof(bank));
    CHECK(g_commits == 0 && g.waiting && g_looked_for == "disk3s10");
    g_media_there = true;
    save(bank, sizeof(bank));
    CHECK(g_commits == 1 && !g.waiting);
    save(bank, sizeof(bank)); /* nothing new */
    CHECK(g_commits == 1 && !g.waiting);

    change(); /* too soon: later, without sleeping under the lock */
    save(bank, sizeof(bank));
    CHECK(g_commits == 1 && g.waiting);
    g_now += kMinGapUs;
    save(bank, sizeof(bank));
    CHECK(g_commits == 2 && !g.waiting);

    g_open = &g_true; /* mounted */
    g_now += 10u * kMinGapUs;
    change();
    save(bank, sizeof(bank));
    CHECK(g_commits == 2 && g.waiting);
    --bank[40]; /* changed back meanwhile */
    save(bank, sizeof(bank));
    CHECK(g_commits == 2 && !g.waiting);
    change();
    save(bank, sizeof(bank));
    g_open = &g_false;
    save(bank, sizeof(bank));
    CHECK(g_commits == 3 && !g.waiting);

    change(); /* shutdown inside the gap: written at once, and nothing after it */
    save(bank, sizeof(bank));
    CHECK(g_commits == 3 && g.waiting);
    finish_saving(bank, sizeof(bank));
    CHECK(g_commits == 4 && !g.store);
    change();
    save(bank, sizeof(bank));
    CHECK(g_commits == 4);

    g.store = &store; /* shutdown with the partition still in use */
    g_now += kMinGapUs;
    g_open = &g_true;
    save(bank, sizeof(bank));
    finish_saving(bank, sizeof(bank));
    CHECK(g_commits == 4 && !g.store);

    g.store = &store; /* an error closes the store */
    g_open = &g_false;
    nvram_store::g_error = "write failed";
    save(bank, sizeof(bank));
    CHECK(g_commits == 5 && !g.store);

    if (g_failures) return 1;
    std::puts("nvram persist: OK");
    return 0;
}
