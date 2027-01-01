// SPDX-License-Identifier: MIT
#include "g610_vm.cpp"
#include "rk3588_scanout.hpp"
#include "rk3588_hdmi_mode.hpp"
#include <initializer_list>

using namespace malum;
using namespace malum::rk3588_mali;

constexpr uint64_t page = kHostPageSize, base = 1ULL << 30, gib = 1ULL << 30;
constexpr unsigned unmapped = MALUM_MALI_BO_UNMAPPED;
static int tasks[2];
static bool online = true, flush = true, confirmed = true;
static unsigned capacity = 8, changes, revocations;
static void (*during_run)(uintptr_t);
static bool lost_state;
static unsigned executions;

namespace malum::g610 {
unsigned client_limit() noexcept {
    return capacity;
}
DeviceDone evict(uintptr_t) noexcept {
    CHECK(!mutex.held);
    return DeviceDone::when(confirmed);
}
DeviceDone revoke(uintptr_t) noexcept {
    CHECK(mutex.held);
    ++revocations;
    return DeviceDone::when(flush);
}
void changed(uintptr_t) noexcept {
    CHECK(mutex.held);
    ++changes;
}
JobResult run(const Space &space, const JobPayload &, uint32_t, uint32_t &) noexcept {
    CHECK(!mutex.held && space.has_state);
    if (lost_state && *space.has_state) {
        *space.has_state = false;
        return JobResult::StateLost;
    }
    if (during_run) during_run(space.owner);
    *space.has_state = true;
    ++executions;
    return JobResult::Done;
}
} // namespace malum::g610

namespace malum::rk3588_mali {
bool csf_ready() noexcept {
    return online;
}
void vm_destroy_owner_heaps_locked(uintptr_t, DeviceDone done) noexcept {
    CHECK(mutex.held && done);
}
IOSurface *lookup_surface(uint32_t id, task_t task) noexcept {
    CHECK(id == 1 && task == tasks);
    if (fail == Fail::Lookup) return nullptr;
    auto *p = new OSObject{};
    ++live.surfaces;
    ++live.refs;
    p->kind = OSObject::Surface;
    p->child = descriptor(surface_size, OSObject::Buffer);
    return p;
}
} // namespace malum::rk3588_mali

static void accounting() {
    CHECK(!mutex.held && charged == live.bytes && clients == live.vms);
    uint64_t bytes = 0;
    unsigned connections = 0;
    for (auto &p : programs) {
        CHECK(p.connections || !p.bytes);
        bytes += p.bytes;
        connections += p.connections;
    }
    CHECK(bytes == charged && connections == clients);
}
static void empty() {
    accounting();
    CHECK(live == Counts{});
}
static void boot(unsigned ram) {
    empty();
    lock = nullptr;
    kpi_max_mem = ram * gib;
    CHECK(init_vm(44));
    CHECK(memory_limit() == kpi_max_mem / 3);
}
static uintptr_t open_client(task_t task = tasks) {
    auto before = live.bytes;
    auto id = open_vm(task);
    CHECK(id);
    CHECK(vm(id).program->task == task);
    CHECK(vm(id).bytes == live.bytes - before);
    accounting();
    return id;
}
static unsigned make_bo(uintptr_t id, uint64_t n = page, unsigned flags = 0) {
    uint64_t out[3]{};
    CHECK(create_buffer(id, vm(id).program->task, false, n, unmapped | flags, out) == 0);
    CHECK(out[0] >= MALUM_MALI_BO_HANDLE_BASE && !out[1] && out[2] == ((n + page - 1) & ~(page - 1)));
    accounting();
    return out[0];
}
static IOReturn map_bo(uintptr_t id, unsigned h, uint64_t va = base, uint64_t n = page) {
    return bind_buffer(id, {h, MALUM_MALI_BIND_NOEXEC, 0, va, n});
}
static IOReturn unmap(uintptr_t id, uint64_t va = base, uint64_t n = page) {
    return bind_buffer(id, {0, 0, 0, va, n});
}

