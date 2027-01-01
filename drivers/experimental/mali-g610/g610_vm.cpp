// SPDX-License-Identifier: MIT
#include "g610_vm.hpp"
#include "rk3588_display.hpp"
#include "platform_helpers.hpp"

namespace malum::rk3588_mali {
namespace {
using platform::ScopedIoLock;

constexpr unsigned max_bos = 4096, max_maps = 8192;
// A leaf table covers 2 MiB. 512 are for the 1 GiB that Bindings allows, the others for heaps and gaps.
constexpr uint32_t table_bytes = g610::Tables::max_pages * 4096, control_bytes = 3 * kHostPageSize;
// What all connections of a program use together. The task is only compared, never followed.
struct Program {
    task_t task;
    uint64_t bytes;
    unsigned connections;
};
struct Bo {
    g610::Buffer buffer;
    IOMemoryDescriptor *md;
    IOSurface *surface;
    IOMemoryMap *alias;
    uint8_t *cpu;
    IOOptionBits cache;
    bool closed, wired, uncached;
};

// The IOUserClient holds a VM until its final release. Its pointer, never
// a user scalar, identifies it to the scheduler. Failed evictions retain the
// whole allocation including the identity, wiring, page tables and quota.
struct Vm {
    platform::DeviceDmaRegion tables, control;
    g610::Tables tree;
    g610::Bindings bindings;
    Bo bos[max_bos];
    MalumMaliVmBind maps[max_maps];
    Program *program;
    uint64_t bytes, sequence;
    rk3588_hdmi::BackBuffer back;
    uint64_t acquired_at;
    bool picture_lost;
    uint32_t next, exclusive; // of begin_exclusive_locked()
    bool active, poisoned, has_state;
    IOBufferMemoryDescriptor *failed_chunk;

