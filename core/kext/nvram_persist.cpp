/* See nvram_persist.hpp. */

#include "nvram_persist.hpp"
#include "apple_block_raw.hpp"
#include "platform_helpers.hpp"
#include "nvram_controller.hpp"
#include "nvram_store.hpp"
#include "nvram_vars.hpp"
#include "vma2_kpi.hpp"

namespace malum::nvram {
namespace {

/* macOS hands a changed variable to the controller only at a sync: at shutdown, or when a process asks for
 * one. This thread asks whenever something is unsaved, so a power cut loses a few seconds at most. */
constexpr uint32_t kPollMs = 5000u;
constexpr uint32_t kSlowPollMs = 60000u; /* after kFastWrites writes in one boot, to spare the card */
constexpr uint32_t kFastWrites = 64u;
constexpr uint64_t kMinGapUs = 1000000u; /* between writes when something syncs in a loop */
constexpr uint32_t kBankHeader = 32u;    /* checksum and generation, new in every sync */
constexpr uint32_t kMaxParents = 16u;
constexpr char kSystemPrefix[] = "40A0DDD2-77F8-4392-B4A3-1E7304206516:";
constexpr char kStoreKey[] = "MalumNVRAMStore";

struct Persist {
    nvram_store::Store *store; /* set last: save() writes from then on */
    apple_block::Disk disk;
    IORegistryEntry *options; /* IODTNVRAM */
    IOService *service;
    IOService *boot_partition; /* its IOMedia */
    char whole_name[17];       /* the disk's BSD name */
    char boot_name[24];        /* and its own */
    uint64_t last_write_us;
    uint32_t saved_crc;
    uint32_t writes;
    bool waiting; /* a change is not on the disk yet */
    bool told;
};
constinit Persist g{};

void release(const void *object) noexcept {
    if (object) kpi_OSObject_release(static_cast<const OSObject *>(object));
}

bool disk_read(void *disk, uint64_t lba, uint32_t count, void *buffer) noexcept {
    return apple_block::read(*static_cast<apple_block::Disk *>(disk), lba, count, buffer);
}
bool disk_write(void *disk, uint64_t lba, uint32_t count, const void *buffer) noexcept {
    return apple_block::write(*static_cast<apple_block::Disk *>(disk), lba, count, buffer);
}
bool disk_flush(void *disk) noexcept {
    return apple_block::sync_cache(*static_cast<apple_block::Disk *>(disk));
}

void name_disk(const IORegistryEntry *whole) noexcept {
    uint32_t n = 0u;
    OSObject *name = kpi_IORegistryEntry_copyProperty(whole, "BSD Name");
    if (name && kpi_OSMetaClassBase_metaCast(name, "OSString")) {
        const char *text = kpi_OSString_getCStringNoCopy(name);
        for (; text && text[n] && n + 1u < sizeof(g.whole_name); ++n)
            g.whole_name[n] = text[n];
    }
    g.whole_name[n] = '\0'; /* XNU can look for the root device again, on another disk */
    release(name);
}

/* Climbs from the root partition to the IOBlockStorageDriver; the IOMedia right above it is the whole disk. */
bool open_disk(const char *root_name) noexcept {
    OSDictionary *matching = kpi_IOBSDNameMatching(root_name, nullptr);
    auto *entry =
        reinterpret_cast<IORegistryEntry *>(matching ? kpi_IOService_copyMatchingService(matching) : nullptr);
    release(matching);
    bool found = false;
    for (uint32_t i = 0; entry && !found && i < kMaxParents; ++i) {
        IORegistryEntry *parent = kpi_IORegistryEntry_copyParentEntry(entry, kpi_gIOServicePlane);
        found = parent &&
                kpi_OSMetaClassBase_metaCast(reinterpret_cast<OSObject *>(parent), "IOBlockStorageDriver") &&
                apple_block::open(parent, entry, g.disk);
        if (found) name_disk(entry);
        release(entry);
        entry = parent;
    }
    release(entry);
    return found;
}

/* disk0 and 1 -> disk0s1. The name of the disk the store was opened on, not the root's: an APFS volume is on a disk
 * of its own, disk2s1 for one on disk0. */
void name_partition(uint32_t number) noexcept {
    uint32_t n = 0u;
    for (; g.whole_name[n] && n < 16u; ++n)
        g.boot_name[n] = g.whole_name[n];
    g.boot_name[n++] = 's';
    if (number >= 100u) g.boot_name[n++] = static_cast<char>('0' + number / 100u % 10u);
    if (number >= 10u) g.boot_name[n++] = static_cast<char>('0' + number / 10u % 10u);
    g.boot_name[n++] = static_cast<char>('0' + number % 10u);
    g.boot_name[n] = '\0';
}

/* Mounted, or open in some other program. Also when that cannot be told. */
bool boot_partition_in_use() noexcept {
    if (!g.boot_partition) {
        OSDictionary *matching = kpi_IOBSDNameMatching(g.boot_name, nullptr);
        g.boot_partition = matching ? kpi_IOService_copyMatchingService(matching) : nullptr;
        release(matching);
    }
    OSObject *open = g.boot_partition ? kpi_IORegistryEntry_copyProperty(g.boot_partition, "Open") : nullptr;
    const bool closed = open && open == *kpi_kOSBooleanFalse;
    release(open);
    return !closed;
}

bool offer(const char *key, OSObject *value) noexcept {
    const bool taken = value && kpi_IORegistryEntry_setPropObj(g.options, key, value);
    release(value);
    return taken;
}

/* IODTNVRAM knows each variable's type and refuses the others, so offer the value as each in turn. `value` is
 * NUL-terminated after `bytes`. */
bool set_variable(const char *key, const uint8_t *value, uint32_t bytes) noexcept {
    if (!bytes) return false;
    if (offer(key, reinterpret_cast<OSObject *>(kpi_OSData_withBytes(value, bytes)))) return true;
    const char *text = reinterpret_cast<const char *>(value);
    for (uint32_t i = 0; i < bytes; ++i)
        if (!text[i]) return false;
    if (offer(key, kpi_OSString_withCString(text))) return true;
    if (text[0] == 't' || text[0] == 'f') return offer(key, kpi_OSBoolean_withBoolean(text[0] == 't'));
    uint64_t number = 0u; /* stored as 0 or 0x... */
    for (uint32_t i = bytes > 2u ? 2u : 0u; i < bytes; ++i) {
        const char c = text[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
        number = number << 4 | static_cast<uint64_t>(c <= '9' ? c - '0' : c - 'a' + 10);
    }
    return offer(key, kpi_OSNumber_withNumber(number, 64u));
}

void restore(const uint8_t *bank, uint32_t bytes, uint8_t *scratch) noexcept {
    uint32_t restored = 0u, skipped = 0u;
    const bool whole = nvram_store::for_each_variable(
        bank, bytes, [&](bool system, const char *name, const uint8_t *value, uint32_t length) noexcept {
            char key[sizeof(kSystemPrefix) + nvram_store::kMaxName];
            uint32_t n = 0u;
            for (const char *p = kSystemPrefix; system && *p; ++p)
                key[n++] = *p;
            for (const char *p = name; (key[n] = *p); ++p)
                ++n;
            bool ok = false;
            const uint32_t decoded =
                nvram_store::decode_value(value, length, scratch, nvram_store::kMaxBlob - 1u);
            if (decoded != ~0u && nvram_store::restorable(name)) {
                scratch[decoded] = 0u;
                /* A value set since the kernel started is newer than the disk's. */
                OSObject *present = kpi_IORegistryEntry_copyProperty(g.options, key);
                ok = !present && set_variable(key, scratch, decoded);
                release(present);
            }
            ++(ok ? restored : skipped);
        });
    klog("[MALUM-NVRAM] restored %u variables, left out %u%s\n", restored, skipped,
         whole ? "" : "; the saved bank ends early");
}

/* IODTNVRAM's format handler keeps a flag for changes it has not synced yet. gen_vma2_kpi.py reads both
 * offsets out of the kernel's own code. A racy read only delays or repeats a sync that does nothing. */
bool unsaved_changes() noexcept {
    const uint8_t *handler = *reinterpret_cast<const uint8_t *const *>(
        reinterpret_cast<const uint8_t *>(g.options) + kpi::kNvramFormatOffset);
    return handler && __atomic_load_n(handler + kpi::kNvramDirtyOffset, __ATOMIC_RELAXED);
}

void save_thread(void *) noexcept {
    OSObject *yes = kpi_OSString_withCString("1");
    while (yes && __atomic_load_n(&g.store, __ATOMIC_ACQUIRE)) {
        kpi_IOSleep(__atomic_load_n(&g.writes, __ATOMIC_RELAXED) < kFastWrites ? kPollMs : kSlowPollMs);
        if (unsaved_changes())
            kpi_IORegistryEntry_setPropObj(g.options, "IONVRAM-FORCESYNCNOW-PROPERTY", yes);
        if (__atomic_load_n(&g.waiting, __ATOMIC_RELAXED)) save_again();
    }
    release(yes);
    kpi_IOExitThread();
}

const char *start(const char *root_name, nvram_store::Store *store, uint8_t *scratch) noexcept {
    g.options = kpi_IOBSDRegistryEntryForDeviceTree("/options");
    if (!g.options || !kpi_OSMetaClassBase_metaCast(reinterpret_cast<OSObject *>(g.options), "IODTNVRAM"))
        return "macOS has no NVRAM service";
    if (!open_disk(root_name)) return "the startup disk has no usable block driver";
    const nvram_store::Disk disk = {&g.disk,    disk_read,         disk_write,
                                    disk_flush, g.disk.block_size, g.disk.total_blocks};
    if (const char *why = nvram_store::open(*store, disk)) return why;
    name_partition(store->partition);
    klog("[MALUM-NVRAM] PI5NVRAM.BIN: copy %u, sequence %llu, %u extents, first LBA %llu\n", store->newest,
         store->sequence, store->map.count, store->map.extent[0].lba);
    if (store->blob_bytes > kBankHeader) {
        const uint8_t *bank = nvram_store::blob(*store);
        g.saved_crc = nvram_store::crc32(bank + kBankHeader, store->blob_bytes - kBankHeader);
        restore(bank, store->blob_bytes, scratch);
    }
    return nullptr;
}

} // namespace

void attach_store(const char *root_name, IOService *service) noexcept {
    if (g.service) return; /* XNU can look for the root device again */
    int on = 1;
    kpi_PE_parse_boot_argn("malum_nvram_store", &on, sizeof(on));
    const char *why = "turned off by malum_nvram_store=0";
    if (on) {
        auto *store = static_cast<nvram_store::Store *>(kpi_IOMallocData(sizeof(nvram_store::Store)));
        auto *scratch = static_cast<uint8_t *>(kpi_IOMallocData(nvram_store::kMaxBlob));
        why = store && scratch ? start(root_name, store, scratch) : "out of memory";
        if (scratch) kpi_IOFreeData(scratch, nvram_store::kMaxBlob);
        if (!why) {
            g.service = service;
            __atomic_store_n(&g.store, store, __ATOMIC_RELEASE);
            if (!kpi_IOCreateThread(save_thread, nullptr))
                klog("[MALUM-NVRAM] no save thread: changes are written at shutdown only\n");
        } else if (store) {
            kpi_IOFreeData(store, sizeof(nvram_store::Store));
        }
    }
    kpi_IORegistryEntry_setPropStr(service, kStoreKey, why ? why : "on");
    if (why) klog("[MALUM-NVRAM] variables last until the next restart: %s\n", why);
}

namespace {

void save(const uint8_t *bank, uint32_t bytes, bool last) noexcept {
    nvram_store::Store *store = __atomic_load_n(&g.store, __ATOMIC_ACQUIRE);
    if (!store || bytes <= kBankHeader) return;
    const uint32_t crc = nvram_store::crc32(bank + kBankHeader, bytes - kBankHeader);
    if (crc == g.saved_crc) {
        __atomic_store_n(&g.waiting, false, __ATOMIC_RELAXED);
        return;
    }
    const bool soon = !last && g.writes && now_usec() - g.last_write_us < kMinGapUs;
    const bool in_use = !soon && boot_partition_in_use();
    __atomic_store_n(&g.waiting, soon || in_use, __ATOMIC_RELAXED);
    if (in_use && (last || !g.told)) {
        g.told = true;
        klog("[MALUM-NVRAM] %s is in use: %s\n", g.boot_name,
             last ? "the last changes are lost" : "changes are saved once it is unmounted, or at shutdown");
    }
    if (soon || in_use) return;
    const char *why = nvram_store::commit(*store, bank, bytes);
    g.last_write_us = now_usec();
    if (why) {
        /* The last good copy is still on the disk. The memory stays allocated: the thread may be using it. */
        __atomic_store_n(&g.store, nullptr, __ATOMIC_RELEASE);
        kpi_IORegistryEntry_setPropStr(g.service, kStoreKey, why);
        klog("[MALUM-NVRAM] ERROR: saving stopped until the next restart: %s\n", why);
        return;
    }
    g.saved_crc = crc;
    __atomic_store_n(&g.writes, g.writes + 1u, __ATOMIC_RELAXED);
    klog("[MALUM-NVRAM] saved, copy %u, sequence %llu\n", store->newest, store->sequence);
}

} // namespace

void save(const uint8_t *bank, uint32_t bytes) noexcept {
    save(bank, bytes, false);
}

void finish_saving(const uint8_t *bank, uint32_t bytes) noexcept {
    if (g.waiting) save(bank, bytes, true);
    __atomic_store_n(&g.store, nullptr, __ATOMIC_RELEASE); /* the thread ends at its next look */
}

} // namespace malum::nvram
