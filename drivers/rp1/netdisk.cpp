/* Network disk: IOBlockStorageDevice on top of netdisk_core.hpp. See netdisk.hpp.
 *
 * The I/O path allocates nothing: buffers, transmit frames and request slots exist from start().
 * Callers wait in their own thread, as with the other Malum disks, and send the repeats themselves;
 * answers arrive on the Ethernet worker thread. */

#include "netdisk.hpp"
#include "boot_device.hpp"
#include "eth_rp1_macb.hpp"
#include "malum_platform.hpp"
#include "netdisk_core.hpp"
#include "partition_map.hpp"
#include "storage_media.hpp"
#include "storage_props.hpp"
#include "vma2_kpi.hpp"

namespace malum::netdisk {

namespace {

namespace nd = ::netdisk;
using nd::Slot;

struct KextPort {
    bool tx(const void *head, uint32_t head_len, const void *body, uint32_t body_len) noexcept {
        return eth::raw_tx(head, head_len, body, body_len);
    }
    void kick() noexcept { eth::raw_kick(); }
    void copy(void *d, const void *s, uint32_t n) noexcept { kpi_memcpy(d, s, n); }
};

struct State {
    nd::Client<KextPort> c;
    IOLock *lock;
    bool ready, root, resolved, silent;
    CustomMetaClass meta;
};
State *g = nullptr;

inline constexpr uint32_t kInstanceSize = 0x400u;
inline constexpr uint64_t kSilentUs = 5000000u;
inline constexpr uint64_t kExtraDiskGiveUpUs = 60000000u;

/* Called with the lock held. */
void sleep_until(void *event, uint64_t due_us) noexcept {
    const uint64_t now = now_usec();
    uint64_t at = 0u, delta = 0u;
    kpi_clock_get_uptime(&at);
    kpi_nanoseconds_to_absolutetime((due_us > now ? due_us - now : 1u) * 1000u, &delta);
    (void)kpi_IOLockSleepDeadline(g->lock, event, at + delta, kThreadUnint);
}

void note_silence(const Slot &s, uint64_t now) noexcept {
    const uint64_t since = s.first_us > g->c.heard_us ? s.first_us : g->c.heard_us;
    if (g->silent || now < since + kSilentUs) return;
    g->silent = true;
    klog("[MALUM-NETDISK] no answer from the server; %s\n",
         g->c.give_up_us ? "waiting up to a minute" : "macOS waits until it is back");
}

void await(Slot &s) noexcept {
    while (s.state == Slot::Active) {
        const uint64_t now = now_usec();
        const uint64_t due = g->c.service(now);
        note_silence(s, now);
        if (s.state == Slot::Active) sleep_until(&s, due);
    }
    if (g->silent && s.status == nd::kOk) {
        g->silent = false;
        klog("[MALUM-NETDISK] the server is back (repeats=%u damaged=%u)\n", g->c.resent, g->c.bad_frames);
    }
}

void release(Slot &s) noexcept {
    s.state = Slot::Free;
    kpi_IOLockWakeup(g->lock, g, true);
}

Slot &take_or_wait() noexcept {
    for (;;) {
        if (Slot *s = g->c.take()) return *s;
        sleep_until(g, now_usec() + 10000u);
    }
}

uint8_t simple(nd::Op op, uint64_t lba, uint32_t bytes, Slot &s) noexcept {
    g->c.start(s, op, lba, bytes, now_usec());
    await(s);
    return s.status;
}

/* Bytes finished from the start of the request without a gap. */
uint64_t transfer(IOMemoryDescriptor *md, bool write, uint64_t lba, uint64_t total, uint8_t &error) noexcept {
    Slot *window[nd::kSlots];
    uint32_t head = 0u, tail = 0u;
    uint64_t sent = 0u, done = 0u;
    platform::ScopedIoLock guard(g->lock);
    for (;;) {
        while (!error && sent < total && tail - head < nd::kSlots) {
            /* Only wait for a slot while holding none, so callers cannot block each other. */
            Slot *s = head == tail ? &take_or_wait() : g->c.take();
            if (!s) break;
            const uint32_t n = total - sent < nd::kChunk ? static_cast<uint32_t>(total - sent) : nd::kChunk;
            if (write) {
                kpi_IOLockUnlock(g->lock);
                const bool ok = kpi_IOMemoryDescriptor_readBytes(md, sent, s->buf, n) == n;
                kpi_IOLockLock(g->lock);
                if (!ok) {
                    release(*s);
                    error = nd::kIoError;
                    break;
                }
            }
            g->c.start(*s, write ? nd::kWrite : nd::kRead, lba + sent / nd::kSector, n, now_usec());
            sent += n;
            window[tail++ % nd::kSlots] = s;
        }
        if (head == tail) return done;
        Slot &s = *window[head++ % nd::kSlots];
        await(s);
        if (!error) error = s.status;
        if (!error && !write) {
            kpi_IOLockUnlock(g->lock);
            if (kpi_IOMemoryDescriptor_writeBytes(md, done, s.buf, s.bytes) != s.bytes) error = nd::kIoError;
            kpi_IOLockLock(g->lock);
        }
        if (!error) done += s.bytes;
        release(s);
    }
}

const OSMetaClass *blk_getMetaClass(const void *) noexcept {
    return g->meta.as_meta();
}
OSObject *blk_alloc(const OSMetaClass *) noexcept {
    return nullptr;
}
void blk_dtor(void *) noexcept {}

storage::Media describe(void *) noexcept {
    const auto &d = g->c.disk;
    return {"Malum", d.name, "1", "Image file on another computer", d.sectors, nd::kSector, true,
            true,    false,  true};
}

IOReturn blk_flush(void *) noexcept {
    platform::ScopedIoLock guard(g->lock);
    if (!g->c.unsaved) return kIOReturnSuccess; /* also when the server is away: do not hold up a shutdown */
    Slot &s = take_or_wait();
    const uint8_t status = simple(nd::kFlush, 0u, 0u, s);
    release(s);
    return status ? kIOReturnIOError : kIOReturnSuccess;
}

IOReturn blk_write_protection(void *, bool *out) noexcept {
    if (out) *out = g->c.disk.flags & 1u;
    return kIOReturnSuccess;
}

IOReturn blk_io(void *, IOMemoryDescriptor *md, uint64_t lba, uint64_t count, IOStorageAttributes *,
                IOStorageCompletion *completion) noexcept {
    const uint64_t sectors = g->c.disk.sectors;
    if (!md || !count || lba >= sectors || count > sectors - lba) return kIOReturnBadArgument;
    uint8_t error = 0u;
    const bool write = (kpi_IOMemoryDescriptor_getDirection(md) & 3u) == kIODirectionOut;
    const uint64_t done = transfer(md, write, lba, count * nd::kSector, error);
    complete_storage(completion,
                     !error                   ? kIOReturnSuccess
                     : error == nd::kReadOnly ? kIOReturnLockedWrite
                                              : kIOReturnIOError,
                     done);
    return kIOReturnSuccess;
}

bool publish() noexcept {
    void *mod = kpi_OSMetaClass_preModLoad("com.apple.driver.FairPlayIOKit");
    const bool ok =
        g->meta.init("MalumNetDisk", &kpi_gMetaClass_IOBlockStorageDevice, kInstanceSize, blk_alloc);
    if (mod) kpi_OSMetaClass_postModLoad(mod);
    uint64_t *vptr = clone_vtable(kpi_vtable_IOBlockStorageDevice, kpi::kVtableSlotsIOBlockStorageDevice);
    void *obj = kpi_IOMallocData(kInstanceSize);
    IOService *parent = kpi_IOService_getResourceService();
    if (!ok || !vptr || !obj || !parent) return false;
    set_vslot(vptr, kpi::kSlotDtorD1, blk_dtor);
    set_vslot(vptr, kpi::kSlotDtorD0, blk_dtor);
    set_vslot(vptr, kpi::kSlotGetMetaClass, blk_getMetaClass);
    storage::BlockService<describe, blk_flush, kIOReturnUnsupported>::install(vptr);
    set_vslot(vptr, kpi::kSlotBlkReportWriteProtection, blk_write_protection);
    set_vslot(vptr, kpi::kSlotBlkDoAsyncReadWrite, blk_io);

    mem_zero(obj, kInstanceSize);
    auto *blk = static_cast<IOService *>(obj);
    kpi_IOBlockStorageDevice_ctor(blk, g->meta.as_meta());
    install_vptr(blk, vptr);
    kpi_OSMetaClass_instanceConstructed(g->meta.as_meta());
    if (!kpi_IOBlockStorageDevice_init(blk, nullptr) || !kpi_IOService_attach(blk, parent)) return false;
    kpi_IORegistryEntry_setName(blk, "MalumNetDisk", nullptr);
    kpi_IORegistryEntry_setPropStr(blk, "IOClass", "MalumNetDisk");
    kpi_IORegistryEntry_setPropU64(blk, "IOMaximumByteCountRead", nd::kSlots * nd::kChunk, 64u);
    kpi_IORegistryEntry_setPropU64(blk, "IOMaximumByteCountWrite", nd::kSlots * nd::kChunk, 64u);
    /* "Virtual Interface" means a disk image to macOS. For a startup disk that selects a boot which never
     * mounts Preboot, so dyld finds no shared cache. The startup disk names the bus the Ethernet
     * controller is on instead. */
    storage_props::publish(blk, {"Malum", g->c.disk.name, "1", nullptr, "Solid State",
                                 g->root ? "PCI-Express" : "Virtual Interface",
                                 g->root ? "Internal" : "External"});
    kpi_IOService_start(blk, parent);
    kpi_IOService_registerService(blk, 0u);
    return true;
}

void attach_thread(void *) noexcept {
    storage::gpt::Partitions parts{};
    {
        platform::ScopedIoLock guard(g->lock);
        const uint64_t t0 = now_usec();
        uint64_t tell = t0 + 10000000u; /* then once a minute */
        while (!g->c.attached && !g->c.dead) {
            const uint64_t now = now_usec();
            const uint64_t due = g->c.service(now);
            if (now >= tell) {
                tell = now + 60000000u;
                klog("[MALUM-NETDISK] looking for the server (%s, %s)\n",
                     eth::link_is_up() ? "link up" : "link down",
                     g->c.have_mac ? "the PC answers, the server program does not" : "no ARP answer");
            }
            sleep_until(&g->c, due);
        }
        if (g->c.dead) {
            klog("[MALUM-NETDISK] the server refused this client; no network disk\n");
            kpi_IOLockUnlock(g->lock);
            kpi_IOExitThread();
        }
        klog("[MALUM-NETDISK] '%s' %llu MiB%s after %llu ms\n", g->c.disk.name, g->c.disk.sectors >> 11,
             g->c.disk.flags & 1u ? " read-only" : "", (now_usec() - t0) / 1000u);
        Slot &s = take_or_wait();
        parts = storage::gpt::probe(
            g->c.disk.sectors, nd::kSector, nd::kChunk / nd::kSector,
            [&](uint64_t lba, uint32_t n) -> const uint8_t * {
                return simple(nd::kRead, lba, n * nd::kSector, s) ? nullptr : s.buf;
            },
            bootdev::entry_is_recorded_root);
        release(s);
    }
    const bool early = g->root && bootdev::publish_before_root(bootdev::Transport::Net, parts.hasApfs,
                                                               parts.hasRoot, g->c.disk.name);
    while (!early && !__atomic_load_n(&g->resolved, __ATOMIC_ACQUIRE))
        kpi_IOSleep(100u);
    klog("[MALUM-NETDISK] %s\n", publish() ? "disk published" : "could not publish the disk");
    kpi_IOExitThread();
}

int mode() noexcept {
    int m = 0;
    kpi_PE_parse_boot_argn("malum_netdisk", &m, sizeof(m));
    return m;
}

void address(const char *arg, uint32_t ip, uint8_t (&out)[4]) noexcept {
    kpi_PE_parse_boot_argn(arg, &ip, sizeof(ip));
    for (uint32_t i = 0u; i < 4u; ++i)
        out[i] = static_cast<uint8_t>(ip >> (24u - 8u * i));
}

} // namespace

bool is_root() noexcept {
    return mode() == 2;
}

bool enabled() noexcept {
    return g && __atomic_load_n(&g->ready, __ATOMIC_ACQUIRE);
}

void start() noexcept {
    const int m = mode();
    if (m != 1 && m != 2) return;
    auto *s = static_cast<State *>(kpi_IOMallocData(sizeof(State)));
    auto *buffers = static_cast<uint8_t *>(kpi_IOMallocData(nd::kSlots * nd::kChunk));
    IOLock *lock = kpi_IOLockAlloc();
    if (!s || !buffers || !lock || !eth::raw_prepare()) {
        klog("[MALUM-NETDISK] no Ethernet or no memory; no network disk\n");
        return;
    }
    mem_zero(s, sizeof(State));
    s->lock = lock;
    s->root = m == 2;
    for (uint32_t i = 0u; i < nd::kSlots; ++i)
        s->c.slot[i].buf = buffers + i * nd::kChunk;
    eth::get_mac_address(s->c.self.mac);
    address("malum_netdisk_ip", 0xC0A84D03u, s->c.self.ip);
    address("malum_netdisk_server", 0xC0A84D01u, s->c.server.ip);
    /* 54 MHz ticks since power-on, after a network boot of varying length: differs between boots. The
     * server drops frames of earlier sessions. */
    uint64_t ticks = 0u;
    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(ticks));
    s->c.session = static_cast<uint32_t>(ticks) | 1u;
    s->c.hello_id = 1u;
    s->c.give_up_us = s->root ? 0u : kExtraDiskGiveUpUs;
    g = s;
    __atomic_store_n(&s->ready, true, __ATOMIC_RELEASE);
    klog("[MALUM-NETDISK] %u.%u.%u.%u -> %u.%u.%u.%u port %u, %s\n", s->c.self.ip[0], s->c.self.ip[1],
         s->c.self.ip[2], s->c.self.ip[3], s->c.server.ip[0], s->c.server.ip[1], s->c.server.ip[2],
         s->c.server.ip[3], nd::kPort, s->root ? "startup disk, microSD off" : "extra disk");
    kpi_IOCreateThread(attach_thread, nullptr);
}