// Walk the actual four-level tables independently of the software binding list.
static uint64_t pte(uintptr_t id, uint64_t va) {
    auto &pool = vm(id).tables;
    auto *words = static_cast<uint64_t *>(pool.desc->data);
    uint64_t offset = 0;
    for (unsigned shift = 39; shift >= 12; shift -= 9) {
        auto e = words[offset / 8 + ((va >> shift) & 511)];
        if (!e || shift == 12) return e;
        CHECK((e & 4095) == 3);
        offset = (e & ~4095ULL) - pool.phys;
        CHECK(offset < pool.size_bytes);
    }
    std::abort();
}

namespace malum::rk3588_hdmi {
static Desktop screen;
static unsigned flips;
static uint64_t bank = 0x41800000;
IOReturn reserve_back(uint64_t swap, BackBuffer &back) noexcept {
    CHECK(!mutex.held);
    if (screen.held) return kIOReturnBusy;
    const auto ticket = screen.reserve(swap);
    if (!ticket) return kIOReturnAborted;
    back = {ticket, bank, kFrameBytes, 1, kMode.width, kMode.height, kStride};
    return kIOReturnSuccess;
}
IOReturn release_back(uint64_t ticket, bool show) noexcept {
    CHECK(!mutex.held && ticket && ticket == screen.held);
    const bool stale = !screen.current(ticket);
    screen.held = 0;
    if (show && stale) return kIOReturnAborted;
    flips += show;
    return kIOReturnSuccess;
}
} // namespace malum::rk3588_hdmi

static void scanout() {
    using namespace malum::rk3588_hdmi;
    auto a = open_client(), b = open_client(tasks + 1);
    uint64_t out[7]{}, other[7]{}, seq = 0;
    uint32_t us = 0;
    auto run = [&] { return run_pinned_submit(a, 0, {nullptr, 0, base, 8}, 1000, seq, us); };
    CHECK(!map_bo(a, make_bo(a)) && !run());
    screen.end_swap(screen.begin_swap(), 123);
    auto old = screen.swap;
    screen.end_swap(screen.begin_swap(), 123);
    CHECK(acquire_scanout(a, old, out) == kIOReturnAborted);
    CHECK(!acquire_scanout(a, screen.swap, out));
    auto ticket = out[1], va = out[2];
    CHECK(out[0] == 1 && ticket && va >= kPanthorUserVaRange && out[3] == 1920 && out[4] == 1080 &&
          out[5] == 7680 && out[6] == 7680 * 1080);
    CHECK(acquire_scanout(a, 0, other) == kIOReturnBusy && acquire_scanout(b, 0, other) == kIOReturnBusy);
    CHECK(!pte(b, va) && !pte(a, va - 4096) && !pte(a, va + out[6]) && !pte(a, va + kPointerOffset));
    for (uint64_t off = 0; off < out[6]; off += 4096)
        CHECK(pte(a, va + off) == ((bank + off) | (1ULL << 54) | 0x447));
    CHECK(unmap(a, va) == kIOReturnBadArgument);
    CHECK(finish_scanout(b, ticket, seq) == kIOReturnBadArgument);
    CHECK(finish_scanout(a, ticket + 1, seq) == kIOReturnBadArgument && screen.held == ticket);
    CHECK(finish_scanout(a, ticket, seq) == kIOReturnAborted && !flips && !screen.held);
    CHECK(!acquire_scanout(a, 0, out) && ticket != out[1]);
    // The bank stays mapped until the stream that draws into it is done.
    static std::thread finish;
    static IOReturn finish_rc;
    during_run = [](uintptr_t owner) {
        finish = std::thread([owner] { finish_rc = finish_scanout(owner, screen.held, 0); });
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        CHECK(pte(owner, back_va) && screen.held);
    };
    CHECK(!run());
    finish.join();
    during_run = nullptr;
    CHECK(!finish_rc && !flips && !screen.held && !pte(a, va));
    CHECK(!acquire_scanout(a, 0, out) && !run());
    auto before = revocations;
    CHECK(!finish_scanout(a, out[1], seq) && flips == 1 && !screen.held);
    CHECK(revocations == before + 1 && !pte(a, va) && !pte(a, va + kFrameBytes - 4096));
    CHECK(finish_scanout(a, out[1], seq) == kIOReturnBadArgument);
    CHECK(!acquire_scanout(a, 0, out) && !run());
    lost_state = true;
    CHECK(run() == kIOReturnAborted);
    lost_state = false;
    CHECK(!run() && finish_scanout(a, out[1], seq) == kIOReturnAborted && flips == 1);
    CHECK(!acquire_scanout(a, 0, out) && !run());
    screen.invalidate();
    CHECK(finish_scanout(a, out[1], seq) == kIOReturnAborted && flips == 1);
    CHECK(!acquire_scanout(a, 0, out) && !finish_scanout(a, out[1], 0) && !pte(a, va));
    bank += 1;
    CHECK(acquire_scanout(a, 0, out) == kIOReturnNoMemory && !screen.held);
    bank -= 1;
    CHECK(!acquire_scanout(a, 0, out));
    close_vm(a);
    CHECK(!screen.held && !acquire_scanout(b, 0, other));
    flush = false;
    CHECK(finish_scanout(b, other[1], 0) == kIOReturnIOError && screen.held);
    flush = true;
    confirmed = false;
    close_vm(b);
    CHECK(screen.held && flips == 1);
    confirmed = true;
    close_vm(b);
    CHECK(!screen.held && flips == 1);
    empty();
}