    uint8_t *data() const noexcept {
        return static_cast<uint8_t *>(kpi_IOBufferMemoryDescriptor_getBytesNoCopy(control.desc));
    }
    void publish() noexcept {
        uint64_t bytes = 0;
        const auto from = tree.take_dirty(bytes);
        if (bytes)
            cpu_cache_clean(static_cast<uint8_t *>(kpi_IOBufferMemoryDescriptor_getBytesNoCopy(tables.desc)) +
                                from,
                            bytes);
    }
    Bo *find(unsigned h) noexcept {
        if (h < MALUM_MALI_BO_HANDLE_BASE) return nullptr;
        auto &b = bos[h % max_bos];
        return b.buffer.handle == h && !b.closed ? &b : nullptr;
    }
};

IOLock *lock;
unsigned bits, clients;
uint64_t limit, charged, submitted, faulted;
Program programs[kMaxClientAs];

Vm &vm(uintptr_t owner) noexcept {
    return *reinterpret_cast<Vm *>(owner);
}

// The caller holds the lock.
bool charge(Program &p, uint64_t n, uint64_t kept) noexcept {
    const uint64_t each = limit / 2, all = limit - kept;
    if (p.bytes > each || n > each - p.bytes || charged > all || n > all - charged) return false;
    p.bytes += n;
    charged += n;
    return true;
}
void discharge(Program &p, uint64_t n) noexcept {
    p.bytes -= n;
    charged -= n;
}
Program *program_of(task_t task) noexcept {
    Program *unused = nullptr;
    for (auto &p : programs) {
        if (p.connections && p.task == task) return &p;
        if (!p.connections && !unused) unused = &p;
    }
    if (unused) *unused = {task, 0, 0};
    return unused;
}

void release(OSObject const *p) noexcept {
    if (p) kpi_OSObject_release(p);
}
void drop(Bo &b) noexcept {
    release(reinterpret_cast<OSObject *>(b.alias));
    if (b.wired && kpi_IOGeneralMemoryDescriptor_complete(b.md, kIODirectionInOut))
        klog("[MALI] descriptor completion failed\n");
    release(reinterpret_cast<OSObject *>(b.md));
    release(reinterpret_cast<OSObject *>(b.surface));
    b = {};
}
} // namespace

IOLock *vm_lock() noexcept {
    return lock;
}
bool vm_ensure_ready() noexcept {
    return lock != nullptr;
}
bool client_is_closing(uintptr_t owner) noexcept {
    return vm(owner).poisoned;
}
void vm_sleep_locked(void *event) noexcept {
    uint64_t delta = 0;
    kpi_nanoseconds_to_absolutetime(20000000ULL, &delta);
    (void)kpi_IOLockSleepDeadline(lock, event, kpi_mach_absolute_time() + delta, kThreadUnint);
}
void vm_wake_locked(void *event) noexcept {
    kpi_IOLockWakeup(lock, event, false);
}
// Between the two no stream of `owner` runs, and none starts, even if the VM lock is dropped. Waits for the one that
// runs, which ends by its own timeout.
void begin_exclusive_locked(uintptr_t owner) noexcept {
    auto &v = vm(owner);
    ++v.exclusive;
    while (v.active)
        vm_sleep_locked(&v.active);
}
void end_exclusive_locked(uintptr_t owner) noexcept {
    auto &v = vm(owner);
    if (!--v.exclusive) vm_wake_locked(&v.active);
}
uint64_t memory_limit() noexcept {
    return limit;
}
uint64_t submit_count() noexcept {
    return __atomic_load_n(&submitted, __ATOMIC_RELAXED);
}
uint64_t fault_count() noexcept {
    return __atomic_load_n(&faulted, __ATOMIC_RELAXED);
}

bool init_vm(unsigned pa_bits) noexcept {
    if (lock || pa_bits < 32 || pa_bits > 48) return false;
    bits = pa_bits;
    limit = kpi_max_mem / 3; // most of the RAM stays for everything else, on a board with 4 GB too
    lock = kpi_IOLockAlloc();
    return lock != nullptr;
}

bool vm_try_reserve_bytes_locked(uintptr_t owner, uint64_t n, bool spare) noexcept {
    auto &v = vm(owner);
    if (v.poisoned || !charge(*v.program, n, spare ? 0 : limit / 64)) return false;
    v.bytes += n;
    return true;
}
void vm_release_bytes_locked(uintptr_t owner, uint64_t n) noexcept {
    discharge(*vm(owner).program, n);
    vm(owner).bytes -= n;
}

uintptr_t open_vm(task_t task) noexcept {
    constexpr uint64_t cost = sizeof(Vm) + table_bytes + control_bytes;
    Program *program;
    {
        ScopedIoLock guard(lock);
        if (!lock || !csf_ready() || clients >= g610::client_limit()) return 0;
        program = program_of(task);
        if (!program || !charge(*program, cost, 0)) return 0;
        ++program->connections;
        ++clients;
    }
    auto *v = static_cast<Vm *>(kpi_IOMallocData(sizeof(Vm)));
    const auto owner = reinterpret_cast<uintptr_t>(v);
    if (v) {
        mem_zero(v, sizeof(*v));
        v->next = MALUM_MALI_BO_HANDLE_BASE;
        v->bytes = cost;
        v->program = program;
        v->bindings.init(owner, v->maps, max_maps);
        if (v->tables.alloc(table_bytes, kHostPageSize) && v->control.alloc(control_bytes, kHostPageSize)) {
            auto *pool = static_cast<uint64_t *>(kpi_IOBufferMemoryDescriptor_getBytesNoCopy(v->tables.desc));
            v->tree.init(pool, v->tables.phys, table_bytes / 4096, bits);
            // Each kernel object gets its own host page. Only one 4 KiB GPU
            // page of each is visible, never the table pool or another VM.
            const uint64_t pa = v->control.phys;
            if (v->tree.map(kGpuCs0RingVa, pa, 4096, false, false, true) &&
                v->tree.map(kGpuSyncVa, pa + kHostPageSize, 4096, true, false, true) &&
                v->tree.map(kGpuHeapCtxVa, pa + 2 * kHostPageSize, 4096, true, false, true)) {
                v->publish();
                return owner;
            }
        }
        v->control.release();
        v->tables.release();
        kpi_IOFreeData(v, sizeof(Vm));
    }
    ScopedIoLock guard(lock);
    discharge(*program, cost);
    --program->connections;
    --clients;
    return 0;
}

void close_vm(uintptr_t owner) noexcept {
    if (!owner) return;
    auto &v = vm(owner);
    // No remaining callers. Never wait for firmware under the VM lock.
    auto done = g610::evict(owner);
    if (!done) {
        klog("[MALI] eviction failed, quarantining VM and buffers\n");
        return;
    }
    if (v.back.ticket) rk3588_hdmi::release_back(v.back.ticket, false);
    {
        ScopedIoLock guard(lock);
        vm_destroy_owner_heaps_locked(owner, done);
    }
    if (v.failed_chunk) {
        kpi_IOGeneralMemoryDescriptor_complete(reinterpret_cast<IOMemoryDescriptor *>(v.failed_chunk),
                                               kIODirectionInOut);
        release(reinterpret_cast<OSObject *>(v.failed_chunk));
    }
    for (auto &b : v.bos)
        if (b.md) drop(b);
    v.control.release();
    v.tables.release();
    ScopedIoLock guard(lock);
    discharge(*v.program, v.bytes);
    --v.program->connections;
    --clients;
    kpi_IOFreeData(&v, sizeof(Vm));
}

// Failure poisons the VM, so no further chunks can be allocated.
void quarantine_chunk_locked(uintptr_t owner, IOBufferMemoryDescriptor *chunk) noexcept {
    vm(owner).failed_chunk = chunk;
}

void *client_heap_ctx_kmap(uintptr_t owner, uint32_t slot) noexcept {
    if (slot >= kMaxHeapsPerClient) return nullptr;
    return vm(owner).data() + 2 * kHostPageSize + slot * kHeapCtxStride;
}
DeviceDone revoke_client(uintptr_t owner) noexcept {
    auto &v = vm(owner);
    v.publish();
    auto done = g610::revoke(owner);
    if (done)
        v.tree.flushed();
    else
        v.poisoned = true;
    return done;
}
void as1_client_unmap_range(uintptr_t owner, uint64_t va, uint64_t bytes) noexcept {
    vm(owner).tree.remove(va, bytes);
}

// Called under the VM lock. No existing translation changes until the last job retires, but new ones may
// come while a stream runs. `running`: that stream needs them, as a heap chunk, and not only later ones.
bool vm_map_md_range_locked(uintptr_t owner, IOMemoryDescriptor *md, uint64_t offset, uint64_t va,
                            uint64_t bytes, bool wr, bool ex, bool nc, bool running) noexcept {
    auto &v = vm(owner);
    if (v.poisoned || !bytes || ((va | offset | bytes) & 4095)) return false;
    uint64_t done = 0;
    while (done < bytes) {
        uint64_t n = 0;
        const uint64_t pa = kpi_IOGeneralMemoryDescriptor_getPhysicalSegment(md, offset + done, &n, 0);
        if (n > bytes - done) n = bytes - done;
        if (!pa || !v.tree.map(va + done, pa, n, wr, ex, nc)) break;
        done += n;
    }
    if (done == bytes) {
        v.publish();
        if (!v.active || !running) {
            g610::changed(owner); // flushed before the next job
            return true;
        }
        if (g610::revoke(owner)) return true;
    }
    v.tree.remove(va, done);
    revoke_client(owner);
    return false;
}

static int references(const Bo &b) noexcept {
    return kpi_OSObject_getRetainCount(reinterpret_cast<const OSObject *>(b.md));
}

static bool release_buffer(uintptr_t owner, Bo &b) noexcept {
    // After a failed flush the GPU may still reach memory that is unmapped. close_vm() releases it.
    if (vm(owner).poisoned) return false;
    if (b.buffer.mapped(references(b))) return false;
    const auto bytes = b.buffer.bytes;
    drop(b);
    ScopedIoLock guard(lock);
    vm_release_bytes_locked(owner, bytes);
    return true;
}

// Closed buffers whose last map is gone by now. Access serializes this with every other use of the slots.
static bool release_unmapped(uintptr_t owner) noexcept {
    bool any = false;
    for (auto &b : vm(owner).bos)
        if (b.md && b.closed && !vm(owner).bindings.references(b.buffer.handle))
            any |= release_buffer(owner, b);
    return any;
}

static bool reserve(uintptr_t owner, uint64_t n) noexcept {
    for (bool again = true;; again = false) {
        {
            ScopedIoLock guard(lock);
            if (vm_try_reserve_bytes_locked(owner, n, false)) return true;
        }
        if (!again || !release_unmapped(owner)) return false;
    }
}

// Access serializes slot allocation. Ownership of all references transfers on success.
static bool install_buffer(uintptr_t owner, Bo &b, uint64_t n, uint32_t flags, uint64_t *out) noexcept {
    auto &v = vm(owner);
    for (unsigned i = 0; i < max_bos && v.next != UINT32_MAX; ++i) {
        const uint32_t h = v.next++;
        auto &slot = v.bos[h % max_bos];
        if (slot.md) continue;
        b.buffer = {owner, h, n, !(flags & MALUM_MALI_BO_EXEC), !b.alias};
        slot = b;
        slot.buffer.references = references(slot);
        out[0] = h;
        out[1] = 0;
        out[2] = n;
        return true;
    }
    return false;
}

IOReturn create_buffer(uintptr_t owner, task_t task, bool imported, uint64_t arg, uint32_t flags,
                       uint64_t *out) noexcept {
    if (!arg || (flags & ~MALUM_MALI_BO_VALID_FLAGS)) return kIOReturnBadArgument;
    if (!(flags & MALUM_MALI_BO_UNMAPPED)) return kIOReturnUnsupported;
    Bo b{};
    uint64_t n;
    if (imported) {
        if (arg > UINT32_MAX || flags != MALUM_MALI_BO_UNMAPPED) return kIOReturnBadArgument;
        b.surface = lookup_surface(uint32_t(arg), task);
        if (!b.surface) return kIOReturnNotFound;
        b.md = kpi_IOSurface_getMemoryDescriptor(b.surface);
        if (!b.md) {
            drop(b);
            return kIOReturnNotFound;
        }
        // prepare and getPhysicalSegment below call the concrete class directly.
        kpi_OSObject_retain(reinterpret_cast<OSObject *>(b.md));
        if (!kpi_OSMetaClassBase_metaCast(reinterpret_cast<OSObject *>(b.md), "IOGeneralMemoryDescriptor")) {
            drop(b);
            return kIOReturnUnsupported;
        }
        n = kpi_IOMemoryDescriptor_getLength(b.md);
        if (!n || n > MALUM_MALI_MAX_BO_BYTES || (n & (kHostPageSize - 1)) ||
            kpi_IOMemoryDescriptor_getDirection(b.md) != kIODirectionInOut) {
            drop(b);
            return kIOReturnUnsupported;
        }
    } else {
        if (arg > MALUM_MALI_MAX_BO_BYTES) return kIOReturnBadArgument;
        n = (arg + kHostPageSize - 1) & ~uint64_t{kHostPageSize - 1};
    }
    if (!reserve(owner, n)) {
        drop(b);
        return kIOReturnNoMemory;
    }
    b.uncached = flags & MALUM_MALI_BO_UNCACHED;
    b.cache = (b.uncached || (flags & MALUM_MALI_BO_WC)) ? kIOMapWriteCombineCache : kIOMapCopybackCache;
    if (!imported) {
        auto *buf = kpi_IOBufferMemoryDescriptor_withOptions(
            kIODirectionInOut | kIOMemoryKernelUserShared | b.cache, n, kHostPageSize);
        b.md = reinterpret_cast<IOMemoryDescriptor *>(buf);
        if (buf) b.cpu = static_cast<uint8_t *>(kpi_IOBufferMemoryDescriptor_getBytesNoCopy(buf));
    }
    b.wired = b.md && !kpi_IOGeneralMemoryDescriptor_prepare(b.md, kIODirectionInOut);
    if (imported && b.wired) {
        b.alias = kpi_IOMemoryDescriptor_map(b.md, 0);
        if (b.alias) b.cpu = reinterpret_cast<uint8_t *>(kpi_IOMemoryMap_getVirtualAddress(b.alias));
    }
    if (b.wired && b.cpu) {
        if (!imported) {
            mem_zero(b.cpu, n);
            cpu_cache_clean_inv(b.cpu, n);
        }
        if (install_buffer(owner, b, n, flags, out) ||
            (release_unmapped(owner) && install_buffer(owner, b, n, flags, out)))
            return kIOReturnSuccess;
    }
    drop(b);
    ScopedIoLock guard(lock);
    vm_release_bytes_locked(owner, n);
    return kIOReturnNoMemory;
}

IOReturn free_buffer(uintptr_t owner, uint32_t handle) noexcept {
    auto &v = vm(owner);
    auto *b = v.find(handle);
    if (!b) return kIOReturnNotFound;
    b->closed = true;
    if (!v.bindings.references(handle)) (void)release_buffer(owner, *b);
    return kIOReturnSuccess;
}

IOReturn map_buffer(uintptr_t owner, uint32_t handle, IOOptionBits *options,
                    IOMemoryDescriptor **memory) noexcept {
    auto *b = vm(owner).find(handle);
    if (!b) return kIOReturnNotFound;
    // Imported surfaces have other references. Only the wiring is charged for them, and it
    // ends with the buffer.
    if (!b->alias) b->buffer.exported = true;
    *memory = b->md;
    kpi_OSObject_retain(reinterpret_cast<OSObject *>(b->md));
    *options = b->cache;
    return kIOReturnSuccess;
}

IOReturn sync_buffer(uintptr_t owner, uint32_t handle, uint64_t offset, uint64_t n, unsigned op) noexcept {
    auto *b = vm(owner).find(handle);
    if (!b) return kIOReturnNotFound;
    if (offset >= b->buffer.bytes || n > b->buffer.bytes - offset || op > MALUM_MALI_SYNC_CLEAN_INV)
        return kIOReturnBadArgument;
    if (!n) n = b->buffer.bytes - offset;
    if (op == MALUM_MALI_SYNC_CLEAN_FOR_GPU)
        cpu_cache_clean(b->cpu + offset, n);
    else if (op == MALUM_MALI_SYNC_CLEAN_INV || op == MALUM_MALI_SYNC_INV_FOR_CPU)
        cpu_cache_clean_inv(b->cpu + offset, n);
    else
        return kIOReturnBadArgument;
    return kIOReturnSuccess;
}

IOReturn bind_buffer(uintptr_t owner, const MalumMaliVmBind &op) noexcept {
    auto &v = vm(owner);
    uint32_t removed = 0;
    {
        ScopedIoLock guard(lock);
        // Addresses that are in use can't be mapped again, so only an unmap has to wait for the GPU.
        if (!op.bo_handle) {
            begin_exclusive_locked(owner);
            end_exclusive_locked(owner); // the lock is held to the end
        }
        if (v.poisoned) return kIOReturnNotReady;
        if (op.bo_handle && !(op.flags & (MALUM_MALI_BIND_READONLY | MALUM_MALI_BIND_NOEXEC)))
            return kIOReturnBadArgument;
        auto *b = v.find(op.bo_handle);
        if (!v.bindings.bind(op, b ? &b->buffer : nullptr, &removed))
            return b && v.bindings.full(op.size_bytes) ? kIOReturnNoMemory : kIOReturnBadArgument;
        if (b) {
            const auto flags = op.flags;
            if (!vm_map_md_range_locked(owner, b->md, op.bo_offset, op.gpu_va, op.size_bytes,
                                        !(flags & MALUM_MALI_BIND_READONLY),
                                        !(flags & MALUM_MALI_BIND_NOEXEC),
                                        b->uncached || (flags & MALUM_MALI_BIND_UNCACHED), false)) {
                v.bindings.bind({0, 0, 0, op.gpu_va, op.size_bytes}, nullptr, &removed);
                return kIOReturnNoMemory;
            }
            return kIOReturnSuccess;
        }
        v.tree.remove(op.gpu_va, op.size_bytes);
        if (!revoke_client(owner)) return kIOReturnIOError;
    }
    auto &b = v.bos[removed % max_bos];
    if (b.closed && b.buffer.handle == removed && !v.bindings.references(removed))
        (void)release_buffer(owner, b);
    return kIOReturnSuccess;
}

// One temporary mapping outside VM_BIND and below the heap arena. Access
// serializes reserve/submit/finish and destruction follows the last dispatch.
constexpr uint64_t back_va = kPanthorUserVaRange + (16u << 20);
static_assert(back_va > kGpuHeapCtxVa + 4096 && back_va + (8u << 20) <= kHeapVaBase);

bool holds_back(uintptr_t owner) noexcept {
    return vm(owner).back.ticket != 0;
}

IOReturn acquire_scanout(uintptr_t owner, uint64_t swap, uint64_t *out) noexcept {
    auto &v = vm(owner);
    if (holds_back(owner)) return kIOReturnBusy;
    if (v.poisoned) return kIOReturnNotReady;
    rk3588_hdmi::BackBuffer back{};
    if (auto rc = rk3588_hdmi::reserve_back(swap, back)) return rc;
    {
        ScopedIoLock guard(lock);
        if (back.bytes <= (8u << 20) && v.tree.map(back_va, back.phys, back.bytes, true, false, true)) {
            v.publish();
            g610::changed(owner);
            v.back = back;
            v.acquired_at = v.sequence;
            v.picture_lost = false;
            out[0] = back.plane;
            out[1] = back.ticket;
            out[2] = back_va;
            out[3] = back.width;
            out[4] = back.height;
            out[5] = back.stride;
            out[6] = back.bytes;
            return kIOReturnSuccess;
        }
        // A failed map can have populated and removed intermediate entries.
        if (!revoke_client(owner)) {
            v.back = back;
            return kIOReturnIOError;
        }
    }
    rk3588_hdmi::release_back(back.ticket, false);
    return kIOReturnNoMemory;
}

IOReturn finish_scanout(uintptr_t owner, uint64_t ticket, uint64_t seq) noexcept {
    auto &v = vm(owner);
    if (!ticket || ticket != v.back.ticket) return kIOReturnBadArgument;
    bool show = false;
    {
        ScopedIoLock guard(lock);
        begin_exclusive_locked(owner);
        end_exclusive_locked(owner); // the lock is held to the end
        if (v.poisoned) return kIOReturnNotReady;
        show = seq && seq == v.sequence && seq > v.acquired_at && !v.picture_lost;
        v.tree.remove(back_va, v.back.bytes);
        // On failure only confirmed eviction at close may return the bank.
        if (!revoke_client(owner)) return kIOReturnIOError;
        v.back = {};
    }
    const auto rc = rk3588_hdmi::release_back(ticket, show);
    return seq && !show && !rc ? kIOReturnAborted : rc;
}

IOReturn run_pinned_submit(uintptr_t owner, uint32_t priority, const JobPayload &job, uint32_t timeout,
                           uint64_t &seq, uint32_t &elapsed) noexcept {
    auto &v = vm(owner);
    {
        ScopedIoLock guard(lock);
        // Threads of one connection take turns.
        while ((v.active || v.exclusive) && !v.poisoned)
            vm_sleep_locked(&v.active);
        if (v.poisoned || !v.tree.root()) return kIOReturnNotReady;
        if (!v.bindings.stream(job.call_va, job.call_size)) return kIOReturnBadArgument;
        v.active = true;
    }
    auto *ctrl = v.data();
    Space space{
        owner, v.tree.root(), ctrl,        reinterpret_cast<volatile uint64_t *>(ctrl + kHostPageSize),
        true,  priority,      &v.has_state};
    const auto result = g610::run(space, job, timeout, elapsed);
    ScopedIoLock guard(lock);
    v.active = false;
    vm_wake_locked(&v.active);
    if (result == JobResult::Done) {
        seq = ++v.sequence;
        __atomic_add_fetch(&submitted, 1, __ATOMIC_RELAXED);
        return kIOReturnSuccess;
    }
    if (v.back.ticket) v.picture_lost = true;
    // These two didn't run.
    if (result == JobResult::StateLost) return kIOReturnAborted;
    if (result == JobResult::Refused) return kIOReturnNotReady;
    __atomic_add_fetch(&faulted, 1, __ATOMIC_RELAXED);
    return result == JobResult::TimedOut ? kIOReturnTimeout : kIOReturnIOError;
}

} // namespace malum::rk3588_mali