bool receive(const uint8_t *frame, uint32_t length) noexcept {
    if (!enabled() || !g->c.mine(frame, length)) return false;
    platform::ScopedIoLock guard(g->lock);
    const bool was_up = g->c.up;
    if (Slot *s = g->c.receive(frame, length, now_usec())) kpi_IOLockWakeup(g->lock, s, true);
    if (g->c.up != was_up) kpi_IOLockWakeup(g->lock, &g->c, true);
    return true;
}

void root_device_resolved() noexcept {
    if (g) __atomic_store_n(&g->resolved, true, __ATOMIC_RELEASE);
}

/* Polls instead of sleeping: other threads may not run normally this late. */
void quiesce() noexcept {
    if (!enabled() || !g->c.attached) return;
    Slot *bye = nullptr;
    const uint64_t limit = g->root || g->c.unsaved ? 8000000u : 2000000u;
    const bool ok = platform::wait_us_until(limit, 50u, [&]() noexcept {
        platform::ScopedIoLock guard(g->lock);
        g->c.service(now_usec());
        if (bye) return bye->state == Slot::Done;
        for (const Slot &s : g->c.slot) {
            if (s.state != Slot::Free) return false;
        }
        bye = g->c.take();
        g->c.start(*bye, nd::kBye, 0u, 0u, now_usec());
        return false;
    });
    klog("[MALUM-NETDISK] shutdown: %s (repeats=%u damaged=%u)\n",
         ok && !bye->status ? "everything is written"
         : g->c.unsaved     ? "NOT CONFIRMED by the server"
                            : "no answer, but nothing was left to write",
         g->c.resent, g->c.bad_frames);
}

} // namespace malum::netdisk