static void quarantine() {
    auto id = open_client();
    auto old = make_bo(id), bad = make_bo(id);
    CHECK(!map_bo(id, old) && !unmap(id) && !map_bo(id, bad));
    auto held = live;
    flush = false;
    CHECK(unmap(id) == kIOReturnIOError);
    flush = true;
    CHECK(client_is_closing(id) && !pte(id, base));
    CHECK(!free_buffer(id, bad) && live == held);
    CHECK(!free_buffer(id, old) && live == held);
    uint64_t out[3]{};
    CHECK(create_buffer(id, tasks, false, page, unmapped, out) == kIOReturnNoMemory);
    CHECK(live == held && vm(id).bytes == held.bytes);
    accounting();
    confirmed = false;
    close_vm(id);
    CHECK(live == held && vm(id).bytes == held.bytes);
    accounting();
    // Simulate a later confirmation solely to dispose of the quarantined fixture.
    confirmed = true;
    close_vm(id);
    empty();
}

static void deferred() {
    auto id = open_client();
    auto initial = live;
    auto h = make_bo(id, page * 2);
    CHECK(!map_bo(id, h, base, 2 * page));
    auto held = live;
    CHECK(!free_buffer(id, h) && live == held);
    CHECK(free_buffer(id, h) == kIOReturnNotFound);
    CHECK(!unmap(id) && live == held && pte(id, base + page));
    accounting();
    CHECK(!unmap(id, base + page) && live == initial);
    accounting();

    h = make_bo(id);
    IOMemoryDescriptor *md = nullptr;
    IOOptionBits options{};
    CHECK(!map_buffer(id, h, &options, &md) && md && md->refs == 2);
    held = live;
    CHECK(!free_buffer(id, h) && live == held);
    accounting();
    // Leave less than one page in the task budget to force the reclaim path.
    uint64_t room = memory_limit() / 2 - live.bytes;
    while (room >= page) {
        uint64_t n = room > MALUM_MALI_MAX_BO_BYTES ? MALUM_MALI_MAX_BO_BYTES : room & ~(page - 1);
        make_bo(id, n);
        room -= n;
    }
    uint64_t out[3]{};
    CHECK(create_buffer(id, tasks, false, page, unmapped, out) == kIOReturnNoMemory);
    CHECK(md->wired && md->refs == 2);
    kpi_OSObject_release(md);
    held = live;
    CHECK(make_bo(id) != h && live == held);
    close_vm(id);
    empty();
}

static void fill_to(uintptr_t *ids, unsigned count, uint64_t budget) {
    auto *p = vm(ids[0]).program;
    CHECK(p->bytes <= budget);
    auto remaining = (budget - p->bytes) & ~(page - 1);
    auto expected = p->bytes + remaining;
    for (unsigned i = 0; remaining; ++i) {
        auto n = remaining > MALUM_MALI_MAX_BO_BYTES ? MALUM_MALI_MAX_BO_BYTES : remaining;
        make_bo(ids[i % count], n);
        remaining -= n;
    }
    CHECK(p->bytes == expected);
    auto held = live;
    for (unsigned i = 0; i < count; ++i) {
        uint64_t out[3]{};
        CHECK(create_buffer(ids[i], p->task, false, 1, unmapped, out) == kIOReturnNoMemory);
        CHECK(live == held);
        accounting();
    }
}

