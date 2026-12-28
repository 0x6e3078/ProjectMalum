/* Clean-room USB Mass Storage (Bulk-Only Transport / SCSI-10 & SCSI-16) Block Storage
 * Driver (`MalumUSBStorage`) publishing attached USB flash drives and SSDs as native
 * macOS `IOBlockStorageDevice` instances on Raspberry Pi 5 RP1 xHCI.
 *
 * Hot-unplug Attachment state machine, BOT 1.0 framing/retry/reset recovery, GPT probing,
 * and deferred root publication ported from Pectin (github.com/Cosmo/pectin, 60541f9)
 * by Cosmo; used with permission.
 */

#include "usb_storage_rp1.hpp"
#include "block_io.hpp"
#include "boot_device.hpp"
#include "malum_platform.hpp"
#include "partition_map.hpp"
#include "storage_media.hpp"
#include "storage_props.hpp"
#include "usb_bulk_storage.hpp"
#include "vma2_kpi.hpp"

namespace malum::usb_stor {

namespace {

inline constexpr uint32_t kMaxUsbDisks = 4u;
inline constexpr uint32_t kBlkInstanceSize = 0x400u;
inline constexpr uint32_t kDiskCtxOffset = 0x380u;
inline constexpr uint32_t kMaxBotBufBytes = 262144u;  /* 256 KiB max SuperSpeed BOT transfer */
inline constexpr uint32_t kHsBotChunkBytes = 122880u; /* 120 KiB (240 sectors): USB 2.0 safe cap */

// All the information a block service can report without entering the I/O path.
// Each published object keeps its own immutable copy through termination.
struct Geometry {
    uint32_t attach_gen;
    uint32_t block_size;
    uint32_t max_chunk_bytes;
    uint64_t total_blocks;
    char vendor[9];
    char product[17];
    char revision[5];
    bool builtin;
};

struct Medium : Geometry {
    BulkDeviceConfig cfg;
    uint32_t next_tag;
    uint32_t fail_count;
    uint32_t retry_ok_logs;
    bool use_rw16;
};

// Waiters can outlive a disk. Only the Medium subobject changes on reuse.
struct UsbDiskCtx : Medium {
    Attachment attachment;
    IOLock *lock;
    uint8_t *bounce;
    void *blk_obj;
};

UsbDiskCtx g_disks[kMaxUsbDisks]{};
uint32_t g_attach_gen = 0u;
bool g_root_resolved = false;
bool g_defer_thread_started = false;
CustomMetaClass g_blk_meta{};
uint64_t *g_blk_vptr = nullptr;
bool g_meta_ready = false;

struct PublishedDisk {
    UsbDiskCtx *slot;
    Geometry media;
};
static_assert(kDiskCtxOffset % alignof(PublishedDisk) == 0);
static_assert(kDiskCtxOffset + sizeof(PublishedDisk) <= kBlkInstanceSize);

PublishedDisk &publication(void *self) noexcept {
    return *reinterpret_cast<PublishedDisk *>(static_cast<uint8_t *>(self) + kDiskCtxOffset);
}

UsbDiskCtx *disk_from_self(void *self) noexcept {
    const auto &view = publication(self);
    return view.slot && view.slot->attachment.available(view.media.attach_gen) ? view.slot : nullptr;
}

inline void copy_scsi_str(char *dst, const uint8_t *src, size_t len) noexcept {
    size_t end = len;
    while (end > 0u && (src[end - 1u] == ' ' || src[end - 1u] == '\0'))
        --end;
    for (size_t i = 0; i < end; ++i) {
        const uint8_t ch = src[i];
        dst[i] = (ch >= 0x20u && ch <= 0x7Eu) ? static_cast<char>(ch) : ' ';
    }
    dst[end] = 0;
}

inline uint32_t read_be32(const uint8_t *p) noexcept {
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}

inline uint64_t read_be64(const uint8_t *p) noexcept {
    return (static_cast<uint64_t>(read_be32(p)) << 32) | read_be32(p + 4u);
}

bot::Result command_locked(UsbDiskCtx &disk, const bot::Command &command, bool input, void *buffer = nullptr,
                           uint32_t size = 0) noexcept {
    return bot::Transport(disk.cfg).execute(++disk.next_tag, command, input, buffer, size);
}

void log_block_failure_locked(UsbDiskCtx &d, const bot::Result &report, bool is_write, uint64_t lba,
                              uint32_t blks, uint32_t attempt) noexcept {
    ++d.fail_count;
    if (d.fail_count > 48u && (d.fail_count & 0xFFu) != 0u) return;
    uint8_t sense[18]{};
    bool sense_ok = false;
    if (report.failure == bot::Failure::device || report.failure == bot::Failure::short_data ||
        report.failure == bot::Failure::residue) {
        sense_ok = command_locked(d, bot::sense, true, sense, sizeof(sense)).ok();
    }
    klog("[MALUM-USB] BLKFAIL #%u %s lba=%llu blks=%u try=%u phase=%u csw=%u residue=%u got=%u "
         "cswlen=%u cswsig=0x%08x cswtag=0x%x exptag=0x%x sense=%u key=0x%x asc=0x%02x ascq=0x%02x\n",
         d.fail_count, is_write ? "WRITE" : "READ", lba, blks, attempt, static_cast<uint32_t>(report.failure),
         static_cast<uint32_t>(report.status), report.residue, report.transferred, report.status_size,
         report.signature, report.tag, report.expected_tag, sense_ok ? 1u : 0u,
         static_cast<uint32_t>(sense[2] & 0x0Fu), static_cast<uint32_t>(sense[12]),
         static_cast<uint32_t>(sense[13]));
}

/* A READ/WRITE of fixed LBAs with unchanged data (d.bounce) is idempotent, so a failed command
 * may be reissued. After a transport-level failure the device and host can disagree about the
 * BOT phase, so Reset Recovery runs before the next command. A valid CSW reporting CHECK CONDITION
 * (phase 6) leaves the transport in sync and needs none. Bounded: at most kBlockIoAttempts
 * commands, and no further attempts once the class reset itself fails (device gone). */
inline constexpr uint32_t kBlockIoAttempts = 4u;
inline constexpr uint32_t kResetSettleUs = 20000u;

static_assert(kMaxBotBufBytes / 512 <= UINT16_MAX);

bool rw_chunk_locked(UsbDiskCtx &d, bool is_write, uint64_t lba, uint32_t blks) noexcept {
    const auto command = bot::blocks(is_write, d.use_rw16, lba, blks);
    for (uint32_t attempt = 0u; attempt < kBlockIoAttempts; ++attempt) {
        const auto result = command_locked(d, command, !is_write, d.bounce, blks * d.block_size);
        if (result.ok()) {
            if (attempt != 0u && d.retry_ok_logs < 48u) {
                ++d.retry_ok_logs;
                klog("[MALUM-USB] BLKRETRY ok %s lba=%llu blks=%u try=%u\n", is_write ? "WRITE" : "READ", lba,
                     blks, attempt);
            }
            return true;
        }
        const bool transport_failure = result.failure != bot::Failure::device;
        log_block_failure_locked(d, result, is_write, lba, blks, attempt);
        if (transport_failure && d.cfg.reset_recovery) {
            const bool reset_ok = d.cfg.reset_recovery(d.cfg);
            udelay(kResetSettleUs);
            if (!reset_ok) return false;
        }
    }
    return false;
}

/* Have the disk write its cache to the medium. The answer matters: the file system takes success to mean that
 * its journal is safe. A disk that does not know the command has no cache to write. */
bool flush_locked(UsbDiskCtx &d) noexcept {
    for (uint32_t attempt = 0u; attempt < kBlockIoAttempts; ++attempt) {
        const auto result = command_locked(d, bot::flush, false);
        if (result.ok()) return true;
        bot::Sense why{};
        bool in_sync = result.failure == bot::Failure::device && result.status == 1u;
        if (in_sync) {
            uint8_t bytes[18]{};
            const auto reply = command_locked(d, bot::sense, true, bytes, sizeof(bytes));
            in_sync = reply.ok();
            if (in_sync) why = bot::Sense::current(bytes, reply.transferred);
            constexpr uint8_t kRecovered = 1u, kIllegalRequest = 5u;
            if (why.key == kIllegalRequest || why.key == kRecovered) return true;
        }
        ++d.fail_count;
        if (d.fail_count <= 48u || (d.fail_count & 0xFFu) == 0u)
            klog("[MALUM-USB] FLUSH failed try=%u phase=%u csw=%u key=0x%x asc=0x%02x ascq=0x%02x\n", attempt,
                 static_cast<uint32_t>(result.failure), static_cast<uint32_t>(result.status),
                 static_cast<uint32_t>(why.key), static_cast<uint32_t>(why.asc),
                 static_cast<uint32_t>(why.ascq));
        if (!in_sync && d.cfg.reset_recovery) {
            const bool reset_ok = d.cfg.reset_recovery(d.cfg);
            udelay(kResetSettleUs);
            if (!reset_ok) return false;
        }
    }
    return false;
}

bool identify_locked(UsbDiskCtx &d) noexcept {
    uint8_t inq[36]{};
    if (!command_locked(d, bot::inquiry, true, inq, sizeof(inq)).ok()) return false;
    copy_scsi_str(d.vendor, inq + 8u, 8u);
    copy_scsi_str(d.product, inq + 16u, 16u);
    copy_scsi_str(d.revision, inq + 32u, 4u);
    return true;
}

// Only valid once TEST UNIT READY has succeeded (bot::Readiness).
bool read_capacity_locked(UsbDiskCtx &d) noexcept {
    uint8_t cap[8]{};
    if (!command_locked(d, bot::capacity, true, cap, sizeof(cap)).ok()) return false;
    const uint32_t last_lba32 = read_be32(cap + 0u);
    uint32_t blk_sz = read_be32(cap + 4u);
    uint64_t total_blks = static_cast<uint64_t>(last_lba32) + 1ULL;

    if (last_lba32 == 0xFFFFFFFFu) {
        /* >2 TiB drive: query READ_CAPACITY_16 */
        uint8_t cap16[32]{};
        if (!command_locked(d, bot::capacity16, true, cap16, sizeof(cap16)).ok()) return false;
        total_blks = read_be64(cap16 + 0u) + 1ULL;
        blk_sz = read_be32(cap16 + 8u);
        d.use_rw16 = true;
    }

    if (blk_sz < 512u || blk_sz > 4096u || (blk_sz & (blk_sz - 1u)) != 0u || total_blks == 0ULL) return false;
    d.block_size = blk_sz;
    d.total_blocks = total_blks;
    return true;
}

// Caller holds the disk lock through each read and the inspection of its result.
storage::gpt::Partitions partitions_locked(UsbDiskCtx &disk) noexcept {
    if (!disk.bounce || !disk.block_size) return {};
    const auto batch = disk.max_chunk_bytes / disk.block_size;
    return storage::gpt::probe(
        disk.total_blocks, disk.block_size, batch,
        [&](uint64_t lba, uint32_t blocks) -> const uint8_t * {
            return rw_chunk_locked(disk, false, lba, blocks) ? disk.bounce : nullptr;
        },
        bootdev::entry_is_recorded_root);
}

/* IOBlockStorageDevice virtual methods */
const OSMetaClass *usb_blk_getMetaClass(const void *) noexcept {
    return g_blk_meta.as_meta();
}
OSObject *usb_blk_alloc(const OSMetaClass *) noexcept {
    return nullptr;
}
void usb_blk_dtor_noop(void *) noexcept {}

storage::Media describe_usb(void *self) noexcept {
    const auto *disk = disk_from_self(self) ? &publication(self).media : nullptr;
    return {
        disk && disk->vendor[0] ? disk->vendor : "USB",
        disk && disk->product[0] ? disk->product : "RP1 USB Storage",
        disk && disk->revision[0] ? disk->revision : "1.0",
        "RP1 USB 3.0 Mass Storage",
        disk ? disk->total_blocks : 0,
        disk ? disk->block_size : 0,
        disk != nullptr,
        disk != nullptr,
        !disk || !disk->builtin,
        false,
    };
}

IOReturn usb_blk_doSynchronizeCache(void *self) noexcept {
    UsbDiskCtx *d = disk_from_self(self);
    if (!d) return kIOReturnNotReady;
    platform::ScopedIoLock guard(d->lock);
    if (disk_from_self(self) != d) return kIOReturnNotReady;
    return flush_locked(*d) ? kIOReturnSuccess : kIOReturnIOError;
}

IOReturn usb_blk_doAsyncReadWrite(void *self, IOMemoryDescriptor *buffer, uint64_t block, uint64_t nblks,
                                  IOStorageAttributes *, IOStorageCompletion *completion) noexcept {
    UsbDiskCtx *d = disk_from_self(self);
    const auto &media = publication(self).media;
    if (!d || !buffer || media.block_size == 0u) return kIOReturnBadArgument;
    if (block >= media.total_blocks || nblks > (media.total_blocks - block)) return kIOReturnBadArgument;

    const bool is_write = (kpi_IOMemoryDescriptor_getDirection(buffer) == kIODirectionOut);
    if (!d->bounce) return kIOReturnNoMemory;
    const uint32_t chunk_cap = media.max_chunk_bytes;
    const uint32_t max_chunk_blks = chunk_cap / media.block_size;
    if (max_chunk_blks == 0u) return kIOReturnBadArgument;
    storage::Progress result{};
    {
        platform::ScopedIoLock guard(d->lock);
        auto copy = [&](uint64_t offset, uint64_t bytes) noexcept {
            if (is_write)
                kpi_IOMemoryDescriptor_readBytes(buffer, offset, d->bounce, bytes);
            else
                kpi_IOMemoryDescriptor_writeBytes(buffer, offset, d->bounce, bytes);
            return true;
        };
        auto disk = [&](uint64_t start, uint32_t blocks) noexcept {
            return rw_chunk_locked(*d, is_write, start, blocks);
        };
        result = storage::issue(block, nblks, media.block_size, max_chunk_blks,
                                [&](storage::Chunk chunk) noexcept {
                                    // A detach while waiting for the lock may have recycled this slot.
                                    if (disk_from_self(self) != d) return false;
                                    return storage::buffered(chunk, is_write, copy, disk);
                                });
    }
    complete_storage(completion, result.complete ? kIOReturnSuccess : kIOReturnIOError, result.bytes);
    return kIOReturnSuccess;
}

bool ensure_meta() noexcept {
    if (g_meta_ready) return true;
    void *mod = kpi_OSMetaClass_preModLoad("com.apple.driver.FairPlayIOKit");
    const bool ok = g_blk_meta.init("MalumUSBStorage", &kpi_gMetaClass_IOBlockStorageDevice, kBlkInstanceSize,
                                    usb_blk_alloc);
    if (mod) kpi_OSMetaClass_postModLoad(mod);
    if (!ok) return false;
    g_blk_vptr = clone_vtable(kpi_vtable_IOBlockStorageDevice, kpi::kVtableSlotsIOBlockStorageDevice);
    if (!g_blk_vptr) return false;
    set_vslot(g_blk_vptr, kpi::kSlotDtorD1, usb_blk_dtor_noop);
    set_vslot(g_blk_vptr, kpi::kSlotDtorD0, usb_blk_dtor_noop);
    set_vslot(g_blk_vptr, kpi::kSlotGetMetaClass, usb_blk_getMetaClass);
    storage::BlockService<describe_usb, usb_blk_doSynchronizeCache, kIOReturnSuccess>::install(g_blk_vptr);
    set_vslot(g_blk_vptr, kpi::kSlotBlkDoAsyncReadWrite, usb_blk_doAsyncReadWrite);
    g_meta_ready = true;
    return true;
}

bool register_disk(UsbDiskCtx &slot) noexcept {
    void *obj = kpi_IOMallocData(kBlkInstanceSize);
    if (!obj) return false;
    mem_zero(obj, kBlkInstanceSize);
    auto *blk = static_cast<IOService *>(obj);
    kpi_IOBlockStorageDevice_ctor(blk, g_blk_meta.as_meta());
    install_vptr(blk, g_blk_vptr);
    kpi_OSMetaClass_instanceConstructed(g_blk_meta.as_meta());
    publication(obj) = {&slot, static_cast<const Geometry &>(slot)};

    IOService *parent = slot.cfg.host ? slot.cfg.host : kpi_IOService_getResourceService();
    /* IOBlockStorageDevice::init (not IOService::init) allocates the storage expansion data the
     * IOBlockStorageDriver needs; with plain IOService::init no IOMedia/BSD disk ever appeared. */
    if (!kpi_IOBlockStorageDevice_init(blk, nullptr) || !parent || !kpi_IOService_attach(blk, parent)) {
        kpi_IOFreeData(obj, kBlkInstanceSize);
        return false;
    }

    kpi_IORegistryEntry_setName(blk, "MalumUSBStorage", nullptr);
    kpi_IORegistryEntry_setPropStr(blk, "IOClass", "MalumUSBStorage");
    kpi_IORegistryEntry_setPropStr(blk, "Vendor Name", slot.vendor);
    kpi_IORegistryEntry_setPropStr(blk, "Product Name", slot.product);
    const uint64_t max_blks = slot.max_chunk_bytes / slot.block_size;
    kpi_IORegistryEntry_setPropU64(blk, "idVendor", slot.cfg.vid, 32u);
    kpi_IORegistryEntry_setPropU64(blk, "idProduct", slot.cfg.pid, 32u);
    kpi_IORegistryEntry_setPropU64(blk, "IOMaximumByteCountRead", slot.max_chunk_bytes, 64u);
    kpi_IORegistryEntry_setPropU64(blk, "IOMaximumByteCountWrite", slot.max_chunk_bytes, 64u);
    kpi_IORegistryEntry_setPropU64(blk, "IOMaximumBlockCountRead", max_blks, 64u);
    kpi_IORegistryEntry_setPropU64(blk, "IOMaximumBlockCountWrite", max_blks, 64u);
    storage_props::publish(blk, {slot.vendor, slot.product, slot.revision, nullptr, nullptr, "USB",
                                 slot.builtin ? "Internal" : "External"});
    kpi_IOService_start(blk, parent);

    __atomic_store_n(&slot.blk_obj, obj, __ATOMIC_RELEASE);
    if (!slot.attachment.available(slot.attach_gen)) return false;
    kpi_IOService_registerService(blk, 0u);
    klog("[MALUM-USB] Attached Mass Storage '%s %s' (VID=%04x PID=%04x %s rw16=%u chunk=%uKiB) %llu "
         "blks x %uB (%llu MiB)\n",
         slot.vendor, slot.product, slot.cfg.vid, slot.cfg.pid, slot.builtin ? "internal" : "external",
         slot.use_rw16 ? 1u : 0u, slot.max_chunk_bytes >> 10, slot.total_blocks, slot.block_size,
         (slot.total_blocks * slot.block_size) >> 20);
    return true;
}

void retire_disk(UsbDiskCtx &slot) noexcept {
    if (void *service = __atomic_exchange_n(&slot.blk_obj, static_cast<void *>(nullptr), __ATOMIC_ACQ_REL)) {
        kpi_IOService_terminate(static_cast<IOService *>(service), 0u);
    }
}

bool publish(UsbDiskCtx &slot, Attachment::Ticket id, bool deferred) noexcept {
    if (!slot.attachment.begin(id, deferred)) {
        // Only a probe has exclusive ownership. Another worker may already
        // have claimed a deferred disk or replaced it with a new one.
        if (!deferred) slot.attachment.abandon(id);
        return false;
    }
    if (register_disk(slot) && slot.attachment.publish(id)) return true;
    retire_disk(slot);
    slot.attachment.abandon(id);
    return false;
}

void deferred_publish_thread(void *) noexcept {
    while (!__atomic_load_n(&g_root_resolved, __ATOMIC_SEQ_CST)) {
        kpi_IOSleep(100u);
    }
    for (auto &slot : g_disks)
        publish(slot, slot.attachment.current(), true);
    kpi_IOExitThread();
}

bool prepare(UsbDiskCtx &slot, const BulkDeviceConfig &cfg, Attachment::Ticket id) noexcept {
    if (!slot.lock) slot.lock = kpi_IOLockAlloc();
    if (!slot.lock) return false;
    platform::ScopedIoLock guard(slot.lock);
    if (!slot.bounce) slot.bounce = static_cast<uint8_t *>(kpi_IOMallocData(kMaxBotBufBytes));
    if (!slot.bounce) return false;

    mem_zero(static_cast<Medium *>(&slot), sizeof(Medium));
    slot.cfg = cfg;
    slot.cfg.owner = &slot.attachment;
    slot.cfg.ticket = id;
    slot.attach_gen = id.generation();
    return identify_locked(slot);
}

bool inspect_locked(UsbDiskCtx &slot, bool &deferred) noexcept {
    if (!read_capacity_locked(slot)) return false;
    const auto &cfg = slot.cfg;
    uint32_t limit = cfg.is_superspeed ? kMaxBotBufBytes : kHsBotChunkBytes;
    if (cfg.max_xfer_bytes && cfg.max_xfer_bytes < limit) limit = cfg.max_xfer_bytes;
    slot.max_chunk_bytes = limit - (limit % slot.block_size);
    if (!slot.max_chunk_bytes) return false;

    if (!__atomic_load_n(&g_root_resolved, __ATOMIC_SEQ_CST)) {
        const auto parts = partitions_locked(slot);
        slot.builtin =
            bootdev::publish_before_root(bootdev::Transport::Usb, parts.hasApfs, parts.hasRoot, slot.product);
        deferred = !slot.builtin;
    }
    return true;
}

// One readiness step for a probing LUN. A pending probe keeps the same LUN, tag sequence and
// attachment ticket; once the unit is ready, read its capacity and publish or defer it.
bool advance(UsbDiskCtx &slot, bot::Readiness &probe) noexcept {
    const auto &cfg = slot.cfg;
    const auto id = cfg.ticket;
    bool deferred = false;
    {
        platform::ScopedIoLock guard(slot.lock);
        const auto now = now_usec();
        const auto state = probe.poll(now, [&](const bot::Command &cmd, void *data, uint32_t size) {
            return command_locked(slot, cmd, true, data, size);
        });
        if (state == bot::Readiness::State::failed) {
            klog("[MALUM-USB] %04x:%04x readiness failed after %u checks, sense=%02x/%02x/%02x\n", cfg.vid,
                 cfg.pid, probe.attempts, probe.last.key, probe.last.asc, probe.last.ascq);
            return false;
        }
        if (state == bot::Readiness::State::pending) return true;
        if (probe.attempts > 1)
            klog("[MALUM-USB] %04x:%04x ready after %llu ms (%u checks)\n", cfg.vid, cfg.pid,
                 (now - probe.start_us) / 1000ULL, probe.attempts);
        if (!inspect_locked(slot, deferred)) return false;
    }
    if (!deferred) return publish(slot, id, false);
    if (!slot.attachment.defer(id)) return false;
    // Either the root worker observes the deferred ticket or this
    // thread sees root resolution. Only one can begin publication.
    if (__atomic_load_n(&g_root_resolved, __ATOMIC_SEQ_CST))
        publish(slot, id, true);
    else if (!__atomic_exchange_n(&g_defer_thread_started, true, __ATOMIC_ACQ_REL))
        kpi_IOCreateThread(deferred_publish_thread, nullptr);
    return true;
}

} // namespace

bool bot::Probe::start(const BulkDeviceConfig &cfg) noexcept {
    readiness = {};
    ticket =
        Attachment::ticket(__atomic_add_fetch(&g_attach_gen, 1u, __ATOMIC_RELAXED), cfg.hc_idx, cfg.slot_id);
    for (index = 0; index < kMaxUsbDisks; ++index) {
        auto &slot = g_disks[index];
        if (!slot.attachment.claim(ticket)) continue;
        if (ensure_meta() && prepare(slot, cfg, ticket)) return resume();
        slot.attachment.abandon(ticket);
        return false;
    }
    return false;
}

bool bot::Probe::resume() noexcept {
    auto &slot = g_disks[index];
    if (slot.attachment.permitsTransport(ticket) && advance(slot, readiness)) return true;
    slot.attachment.abandon(ticket);
    return false;
}

void bot::Probe::cancel() noexcept {
    if (readiness.next_us) g_disks[index].attachment.abandon(ticket);
    readiness = {};
}

void detach_slot(uint8_t host, uint8_t port) noexcept {
    for (auto &slot : g_disks) {
        if (slot.attachment.detach(host, port, [&] { retire_disk(slot); })) {
            klog("[MALUM-USB] Detached Mass Storage xHCI%u slot=%u\n", host, port);
        }
    }
}

void root_device_resolved() noexcept {
    __atomic_store_n(&g_root_resolved, true, __ATOMIC_SEQ_CST);
}

} // namespace malum::usb_stor