static void quotas(unsigned ram) {
    boot(ram);
    auto total = kpi_max_mem / 3, half = total / 2;
    auto one = open_client();
    fill_to(&one, 1, half);
    auto single = live.bytes;
    close_vm(one);
    empty();

    uintptr_t ids[4];
    for (auto &id : ids)
        id = open_client();
    fill_to(ids, 4, half);
    CHECK(live.bytes < single + page && single < live.bytes + page);
    auto second = open_client(tasks + 1);
    // Ordinary allocations leave 1/64 for growth. Heap reservations can use that space.
    fill_to(&second, 1, total - total / 64 - vm(ids[0]).program->bytes);
    auto spare = half - vm(second).bytes;
    auto tail = half - vm(ids[0]).program->bytes;
    {
        platform::ScopedIoLock guard(vm_lock());
        CHECK(vm_try_reserve_bytes_locked(second, spare, true));
        CHECK(vm_try_reserve_bytes_locked(ids[0], tail, true));
        CHECK(vm(second).bytes == half && charged == 2 * half && charged <= total);
        CHECK(!vm_try_reserve_bytes_locked(ids[1], 1, true));
        vm_release_bytes_locked(ids[0], tail);
        CHECK(!vm_try_reserve_bytes_locked(second, 1, true));
        vm_release_bytes_locked(second, spare);
    }
    accounting();
    close_vm(second);
    for (auto id : ids)
        close_vm(id);
    empty();
}

static void scattered() {
    auto id = open_client();
    constexpr uint64_t block = MALUM_MALI_MAX_BO_BYTES;
    unsigned handles[gib / block];
    uint64_t physical[gib / block];
    for (unsigned i = 0; i < gib / block; ++i) {
        handles[i] = make_bo(id, block);
        physical[i] = vm(id).find(handles[i])->md->pa;
    }
    auto h = handles[0];
    auto start = segments;
    for (uint64_t i = 0; i < gib; i += block)
        CHECK(!map_bo(id, handles[i / block], base + i, block));
    auto held = live;
    auto published = changes, flushed = revocations;
    CHECK(map_bo(id, h, base + gib) == kIOReturnNoMemory);
    CHECK(!pte(id, base + gib) && !vm(id).bindings.stream(base + gib, 8));
    CHECK(segments - start == gib / page && published == changes && flushed == revocations && live == held);
    for (uint64_t i = 0; i < gib; i += 4096) {
        auto off = i % block;
        auto expected = physical[i / block] + 2 * (off / page) * page + off % page;
        CHECK((pte(id, base + i) & 0xfffffffff000ULL) == expected);
    }
    CHECK(!unmap(id) && !pte(id, base));
    CHECK(!map_bo(id, h, base + gib) && pte(id, base + gib));
    CHECK(!unmap(id, base + gib));
    for (uint64_t i = 0; i < gib; i += block) {
        auto skip = i ? 0 : page;
        CHECK(!unmap(id, base + i + skip, block - skip));
    }
    // A different VA must be able to reuse the flushed leaf pages.
    for (uint64_t i = 0; i < gib; i += block)
        CHECK(!map_bo(id, handles[i / block], base + gib + i, block));
    close_vm(id);
    empty();
}

static void rollback() {
    auto id = open_client();
    auto prior = make_bo(id), h = make_bo(id, 4 * page);
    CHECK(!map_bo(id, prior, base - page));
    auto old = pte(id, base - page);
    auto before = revocations;
    missing = 2 * page;
    CHECK(map_bo(id, h, base, 4 * page) == kIOReturnNoMemory);
    missing = UINT64_MAX;
    CHECK(revocations == before + 1 && old && pte(id, base - page) == old);
    CHECK(vm(id).bindings.stream(base - page, page) && !vm(id).bindings.stream(base, 8));
    for (uint64_t off = 0; off < 4 * page; off += 4096)
        CHECK(!pte(id, base + off));
    CHECK(!map_bo(id, h, base, 4 * page));
    CHECK(!unmap(id, base - page));
    close_vm(id);
    empty();
}

// While a stream runs, another thread can map. An unmap waits, and goes before the stream that waits as well.
static void threads() {
    static std::atomic<bool> unmapped_it, second_done;
    static IOReturn unmap_rc, second_rc;
    static std::thread first, second;
    unmapped_it = second_done = false;
    auto id = open_client();
    auto h = make_bo(id);
    CHECK(!map_bo(id, h));
    during_run = [](uintptr_t owner) {
        during_run = nullptr;
        const auto waits = [owner](unsigned n) { // until the thread is where it sleeps
            for (;;) {
                {
                    platform::ScopedIoLock guard(vm_lock());
                    if (vm(owner).exclusive == n) break;
                }
                std::this_thread::yield();
            }
        };
        first = std::thread([owner] {
            unmap_rc = unmap(owner);
            unmapped_it = true;
        });
        waits(1);
        second = std::thread([owner] {
            uint64_t seq = 0;
            uint32_t us = 0;
            second_rc = run_pinned_submit(owner, 0, {nullptr, 0, base, 8}, 1000, seq, us);
            second_done = true;
        });
        CHECK(!map_bo(owner, vm(owner).maps[0].bo_handle, base + page));
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        CHECK(!unmapped_it && !second_done && pte(owner, base));
    };
    uint64_t seq = 0;
    uint32_t us = 0;
    const auto before = executions;
    CHECK(!run_pinned_submit(id, 0, {nullptr, 0, base, 8}, 1000, seq, us));
    first.join();
    second.join();
    // The second stream found its memory gone, so the unmap was first. One stream ran.
    CHECK(!unmap_rc && !pte(id, base) && pte(id, base + page));
    CHECK(second_rc == kIOReturnBadArgument && executions == before + 1);
    // Streams of two threads don't meet either.
    CHECK(!map_bo(id, h));
    during_run = [](uintptr_t owner) {
        during_run = nullptr;
        second_done = false;
        second = std::thread([owner] {
            uint64_t s = 0;
            uint32_t t = 0;
            second_rc = run_pinned_submit(owner, 0, {nullptr, 0, base, 8}, 1000, s, t);
            second_done = true;
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        CHECK(!second_done);
    };
    CHECK(!run_pinned_submit(id, 0, {nullptr, 0, base, 8}, 1000, seq, us));
    second.join();
    CHECK(!second_rc && executions == before + 3);
    // None starts while a tiler heap is made, which drops the lock in between.
    {
        platform::ScopedIoLock guard(vm_lock());
        begin_exclusive_locked(id);
    }
    during_run = [](uintptr_t owner) { CHECK(!vm(owner).exclusive); };
    second = std::thread([id] {
        uint64_t s = 0;
        uint32_t t = 0;
        second_rc = run_pinned_submit(id, 0, {nullptr, 0, base, 8}, 1000, s, t);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    {
        platform::ScopedIoLock guard(vm_lock());
        end_exclusive_locked(id);
    }
    second.join();
    during_run = nullptr;
    CHECK(!second_rc && executions == before + 4);
    CHECK(!unmap(id) && !unmap(id, base + page));
    close_vm(id);
    empty();
}

static void submission() {
    auto id = open_client();
    auto h = make_bo(id);
    CHECK(!map_bo(id, h));
    JobPayload job{nullptr, 0, base, 8};
    uint64_t seq = 0;
    uint32_t us = 0;
    auto run = [&] { return run_pinned_submit(id, 0, job, 1000, seq, us); };
    during_run = [](uintptr_t owner) {
        {
            platform::ScopedIoLock guard(vm_lock());
            CHECK(vm(owner).active);
        }
        CHECK(!map_bo(owner, vm(owner).maps[0].bo_handle, base + page));
    };
    auto count = submit_count(), failed = fault_count();
    CHECK(!run() && seq == 1 && executions == 1 && pte(id, base + page));
    during_run = nullptr;
    lost_state = true;
    CHECK(run() == kIOReturnAborted && seq == 1 && executions == 1);
    CHECK(!run() && seq == 2 && executions == 2 && submit_count() == count + 2 && fault_count() == failed);
    lost_state = false;
    CHECK(!unmap(id) && !unmap(id, base + page));
    CHECK(run() == kIOReturnBadArgument);
    close_vm(id);
    empty();
}

static void open_errors() {
    auto *saved = vm_lock();
    lock = nullptr;
    CHECK(!open_vm(tasks));
    lock = saved;
    online = false;
    CHECK(!open_vm(tasks));
    online = true;
    capacity = 0;
    CHECK(!open_vm(tasks));
    capacity = 8;
    empty();
    for (auto f : {Fail::Vm, Fail::Tables, Fail::TableWire, Fail::TableSegment, Fail::TableCpu, Fail::Control,
                   Fail::ControlWire, Fail::ControlSegment, Fail::ControlCpu, Fail::Root, Fail::Ring,
                   Fail::Sync, Fail::Context}) {
        fail = f;
        CHECK(!open_vm(tasks));
        empty();
    }
    fail = Fail::None;
    // Exhaust the program directory independently of the scheduler's connection cap.
    for (auto &p : programs)
        p = {tasks + 1, 0, 1};
    CHECK(!open_vm(tasks));
    for (auto &p : programs)
        p = {};
    auto id = open_client();
    fill_to(&id, 1, memory_limit() / 2);
    CHECK(!open_vm(tasks));
    accounting();
    close_vm(id);
    empty();
}

static void buffer_errors() {
    auto id = open_client();
    uint64_t out[3]{};
    auto failed = [&](bool imported, IOReturn expected, uint64_t n = 1, unsigned flags = unmapped) {
        auto held = live;
        auto bytes = vm(id).bytes;
        CHECK(create_buffer(id, tasks, imported, n, flags, out) == expected);
        CHECK(live == held && vm(id).bytes == bytes);
        accounting();
    };
    failed(false, kIOReturnBadArgument, 0);
    failed(false, kIOReturnBadArgument, 1, ~0u);
    failed(false, kIOReturnBadArgument, MALUM_MALI_MAX_BO_BYTES + 1);
    failed(false, kIOReturnUnsupported, page, 0);
    failed(true, kIOReturnBadArgument, gib * 4);
    failed(true, kIOReturnBadArgument, 1, unmapped | MALUM_MALI_BO_EXEC);
    for (auto f : {Fail::Buffer, Fail::Cpu, Fail::Prepare}) {
        fail = f;
        failed(false, kIOReturnNoMemory);
    }
    for (auto f : {Fail::Lookup, Fail::Descriptor}) {
        fail = f;
        failed(true, kIOReturnNotFound);
    }
    fail = Fail::Cast;
    failed(true, kIOReturnUnsupported);
    fail = Fail::None;
    for (auto n : {0u, 1u, MALUM_MALI_MAX_BO_BYTES + kHostPageSize}) {
        surface_size = n;
        failed(true, kIOReturnUnsupported);
    }
    surface_size = page;
    direction = 0;
    failed(true, kIOReturnUnsupported);
    direction = kIODirectionInOut;
    for (auto f : {Fail::Prepare, Fail::Map, Fail::Alias}) {
        fail = f;
        failed(true, kIOReturnNoMemory);
    }
    fail = Fail::None;
    CHECK(!create_buffer(id, tasks, true, 1, unmapped, out));
    CHECK(live.aliases == 1 && live.surfaces == 1);
    CHECK(!free_buffer(id, out[0]));
    fill_to(&id, 1, memory_limit() / 2);
    failed(true, kIOReturnNoMemory);
    close_vm(id);
    empty();
    id = open_client();
    for (unsigned i = 0; i < max_bos; ++i)
        make_bo(id);
    failed(false, kIOReturnNoMemory);
    failed(true, kIOReturnNoMemory);
    // A slot whose buffer was freed while the program still had it mapped is found again, too.
    IOMemoryDescriptor *md = nullptr;
    IOOptionBits options{};
    const auto held = live;
    CHECK(!map_buffer(id, MALUM_MALI_BO_HANDLE_BASE + 5, &options, &md));
    CHECK(!free_buffer(id, MALUM_MALI_BO_HANDLE_BASE + 5));
    failed(false, kIOReturnNoMemory);
    kpi_OSObject_release(md);
    make_bo(id);
    CHECK(live == held);
    close_vm(id);
    empty();
    id = open_client();
    vm(id).next = UINT32_MAX;
    failed(false, kIOReturnNoMemory);
    failed(true, kIOReturnNoMemory);
    close_vm(id);
    empty();
}

int main() {
    boot(4);
    quarantine();
    deferred();
    for (unsigned ram : {4, 8, 16})
        quotas(ram);
    scattered();
    rollback();
    submission();
    scanout();
    threads();
    open_errors();
    buffer_errors();
}
