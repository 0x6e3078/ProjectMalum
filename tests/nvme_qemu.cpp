// SPDX-License-Identifier: MIT
/* The whole NVMe driver against QEMU's emulated drive, without an operating system: test_nvme_qemu.py builds this
 * and boots it on `-M virt` with eight CPUs, each of which is one thread. nvme_bcm2712.cpp and nvme_drive_code.hpp are
 * compiled as they are; only the kernel functions it calls and the Pi's PCIe registers are stand-ins.
 *
 * Every 512-byte unit on the disk says where it belongs and which write it came from, so data that is lost, old,
 * torn or in the wrong place shows. The scenarios are at the end of the file. What this can't show: the CPU's cache
 * (QEMU has none, see nvme_cache_driver.cpp), the Pi's PCIe and interrupt hardware, a host memory buffer, speed. */
#include "nvme_bcm2712.cpp"

using namespace malum;

extern "C" {
void *memcpy(void *dst, const void *src, size_t n) {
    auto *d = static_cast<uint8_t *>(dst);
    auto *s = static_cast<const uint8_t *>(src);
    while (n--)
        *d++ = *s++;
    return dst;
}
void *memset(void *dst, int v, size_t n) {
    auto *d = static_cast<uint8_t *>(dst);
    while (n--)
        *d++ = static_cast<uint8_t>(v);
    return dst;
}
}

namespace {

/* ---- The machine: QEMU virt with highmem-ecam=off ---- */
constexpr uint64_t kGicd = 0x08000000u, kGicc = 0x08010000u, kUart = 0x09000000u;
constexpr uint64_t kBar = 0x10000000u, kEcamDrive = 0x3f000000u + (1u << 15); /* slot 1 */
constexpr uint32_t kTimerIrq = 27u, kCpus = 8u;
constexpr uint64_t kGiB = 1ULL << 30;
/* The driver sets bit 36 in every address it gives the drive, as the Pi's PCIe window wants. RAM for the drive
 * is therefore at 65 GiB, and the "physical" addresses that the driver sees lack that bit. */
constexpr uint64_t kWindow = 1ULL << 36, kRam = kWindow + kGiB, kRamBytes = 2u * kGiB;
constexpr uint64_t kCombined = 128u * kGiB,
                   kDevice = 256u * kGiB; /* added: the same RAM mapped another way */
constexpr uint64_t kBuffers = 384u * kGiB, kBufferBytes = 8u << 20; /* one per CPU, pages in no order */
constexpr uint64_t kBarMapped = 448u * kGiB; /* the driver's view of BAR0, page by page */
constexpr uint32_t kPage = 4096u;

/* Set by the command line (-device loader). */
struct Config {
    uint32_t scenario, rounds, seed, pollers, irq, start;
};
const volatile Config &g_config = *reinterpret_cast<const volatile Config *>(0x4f000000u);

inline uint32_t reg(uint64_t at) {
    return *reinterpret_cast<volatile uint32_t *>(at);
}
inline void reg(uint64_t at, uint32_t v) {
    *reinterpret_cast<volatile uint32_t *>(at) = v;
}
inline uint64_t ticks() {
    uint64_t t;
    __asm__ volatile("isb\nmrs %0, cntvct_el0" : "=r"(t));
    return t;
}
inline uint64_t hertz() {
    uint64_t f;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(f));
    return f;
}
inline uint32_t cpu() {
    uint64_t i;
    __asm__ volatile("mrs %0, tpidr_el1" : "=r"(i));
    return static_cast<uint32_t>(i);
}
inline bool interrupts(bool on) {
    uint64_t daif;
    __asm__ volatile("mrs %0, daif" : "=r"(daif));
    if (on)
        __asm__ volatile("msr daifclr, #2\nisb" ::: "memory");
    else
        __asm__ volatile("msr daifset, #2" ::: "memory");
    return (daif & 0x80u) == 0u;
}

/* Until an interrupt or the deadline; call with interrupts off. */
void idle(uint64_t deadline) {
    __asm__ volatile("msr cntv_cval_el0, %0\nmsr cntv_ctl_el0, %1\nisb\nwfi" ::"r"(deadline), "r"(1ULL)
                     : "memory");
    interrupts(true);
    interrupts(false);
}

struct Spin {
    uint32_t held;
    bool was_on;
    void lock() {
        const bool on = interrupts(false);
        while (__atomic_exchange_n(&held, 1u, __ATOMIC_ACQUIRE))
            __asm__ volatile("wfe");
        was_on = on;
    }
    void unlock() {
        const bool on = was_on;
        __atomic_store_n(&held, 0u, __ATOMIC_RELEASE);
        __asm__ volatile("sev");
        if (on) interrupts(true);
    }
};

[[noreturn]] void leave(uint64_t code) {
    static uint64_t args[2];
    args[0] = 0x20026u; /* ADP_Stopped_ApplicationExit */
    args[1] = code;
    register uint64_t x0 __asm__("x0") = 0x20u; /* SYS_EXIT_EXTENDED */
    register uint64_t x1 __asm__("x1") = reinterpret_cast<uint64_t>(args);
    __asm__ volatile("hlt #0xf000" ::"r"(x0), "r"(x1) : "memory");
    for (;;) {
    }
}

uint32_t g_failures;
#define CHECK(cond, ...)                                                                                     \
    do {                                                                                                     \
        if (!(cond) && __atomic_fetch_add(&g_failures, 1u, __ATOMIC_RELAXED) < 10u)                          \
            klog("FAIL line %d: %s (%llu, %llu, %llu)\n", __LINE__, #cond, ##__VA_ARGS__);                   \
    } while (0)
#define FAIL0 0ULL, 0ULL, 0ULL

/* ---- Threads: each CPU is one ---- */
struct Thread {
    void *event;
    uint64_t deadline;
    bool waiting, awake;
} g_threads[kCpus];
Spin g_wait_lock;

/* ---- Memory descriptors ---- */
enum class Kind : uint32_t { None, General, Sub, Other, Map, Node, kKinds };
struct Object {
    void *const *vtable;
    Kind kind;
    int32_t refs, prepared, maps;
    uint32_t direction, size_class;
    uint8_t *bytes;   /* the kernel's address, contiguous */
    uint64_t length;  /* as asked for */
    uint64_t address; /* of an allocation: the cached mapping */
    Object *of;       /* a map's descriptor */
};
Object g_objects[1024];
Spin g_heap_lock;
constexpr uint32_t kClasses = 13u, kFreePerClass = 512u;
constexpr uint64_t kFreed = 0xddddddddddddddddULL;
uint64_t g_free[kClasses][kFreePerClass];
uint32_t g_free_count[kClasses];
uint64_t g_heap = kRam + kCpus * kBufferBytes, g_small = 0x60000000u;
int32_t g_live;

uint64_t segment(Object *o, uint64_t offset, uint64_t *length, uint32_t options);
/* One per kind, as each of the kernel's classes has its own: the driver knows a class by this address. */
void *g_vtables[uint32_t(Kind::kKinds)][256];
void *const *vtable_of(Kind kind) {
    return g_vtables[uint32_t(kind)];
}

void check_freed(uint64_t at, uint32_t size_class) {
    const auto *p = reinterpret_cast<const uint64_t *>(at);
    for (uint64_t i = 0; i < (uint64_t(kPage) << size_class) / 8u; ++i) {
        if (p[i] == kFreed) continue;
        CHECK(!"the drive wrote to memory after it was freed", at, i * 8u, p[i]);
        return;
    }
}
void fill(void *at, uint64_t v, uint64_t bytes) {
    for (uint64_t i = 0; i < bytes / 8u; ++i)
        static_cast<uint64_t *>(at)[i] = v;
}

Object *new_object(Kind kind) {
    for (auto &o : g_objects) {
        if (o.kind != Kind::None) continue;
        o = Object{};
        o.vtable = vtable_of(kind);
        o.kind = kind;
        o.refs = 1;
        ++g_live;
        return &o;
    }
    return nullptr;
}

/* The physical address, without the window's bit. */
uint64_t physical(uint64_t va) {
    uint64_t par;
    const bool on = interrupts(false);
    __asm__ volatile("at s1e1r, %1\nisb\nmrs %0, par_el1" : "=r"(par) : "r"(va));
    if (on) interrupts(true);
    CHECK(!(par & 1u), va, par, 0ULL);
    return ((par & 0xfffffff000ULL) | (va & 0xfffu)) & ~kWindow;
}
uint64_t segment(Object *o, uint64_t offset, uint64_t *length, uint32_t options) {
    CHECK(o->kind == Kind::General || (o->kind == Kind::Sub && (options & 0x800u)), uint64_t(o->kind),
          options, 0ULL);
    *length = 0u;
    if (offset >= o->length) return 0u;
    const uint64_t va = reinterpret_cast<uint64_t>(o->bytes) + offset, pa = physical(va);
    uint64_t n = kPage - va % kPage;
    while (n < o->length - offset && physical(va + n) == pa + n)
        n += kPage;
    *length = n < o->length - offset ? n : o->length - offset;
    return pa;
}
uint64_t load(const void *p) {
    uint64_t v;
    __asm__ volatile("ldr %0, [%1]" : "=r"(v) : "r"(p) : "memory");
    return v;
}
void store(void *p, uint64_t v) {
    __asm__ volatile("str %0, [%1]" ::"r"(v), "r"(p) : "memory");
}
void copy(void *dst, const void *src, uint64_t n) { /* n is a multiple of 8, the addresses may be anything */
    for (uint64_t i = 0; i < n; i += 8u)
        store(static_cast<uint8_t *>(dst) + i, load(static_cast<const uint8_t *>(src) + i));
}

/* The registers of the Pi's PCIe controller and MIP1. The link is up; nothing else matters. */
alignas(16384) uint8_t g_registers[0x40000];
constexpr uint64_t kRegisters = 0x1000100000ULL;
constexpr uint32_t kLink = 0x10000u + platform::kPcieMiscPcieStatus;

struct {
    IOInterruptHandlerFn handler;
    void *context;
    uint64_t taken;
} g_line;
bool g_print_lock;
bool g_stubborn; /* the drive keeps its access to memory, whatever the driver writes */

} // namespace

/* ---- What the driver calls ---- */
namespace malum::led {
uint32_t io_seq;
uint32_t io_active;
} // namespace malum::led
namespace malum::pcie {
bool bring_up_pcie1(MmioRegion &, uint8_t) noexcept {
    return false;
}
uint32_t ep_rd32(MmioRegion &, uint16_t off) noexcept {
    return reg(kEcamDrive + (off & 0xffcu));
}
void ep_wr32(MmioRegion &, uint16_t off, uint32_t v) noexcept {
    if (off == 4u && __atomic_load_n(&g_stubborn, __ATOMIC_ACQUIRE)) v |= reg(kEcamDrive + 4u) & 4u;
    reg(kEcamDrive + (off & 0xffcu), v);
}
/* Packet sizes are between the Pi's controller and the drive. QEMU has neither, so nothing is tuned. */
bool tune_pcie1_link(MmioRegion &, LinkTuning &) noexcept {
    return true;
}
} // namespace malum::pcie
namespace malum::bootdev {
uint32_t pcie1_link_speed() noexcept {
    return 0u;
}
bool pcie1_msi() noexcept {
    return true;
}
bool entry_is_recorded_root(const uint8_t *) noexcept {
    return false;
}
} // namespace malum::bootdev

extern "C" {
void malum_darwin_iolog_tramp(const char *f, const uint64_t *args, size_t) {
    const bool on = interrupts(false);
    while (__atomic_exchange_n(&g_print_lock, true, __ATOMIC_ACQUIRE))
        __asm__ volatile("yield");
    auto put = [](char c) { reg(kUart, static_cast<uint8_t>(c)); };
    for (; *f; ++f) {
        if (*f != '%') {
            put(*f);
            continue;
        }
        uint32_t width = 0u, longs = 0u;
        while (*++f >= '0' && *f <= '9')
            width = width * 10u + static_cast<uint32_t>(*f - '0');
        for (; *f == 'l'; ++f)
            ++longs;
        if (*f == '%') {
            put('%');
            continue;
        }
        uint64_t v = *args++;
        if (*f == 's') {
            for (auto *s = reinterpret_cast<const char *>(v); *s; ++s)
                put(*s);
            continue;
        }
        if (!longs) v &= 0xffffffffu;
        const uint32_t base = *f == 'x' ? 16u : 10u;
        char digits[24];
        uint32_t n = 0u;
        do {
            digits[n++] = "0123456789abcdef"[v % base];
            v /= base;
        } while (v || n < width);
        while (n)
            put(digits[--n]);
    }
    __atomic_store_n(&g_print_lock, false, __ATOMIC_RELEASE);
    if (on) interrupts(true);
}

void kpi_clock_get_uptime(uint64_t *out) {
    *out = ticks();
}
void kpi_absolutetime_to_nanoseconds(uint64_t t, uint64_t *ns) {
    const uint64_t f = hertz();
    *ns = t / f * 1000000000u + t % f * 1000000000u / f;
}
void kpi_nanoseconds_to_absolutetime(uint64_t ns, uint64_t *t) {
    const uint64_t f = hertz();
    *t = ns / 1000000000u * f + ns % 1000000000u * f / 1000000000u;
}
bool kpi_ml_set_interrupts_enabled(bool on) {
    return interrupts(on);
}
/* How often a wait for CSTS.RDY, the driver's only one in steps of 100 us, looked again. CPU 0 has its own waits. */
uint32_t g_looks;
void kpi_IODelay(unsigned us) {
    if (us == 100u && cpu() != 0u) __atomic_add_fetch(&g_looks, 1u, __ATOMIC_ACQ_REL);
    const uint64_t end = ticks() + us * (hertz() / 1000000u);
    while (ticks() < end) {
        if (us < 50u) continue;
        const bool on = interrupts(false);
        idle(end);
        if (on) interrupts(true);
    }
}

/* The one thread that the driver starts. The last CPU runs it, see cpu_main(). */
struct {
    IOThreadFunc run;
    void *arg;
    uint32_t started, panics;
    uint64_t panic_us;
    int going_down; /* what reboot(2) sets first */
} g_kernel;
void *kpi_IOCreateThread(IOThreadFunc run, void *arg) {
    g_kernel.arg = arg;
    ++g_kernel.started;
    __atomic_store_n(&g_kernel.run, run, __ATOMIC_RELEASE);
    return &g_kernel;
}
void kpi_IOExitThread() {
    for (;;)
        __asm__ volatile("wfi");
}
void kpi_IOSleep(unsigned ms) {
    const uint64_t start = now_usec();
    while (now_usec() - start < ms * 1000ull)
        kpi_IODelay(1000u);
}
int kpi_get_system_inshutdown() {
    return __atomic_load_n(&g_kernel.going_down, __ATOMIC_ACQUIRE);
}
void kpi_panic(const char *text, ...);

int kpi_assert_wait_deadline(void *event, uint32_t, uint64_t deadline) {
    Thread &t = g_threads[cpu()];
    g_wait_lock.lock();
    CHECK(!t.waiting, FAIL0);
    t = {event, deadline, true, false};
    g_wait_lock.unlock();
    return kThreadWaiting;
}
int kpi_thread_block(void (*)(void *, int)) {
    Thread &t = g_threads[cpu()];
    CHECK(interrupts(false), FAIL0); /* blocking with interrupts off would be a panic */
    for (;;) {
        g_wait_lock.lock();
        const bool awake = t.awake, late = ticks() >= t.deadline;
        if (awake || late) t.waiting = t.awake = false;
        g_wait_lock.unlock();
        if (awake || late) {
            interrupts(true);
            return awake ? kThreadAwakened : kThreadTimedOut;
        }
        idle(t.deadline);
    }
}
int kpi_thread_wakeup_prim(void *event, bool one, int) {
    g_wait_lock.lock();
    for (uint32_t i = 0; i < kCpus; ++i) {
        Thread &t = g_threads[i];
        if (!t.waiting || t.awake || t.event != event) continue;
        t.awake = true;
        reg(kGicd + 0xf00u, 1u << (16u + i));
        if (one) break;
    }
    g_wait_lock.unlock();
    return 0;
}

struct Lock {
    uint32_t held, owner;
} g_locks[8];
uint32_t g_locks_used;
IOLock *kpi_IOLockAlloc() {
    g_locks[g_locks_used].owner =
        ~0u; /* 0 is a CPU: it would find itself in a lock that another one just took */
    return reinterpret_cast<IOLock *>(&g_locks[g_locks_used++]);
}
void kpi_IOLockFree(IOLock *) {}
void kpi_IOLockLock(IOLock *lock) {
    auto &l = *reinterpret_cast<Lock *>(lock);
    CHECK(!l.held || l.owner != cpu(), FAIL0);
    for (uint32_t tries = 0u; __atomic_exchange_n(&l.held, 1u, __ATOMIC_ACQUIRE); ++tries) {
        if (tries < 100u) {
            __asm__ volatile("yield");
            continue;
        }
        CHECK(interrupts(false), FAIL0);
        idle(ticks() + hertz() / 50000u);
        interrupts(true);
    }
    l.owner = cpu();
}
void kpi_IOLockUnlock(IOLock *lock) {
    auto &l = *reinterpret_cast<Lock *>(lock);
    CHECK(l.held && l.owner == cpu(), FAIL0);
    l.owner = ~0u;
    __atomic_store_n(&l.held, 0u, __ATOMIC_RELEASE);
}
/* No lock may be held and interrupts have to be on: the thread's own CPU, and not the one that lost the drive. */
void kpi_panic(const char *text, ...) {
    klog("panic: %s\n", text);
    CHECK(cpu() == kCpus - 1u && interrupts(true), cpu(), 0ULL, 0ULL);
    for (const Lock &l : g_locks)
        CHECK(!l.held || l.owner != cpu(), FAIL0);
    if (g_failures) leave(1u); /* with the driver's lock held, nobody else would get to the end */
    g_kernel.panic_us = now_usec();
    __atomic_add_fetch(&g_kernel.panics, 1u, __ATOMIC_ACQ_REL);
    kpi_IOExitThread();
    __builtin_unreachable();
}
IOSimpleLock *kpi_IOSimpleLockAlloc() {
    return reinterpret_cast<IOSimpleLock *>(&g_locks[g_locks_used++]);
}
void kpi_IOSimpleLockLock(IOSimpleLock *lock) {
    while (__atomic_exchange_n(&reinterpret_cast<Lock *>(lock)->held, 1u, __ATOMIC_ACQUIRE))
        __asm__ volatile("yield");
}
void kpi_IOSimpleLockUnlock(IOSimpleLock *lock) {
    __atomic_store_n(&reinterpret_cast<Lock *>(lock)->held, 0u, __ATOMIC_RELEASE);
}

void *kpi_IOMallocData(size_t size) {
    return reinterpret_cast<void *>(__atomic_fetch_add(&g_small, (size + 63u) & ~63ULL, __ATOMIC_RELAXED));
}
void kpi_IOFreeData(void *, size_t) {}
uintptr_t kpi_ml_io_map(uint64_t pa, uint64_t size) {
    if (pa >= platform::kPcie1MemBase) return kBarMapped + (pa - platform::kPcie1MemBase);
    if (pa >= kRegisters && pa + size <= kRegisters + sizeof(g_registers))
        return reinterpret_cast<uintptr_t>(g_registers) + (pa - kRegisters);
    CHECK(pa >= kGiB && pa + size <= kGiB + kRamBytes, pa, size, 0ULL);
    return (pa | kWindow) + kDevice;
}
/* The kernel's own mapping of RAM. */
uintptr_t kpi_ml_static_ptovirt(uint64_t pa) {
    CHECK(pa >= kGiB && pa < kGiB + kRamBytes, pa, 0ULL, 0ULL);
    return pa | kWindow;
}
uint32_t g_properties;
bool kpi_IORegistryEntry_setPropU64(void *, const char *name, uint64_t, unsigned int) {
    g_properties += name[0] == 'S'; /* SMART... */
    return true;
}
/* The doorbells, mapped for posted writes. The emulated drive can't tell the difference. */
uintptr_t kpi_io_map(uint64_t pa, uint64_t size, uint32_t, uint32_t, uint32_t) {
    return kpi_ml_io_map(pa, size);
}

IOBufferMemoryDescriptor *kpi_IOBufferMemoryDescriptor_withOptions(IOOptionBits options, size_t capacity,
                                                                   size_t) {
    uint32_t c = 0u;
    while ((uint64_t(kPage) << c) < capacity)
        ++c;
    if (c >= kClasses) return nullptr;
    const uint64_t bytes = uint64_t(kPage) << c;
    g_heap_lock.lock();
    Object *o = new_object(Kind::General);
    if (o) {
        if (g_free_count[c]) {
            o->address = g_free[c][--g_free_count[c]];
        } else {
            o->address = (g_heap + bytes - 1u) & ~(bytes - 1u);
            g_heap = o->address + bytes;
            fill(reinterpret_cast<void *>(o->address), kFreed, bytes);
        }
    }
    g_heap_lock.unlock();
    if (!o) return nullptr;
    check_freed(o->address, c);
    fill(reinterpret_cast<void *>(o->address), 0xa5a5a5a5a5a5a5a5ULL, bytes); /* new memory isn't zero */
    o->size_class = c;
    o->direction = options & 3u;
    o->length = capacity;
    o->bytes = reinterpret_cast<uint8_t *>(o->address + (options & kIOMapWriteCombineCache ? kCombined : 0u));
    return reinterpret_cast<IOBufferMemoryDescriptor *>(o);
}
void *kpi_IOBufferMemoryDescriptor_getBytesNoCopy(IOBufferMemoryDescriptor *md) {
    return reinterpret_cast<Object *>(md)->bytes;
}
IOReturn kpi_IOGeneralMemoryDescriptor_prepare(IOMemoryDescriptor *md, IODirection) {
    __atomic_add_fetch(&reinterpret_cast<Object *>(md)->prepared, 1, __ATOMIC_RELAXED);
    return kIOReturnSuccess;
}
IOReturn kpi_IOGeneralMemoryDescriptor_complete(IOMemoryDescriptor *md, IODirection) {
    CHECK(__atomic_sub_fetch(&reinterpret_cast<Object *>(md)->prepared, 1, __ATOMIC_RELAXED) >= 0, FAIL0);
    return kIOReturnSuccess;
}
uint64_t kpi_IOGeneralMemoryDescriptor_getPhysicalSegment(IOMemoryDescriptor *md, IOByteCount offset,
                                                          IOByteCount *length, IOOptionBits options) {
    return segment(reinterpret_cast<Object *>(md), offset, length, options);
}
IODirection kpi_IOMemoryDescriptor_getDirection(const IOMemoryDescriptor *md) {
    return reinterpret_cast<const Object *>(md)->direction;
}
IOByteCount kpi_IOMemoryDescriptor_getLength(const IOMemoryDescriptor *md) {
    return reinterpret_cast<const Object *>(md)->length;
}
IOByteCount kpi_IOMemoryDescriptor_readBytes(IOMemoryDescriptor *md, IOByteCount offset, void *out,
                                             IOByteCount n) {
    copy(out, reinterpret_cast<Object *>(md)->bytes + offset, n);
    return n;
}
IOByteCount kpi_IOMemoryDescriptor_writeBytes(IOMemoryDescriptor *md, IOByteCount offset, const void *in,
                                              IOByteCount n) {
    copy(reinterpret_cast<Object *>(md)->bytes + offset, in, n);
    return n;
}
IOMemoryMap *kpi_IOMemoryDescriptor_map(IOMemoryDescriptor *md, IOOptionBits) {
    auto *of = reinterpret_cast<Object *>(md);
    g_heap_lock.lock();
    Object *map = new_object(Kind::Map);
    if (map) {
        map->of = of;
        ++of->maps;
        ++of->refs;
    }
    g_heap_lock.unlock();
    return reinterpret_cast<IOMemoryMap *>(map);
}
uintptr_t kpi_IOMemoryMap_getVirtualAddress(IOMemoryMap *map) {
    return reinterpret_cast<uintptr_t>(reinterpret_cast<Object *>(map)->of->bytes);
}
const OSObject *kpi_OSMetaClassBase_metaCast(const OSObject *self, const char *name) {
    const Kind kind = reinterpret_cast<const Object *>(self)->kind;
    const char *is = kind == Kind::General ? "IOGeneralMemoryDescriptor"
                     : kind == Kind::Sub   ? "IOSubMemoryDescriptor"
                     : kind == Kind::Node  ? "IOService"
                                           : "";
    while (*is && *is == *name)
        ++is, ++name;
    return *is == *name ? self : nullptr;
}
void kpi_OSObject_release(const OSObject *self) {
    auto *o = const_cast<Object *>(reinterpret_cast<const Object *>(self));
    while (o) {
        Object *next = nullptr;
        bool freed = false;
        g_heap_lock.lock();
        CHECK(o->kind != Kind::None && o->refs > 0, FAIL0);
        if (--o->refs == 0) {
            if (o->kind == Kind::Map) {
                next = o->of;
                --next->maps;
            }
            freed = o->address != 0u;
            if (!freed) {
                o->kind = Kind::None;
                --g_live;
            }
        }
        g_heap_lock.unlock();
        if (freed) {
            CHECK(!o->prepared && !o->maps, FAIL0);
            fill(reinterpret_cast<void *>(o->address), kFreed, uint64_t(kPage) << o->size_class);
            g_heap_lock.lock();
            if (g_free_count[o->size_class] < kFreePerClass)
                g_free[o->size_class][g_free_count[o->size_class]++] = o->address;
            o->kind = Kind::None;
            --g_live;
            g_heap_lock.unlock();
        }
        o = next;
    }
}

int kpi_PE_parse_boot_argn(const char *name, void *out, int) {
    auto is = [&](const char *s) {
        const char *n = name;
        while (*s && *s == *n)
            ++s, ++n;
        return *s == *n;
    };
    const uint32_t v = is("malum_nvme_irq") ? g_config.irq : is("malum_nvme_pollers") ? g_config.pollers : 0u;
    if (v) *static_cast<uint32_t *>(out) = v;
    return v != 0u;
}
IORegistryEntry *kpi_IOBSDRegistryEntryForDeviceTree(const char *) {
    static Object node{vtable_of(Kind::Node), Kind::Node, 1, 0, 0, 0u, 0u, nullptr, 0u, 0u, nullptr};
    return reinterpret_cast<IORegistryEntry *>(&node);
}
IOReturn kpi_IOService_registerInterrupt(IOService *, int, OSObject *, IOInterruptHandlerFn handler,
                                         void *context) {
    g_line.handler = handler;
    g_line.context = context;
    return kIOReturnSuccess;
}
IOReturn kpi_IOService_enableInterrupt(IOService *, int) {
    constexpr uint32_t n = rp1::msi::nvmeVector;
    reg(kGicd + 0xc00u + n / 16u * 4u, reg(kGicd + 0xc00u + n / 16u * 4u) | 2u << (n % 16u * 2u)); /* edge */
    *reinterpret_cast<volatile uint8_t *>(kGicd + 0x800u + n) = 1u; /* to CPU 0 */
    reg(kGicd + 0x100u + n / 32u * 4u, 1u << (n % 32u));
    return kIOReturnSuccess;
}
IOReturn kpi_IOService_disableInterrupt(IOService *, int) {
    constexpr uint32_t n = rp1::msi::nvmeVector;
    reg(kGicd + 0x180u + n / 32u * 4u, 1u << (n % 32u));
    return kIOReturnSuccess;
}
IOReturn kpi_IOService_unregisterInterrupt(IOService *, int) {
    return kIOReturnSuccess;
}

/* register_nvme() then publishes the disk to IOKit, which isn't part of this. The driver is online by then. */
extern const uint64_t kpi_vtable_OSMetaClass[1024];
extern const uint64_t kpi_vtable_IOService[4096];
extern const uint64_t kpi_vtable_IOBlockStorageDevice[4096];
const uint64_t kpi_vtable_OSMetaClass[1024] = {};
const uint64_t kpi_vtable_IOService[4096] = {};
const uint64_t kpi_vtable_IOBlockStorageDevice[4096] = {};
void *kpi_OSMetaClass_preModLoad(const char *) {
    return nullptr;
}
void kpi_OSMetaClass_ctor(OSMetaClass *, const char *, const OSMetaClass *, unsigned) {}
void kpi_OSMetaClass_instanceConstructed(const OSMetaClass *) {}
void kpi_IOService_ctor(IOService *, const OSMetaClass *) {}
bool kpi_IOService_init(IOService *, OSDictionary *) {
    return false;
}

/* ---- Exceptions ---- */
void on_interrupt() {
    const uint32_t iar = reg(kGicc + 0xcu), id = iar & 0x3ffu;
    if (id == kTimerIrq) __asm__ volatile("msr cntv_ctl_el0, %0\nisb" ::"r"(2ULL));
    if (id == rp1::msi::nvmeVector) {
        ++g_line.taken;
        g_line.handler(nullptr, g_line.context, nullptr, 0);
    }
    if (id < 1020u) reg(kGicc + 0x10u, iar);
}
void on_fault() {
    uint64_t esr, elr, far;
    __asm__ volatile("mrs %0, esr_el1\nmrs %1, elr_el1\nmrs %2, far_el1" : "=r"(esr), "=r"(elr), "=r"(far));
    __atomic_store_n(&g_print_lock, false, __ATOMIC_RELEASE);
    klog("FAIL: exception on CPU %u: ESR %llx ELR %llx FAR %llx\n", cpu(), esr, elr, far);
    leave(2u);
}

/* ---- Page tables: 1 GiB blocks, and 4 KiB pages for the request buffers ---- */
alignas(4096) uint64_t g_l1[512], g_l2[512], g_l3[kCpus * 4u][512], g_bar_l2[512], g_bar_l3[512];
alignas(4096) uint8_t g_nowhere[4096];
alignas(4096) uint32_t g_pretended[1024]; /* what the driver sees as the drive's registers in Slow */
uint32_t g_shuffle[kCpus * kBufferBytes / kPage];
constexpr uint64_t kPagesOfBuffers = sizeof(g_shuffle) / 4u;

void build_tables() {
    constexpr uint64_t normal = 0x701u | 1u << 2, combined = 0x701u | 2u << 2, device = 0x401u | 3ULL << 53;
    g_l1[0] = device;
    g_l1[1] = kGiB | normal;
    for (uint64_t i = 0; i < kRamBytes / kGiB; ++i) {
        const uint64_t pa = kRam + i * kGiB;
        g_l1[pa / kGiB] = pa | normal;
        g_l1[(pa + kCombined) / kGiB] = pa | combined;
        g_l1[(pa + kDevice) / kGiB] = pa | device;
    }
    /* Half of the CPUs get single pages in any order, the others runs of eight. */
    uint64_t random = 88172645463325252ULL + g_config.seed;
    for (uint32_t i = 0; i < kPagesOfBuffers; ++i)
        g_shuffle[i] = i;
    auto shuffle = [&](uint32_t from, uint32_t units, uint32_t run) {
        for (uint32_t i = units - 1u; i; --i) {
            random ^= random << 13;
            random ^= random >> 7;
            random ^= random << 17;
            const auto j = static_cast<uint32_t>(random % (i + 1u));
            for (uint32_t k = 0; k < run; ++k) {
                const uint32_t a = from + i * run + k, b = from + j * run + k, was = g_shuffle[a];
                g_shuffle[a] = g_shuffle[b];
                g_shuffle[b] = was;
            }
        }
    };
    shuffle(0u, kPagesOfBuffers / 2u, 1u);
    shuffle(kPagesOfBuffers / 2u, kPagesOfBuffers / 16u, 8u);
    g_l1[kBuffers / kGiB] = reinterpret_cast<uint64_t>(g_l2) | 3u;
    for (uint32_t i = 0; i < kPagesOfBuffers; ++i) {
        g_l2[i / 512u] = reinterpret_cast<uint64_t>(g_l3[i / 512u]) | 3u;
        g_l3[i / 512u][i % 512u] = (kRam + uint64_t(g_shuffle[i]) * kPage) | normal | 2u;
    }
    g_l1[kBarMapped / kGiB] = reinterpret_cast<uint64_t>(g_bar_l2) | 3u;
    g_bar_l2[0] = reinterpret_cast<uint64_t>(g_bar_l3) | 3u;
    for (uint32_t i = 0; i < malum::nvme::kBar0Bytes / kPage; ++i)
        g_bar_l3[i] = (kBar + i * kPage) | device | 2u;
    __asm__ volatile("dsb sy");
}
alignas(16) uint8_t g_stacks[kCpus][65536];
void cpu_main(uint64_t index);
void secondary();
}

__asm__(R"(
.section .text.boot, "ax"
.global _start
_start:
    mov x19, #0
    b 1f
.global secondary
secondary:
    mov x19, x0
1:  mov x0, #(1 << 31)
    msr hcr_el2, x0
    adrp x0, el2_vectors
    add x0, x0, :lo12:el2_vectors
    msr vbar_el2, x0
    mov x0, #3
    msr cnthctl_el2, x0
    msr cntvoff_el2, xzr
    mrs x0, midr_el1
    msr vpidr_el2, x0
    mrs x0, mpidr_el1
    msr vmpidr_el2, x0
    mov x0, #0x3c5
    msr spsr_el2, x0
    adr x0, 2f
    msr elr_el2, x0
    isb
    eret
2:  msr tpidr_el1, x19
    adrp x0, g_stacks
    add x0, x0, :lo12:g_stacks
    add x1, x19, #1
    add x0, x0, x1, lsl #16
    mov sp, x0
    adrp x0, el1_vectors
    add x0, x0, :lo12:el1_vectors
    msr vbar_el1, x0
    cbnz x19, 3f
    bl build_tables
3:  ldr x0, =0x44ff00
    msr mair_el1, x0
    ldr x0, =0x200803519
    msr tcr_el1, x0
    adrp x0, g_l1
    msr ttbr0_el1, x0
    isb
    tlbi vmalle1
    dsb sy
    ldr x0, =0x30d01805
    msr sctlr_el1, x0
    isb
    mov x0, x19
    bl cpu_main
4:  wfi
    b 4b

.balign 2048
el2_vectors:
.rept 8
    b .
    .balign 128
.endr
    msr tpidr_el2, x1          /* hvc: the Pi's EL2 says that it relays the interrupt */
    mrs x1, esr_el2
    lsr x1, x1, #26
    cmp x1, #0x16
    b.ne .
    mov x0, #0
    mrs x1, tpidr_el2
    eret
.balign 2048
el1_vectors:
.rept 4
    b on_fault
    .balign 128
.endr
    b on_fault
    .balign 128
    sub sp, sp, #176
    stp x0, x1, [sp]
    stp x2, x3, [sp, #16]
    stp x4, x5, [sp, #32]
    stp x6, x7, [sp, #48]
    stp x8, x9, [sp, #64]
    stp x10, x11, [sp, #80]
    stp x12, x13, [sp, #96]
    stp x14, x15, [sp, #112]
    stp x16, x17, [sp, #128]
    stp x29, x30, [sp, #144]
    b 5f
    .balign 128
.rept 10
    b on_fault
    .balign 128
.endr
5:  bl on_interrupt
    ldp x0, x1, [sp]
    ldp x2, x3, [sp, #16]
    ldp x4, x5, [sp, #32]
    ldp x6, x7, [sp, #48]
    ldp x8, x9, [sp, #64]
    ldp x10, x11, [sp, #80]
    ldp x12, x13, [sp, #96]
    ldp x14, x15, [sp, #112]
    ldp x16, x17, [sp, #128]
    ldp x29, x30, [sp, #144]
    add sp, sp, #176
    eret
.text
)");

namespace {
using namespace malum::nvme;

/* ---- The disk's contents. test_nvme_qemu.py has the same formula. Generation 0: never written, all zero ---- */
constexpr uint32_t kUnit = 512u, kUnits = kBufferBytes / kUnit;
constexpr uint64_t kFirst = 1u << 20, kTables = 128u << 20; /* in bytes; every CPU has 8 MiB of the disk */
constexpr uint64_t kGuard = 0x6b6b6b6b6b6b6b6bULL;

uint64_t word(uint64_t unit, uint64_t generation, uint64_t i) {
    if (!generation) return 0u;
    if (i == 0u) return unit;
    if (i == 1u) return generation;
    return (unit * 0x9e3779b97f4a7c15ULL ^ generation * 0xc2b2ae3d27d4eb4fULL ^ i * 0x165667b19e3779f9ULL) *
           0xd6e8feb86659fd93ULL;
}

alignas(4096) uint32_t g_expected[kCpus][kUnits]; /* the generation of each unit */
enum Counter { Reads, Writes, Flushes, Trims, Trimmed, Failed, Torn, kCounters };
struct {
    uint64_t n[kCounters];
    uint64_t random, slowest_us;
    uint32_t generation;
    bool stop;
} g_worker[kCpus];
uint32_t g_done, g_go;

/* ---- Scenarios ---- */
enum : uint32_t {
    Mixed = 1u,    /* every CPU reads, writes, flushes and trims its part of the disk */
    Hiccup = 2u,   /* the same while the drive loses commands four times: resets, retries, whole data */
    Dead = 3u,     /* it stops answering for good: every request ends, the driver goes offline */
    Gone = 4u,     /* it disappears from the bus */
    Again = 5u,    /* after a restart, everything Mixed wrote is there */
    Bad = 6u,      /* one unit can't be read, another only at the second try */
    Silent = 7u,   /* the same as Dead, but it doesn't say that something is wrong */
    Stubborn = 8u, /* the same as Silent, but at first it can't be stopped: until then no request may end */
    Longer = 9u,   /* the same as Hiccup, but so long that the reset fails as well: the next one works */
    Slow = 10u,    /* it takes long to reset, and once it reads all ones again and again meanwhile */
    Late = 11u,    /* it needs 3 s for its health log, which is no reason to reset it */
};
/* g_config.start: what the driver is told after root is resolved. 0: nothing, and all CPUs use the drive. */
enum : uint32_t {
    StartDrive = 1u,
    SecondDrive = 2u,
    GoingDown = 3u, /* the start drive, and a shutdown begins right after it is lost */
};
uint64_t g_offline_us; /* when the drive was given up */
/* The drive loses commands and comes back, so reads and writes still have to work. */
bool comes_back() {
    return g_config.scenario == Hiccup || g_config.scenario == Longer || g_config.scenario == Slow ||
           g_config.scenario == Late;
}

struct Result {
    Object *md;
    uint32_t calls;
    IOReturn status;
    uint64_t moved;
};
void completed(void *, void *parameter, IOReturn status, uint64_t moved) {
    auto &r = *static_cast<Result *>(parameter);
    CHECK(!r.md->maps, FAIL0); /* the kernel panics if a page is freed while it is still mapped */
    ++r.calls;
    r.status = status;
    r.moved = moved;
}

struct Worker {
    uint32_t id;
    uint64_t first; /* unit */
    uint8_t *window;

    explicit Worker(uint32_t i)
        : id(i), first((kFirst + i * kBufferBytes) / kUnit),
          window(reinterpret_cast<uint8_t *>(kBuffers + i * kBufferBytes)) {}
    auto &w() const { return g_worker[id]; }
    uint32_t below(uint64_t n) const {
        uint64_t &r = w().random;
        r ^= r << 13;
        r ^= r >> 7;
        r ^= r << 17;
        return static_cast<uint32_t>(r % n);
    }

    /* One request as IOKit makes it. Returns its status; moved is in bytes. */
    IOReturn request(bool write, uint64_t unit, uint64_t units, uint8_t *at, Kind kind,
                     uint64_t &moved) const {
        const uint64_t sector = g_nvme ? g_nvme->info.sector_bytes : kUnit;
        Object md{};
        md.vtable = vtable_of(kind);
        md.kind = kind;
        md.refs = 1;
        md.direction = write ? kIODirectionOut : kIODirectionIn;
        md.bytes = at;
        md.length = units * kUnit;
        Result r{&md, 0u, kIOReturnError, 0u};
        IOStorageCompletion done{nullptr, completed, &r};
        const uint64_t start = now_usec();
        const IOReturn st =
            blk_doAsyncReadWrite(nullptr, reinterpret_cast<IOMemoryDescriptor *>(&md), unit * kUnit / sector,
                                 units * kUnit / sector, nullptr, &done);
        const uint64_t took = now_usec() - start;
        if (took > w().slowest_us) w().slowest_us = took;
        CHECK(r.calls == (st == kIOReturnSuccess ? 1u : 0u), r.calls, uint64_t(st), 0ULL);
        CHECK(md.refs == 1 && !md.maps && !md.prepared, FAIL0);
        moved = r.moved;
        return st == kIOReturnSuccess ? r.status : st;
    }

    void make(uint8_t *at, uint64_t unit, uint64_t units, uint32_t generation) const {
        for (uint64_t u = 0; u < units; ++u)
            for (uint64_t i = 0; i < kUnit / 8u; ++i)
                store(at + u * kUnit + i * 8u, word(unit + u, generation, i));
    }
    bool holds(const uint8_t *at, uint64_t unit, uint32_t generation) const {
        for (uint64_t i = 0; i < kUnit / 8u; ++i)
            if (load(at + i * 8u) != word(unit, generation, i)) return false;
        return true;
    }
    /* The buffer's first units hold what the disk should. */
    void verify(const uint8_t *at, uint32_t from, uint32_t units) const {
        for (uint32_t u = 0; u < units; ++u) {
            const uint32_t want = g_expected[id][from + u];
            const uint8_t *p = at + u * kUnit;
            CHECK(holds(p, first + from + u, want), first + from + u, want, load(p + 8u));
        }
    }
    static void guard(uint8_t *at, uint64_t bytes) {
        for (uint64_t i = 0; i < 256u; i += 8u) {
            store(at - 256 + i, kGuard);
            store(at + bytes + i, kGuard);
        }
    }
    static void check_guard(const uint8_t *at, uint64_t bytes) {
        for (uint64_t i = 0; i < 256u; i += 8u)
            CHECK(load(at - 256 + i) == kGuard && load(at + bytes + i) == kGuard, i, bytes, 0ULL);
    }

    /* After a failed write or a TRIM each unit is as before or as after it, and nothing in between. */
    bool settle(uint32_t from, uint32_t units, uint32_t generation) const {
        uint8_t *at = window + kPage;
        uint64_t moved = 0u;
        for (uint32_t u = 0; u < units; u += 4096u) {
            const uint32_t n = units - u < 4096u ? units - u : 4096u;
            if (request(false, first + from + u, n, at, Kind::General, moved) != kIOReturnSuccess)
                return false;
            for (uint32_t k = 0; k < n; ++k) {
                uint32_t &want = g_expected[id][from + u + k];
                if (holds(at + k * kUnit, first + from + u + k, generation)) {
                    if (!generation && want) ++w().n[Trimmed];
                    want = generation;
                } else {
                    CHECK(holds(at + k * kUnit, first + from + u + k, want), first + from + u + k, want,
                          load(at + k * kUnit + 8u));
                }
            }
        }
        return true;
    }

    /* One random operation in this CPU's part of the disk. False once the drive is gone. */
    bool step(bool failures_allowed) const {
        const uint32_t per = g_nvme->info.sector_bytes / kUnit;
        const uint32_t what = below(100u), size = below(100u);
        /* Many are one page, for which the driver has a path of its own. */
        const uint32_t most = size < 50u ? 16u : size < 85u ? 256u : 8192u;
        uint32_t units = size < 15u ? kPage / kUnit : (1u + below(most) / per) * per;
        const uint32_t from = below((kUnits - units) / per + 1u) * per;
        const uint32_t place = below(100u);
        uint8_t *at = window + kPage +
                      (place < 40u   ? 0u
                       : place < 60u ? below(8u) * 512u
                       : place < 75u ? below(64u) * 64u
                       : place < 90u ? below(1024u) * 4u
                                     : below(4096u));
        const uint32_t type = below(20u);
        const Kind kind = type == 0u ? Kind::Other : type < 4u ? Kind::Sub : Kind::General;
        uint64_t moved = 0u;

        if (what < 45u) {
            const uint32_t generation = ++w().generation;
            make(at, first + from, units, generation);
            guard(at, units * kUnit);
            const IOReturn st = request(true, first + from, units, at, kind, moved);
            check_guard(at, units * kUnit);
            if (st == kIOReturnSuccess) {
                CHECK(moved == units * kUnit, moved, units, 0ULL);
                for (uint32_t u = 0; u < units; ++u)
                    g_expected[id][from + u] = generation;
                ++w().n[Writes];
            } else {
                CHECK(failures_allowed, uint64_t(uint32_t(st)), first + from, units);
                ++w().n[Failed];
                if (!is_online() || !settle(from, units, generation)) return false;
                ++w().n[Torn];
            }
        } else if (what < 90u) {
            for (uint64_t i = 0; i < units * kUnit; i += 8u)
                store(at + i, kGuard);
            guard(at, units * kUnit);
            const IOReturn st = request(false, first + from, units, at, kind, moved);
            check_guard(at, units * kUnit);
            if (st == kIOReturnSuccess) {
                CHECK(moved == units * kUnit, moved, units, 0ULL);
                verify(at, from, units);
                ++w().n[Reads];
            } else {
                CHECK(failures_allowed, uint64_t(uint32_t(st)), first + from, units);
                ++w().n[Failed];
            }
        } else if (what < 94u) {
            /* A reset may cost the drive what was in its cache, so the driver must not claim that a flush
             * worked which a reset cut short. Only then may it fail, and the next one works again. */
            const uint32_t resets = __atomic_load_n(&g_nvme->resets, __ATOMIC_ACQUIRE);
            IOReturn st = blk_doSynchronizeCache(nullptr);
            if (st != kIOReturnSuccess && comes_back()) {
                CHECK(__atomic_load_n(&g_nvme->resets, __ATOMIC_ACQUIRE) != resets, resets, 0ULL, 0ULL);
                ++w().n[Failed];
                st = blk_doSynchronizeCache(nullptr);
            }
            CHECK(st == kIOReturnSuccess || failures_allowed, FAIL0);
            ++w().n[st == kIOReturnSuccess ? Flushes : Failed];
        } else if (what < 98u) {
            /* Up to 300 extents, more than one command holds, some of them empty. */
            static IOBlockStorageDeviceExtent all[kCpus][300];
            auto *extents = all[id];
            const uint32_t n = 1u + below(below(4u) ? 8u : 300u);
            const uint32_t room = kUnits / n;
            for (uint32_t e = 0; e < n; ++e) {
                const uint32_t length = below(8u) ? (1u + below(room / 2u) / per) * per : 0u;
                extents[e] = {(first + e * room) / per * per / per, length / per};
            }
            const IOReturn st = blk_doUnmap(nullptr, extents, n, 0u);
            CHECK(st == kIOReturnSuccess || failures_allowed, FAIL0);
            ++w().n[st == kIOReturnSuccess ? Trims : Failed];
            for (uint32_t e = 0; e < n; ++e) {
                const auto unit = static_cast<uint32_t>(extents[e].blockStart * per - first);
                const auto count = static_cast<uint32_t>(extents[e].blockCount * per);
                if (count && !settle(unit, count, 0u)) return false;
            }
        } else if (g_config.scenario != Stubborn && g_config.scenario != Late) { /* see disturb() */
            bool on = false;
            const IOReturn st = blk_getWriteCache(nullptr, &on); /* an admin command in between */
            /* The driver doesn't repeat a question that the drive never heard; macOS gets an error. */
            CHECK((st == kIOReturnSuccess && on) || failures_allowed || comes_back(), FAIL0);
        }
        return is_online();
    }
    void verify_all() const {
        uint64_t moved = 0u;
        for (uint32_t from = 0; from < kUnits; from += 2048u) {
            const IOReturn st = request(false, first + from, 2048u, window + kPage, Kind::General, moved);
            CHECK(st == kIOReturnSuccess, uint64_t(uint32_t(st)), from, 0ULL);
            if (st == kIOReturnSuccess) verify(window + kPage, from, 2048u);
        }
    }
};

/* By the clock, as the driver does: on a busy PC, 1500 delays of 1 ms take much longer than 1.5 s. */
void wait_ms(uint32_t ms) {
    const uint64_t start = now_usec();
    while (now_usec() - start < ms * 1000ull)
        kpi_IODelay(100u);
}
/* What the drive's PCI Command register allows: bit 1 its registers, bit 2 its access to memory. */
void allow(uint32_t bits) {
    reg(kEcamDrive + 4u, (reg(kEcamDrive + 4u) & 0xffffu & ~6u) | bits);
}
void map_bar_page(uint32_t i, uint64_t page) {
    __atomic_store_n(&g_bar_l3[i], page | (g_bar_l3[i] & ~0xfffffff000ULL), __ATOMIC_RELEASE);
    __asm__ volatile("dsb ish\ntlbi vmalle1is\ndsb ish\nisb" ::: "memory");
}
/* Whether the driver's doorbells reach the drive. If not, it never hears of the commands. */
void doorbells(bool arrive) {
    map_bar_page(1u, arrive ? kBar + kPage : reinterpret_cast<uint64_t>(g_nowhere));
}
void pretend(uint32_t at, uint32_t v) {
    __atomic_store_n(&g_pretended[at / 4u], v, __ATOMIC_RELEASE);
}
/* Until the driver has certainly read CSTS since the call. */
void driver_looks() {
    const uint32_t looks = __atomic_load_n(&g_looks, __ATOMIC_ACQUIRE);
    const uint64_t start = now_usec();
    while (is_online() && __atomic_load_n(&g_looks, __ATOMIC_ACQUIRE) - looks < 2u) {
        if (now_usec() - start < 10000000u) {
            kpi_IODelay(20u);
            continue;
        }
        klog("FAIL: the driver doesn't wait for CSTS\n");
        leave(1u);
    }
}
/* The driver resets the drive, but until this is done it talks to a page of RAM. */
void slow_reset(bool blinks) {
    const uint32_t resets = g_nvme->resets, done = g_nvme->reset_complete_gen;
    for (uint32_t at = 0u; at < 0x40u; at += 4u)
        pretend(at, reg(kBar + at));
    doorbells(false);
    map_bar_page(0u, reinterpret_cast<uint64_t>(g_pretended));
    const uint64_t lost = now_usec();
    while ((__atomic_load_n(&g_pretended[kRegCc / 4u], __ATOMIC_ACQUIRE) & 1u) &&
           now_usec() - lost < 30000000u)
        kpi_IODelay(20u);
    CHECK(g_nvme->resets == resets + 1u, g_nvme->resets, resets, 0ULL);
    const uint64_t start = now_usec();
    pretend(kRegAqa, 0u); /* no second try, or that would hide a wait that gave up */
    /* All ones for 1.5 s in all, but never for a second without a break. */
    for (uint32_t i = 0; blinks && i < 15u && is_online(); ++i) {
        pretend(kRegCsts, 0xffffffffu);
        wait_ms(100u);
        driver_looks();
        pretend(kRegCsts, 1u);
        driver_looks();
    }
    /* Most of the 7.5 s that QEMU's drive asks for in CAP.TO. */
    while (is_online() && now_usec() - start < 5000000u)
        wait_ms(1u);
    klog("slow reset: %llu ms, online=%u\n", (now_usec() - start) / 1000u, is_online() ? 1u : 0u);
    CHECK(is_online() && g_nvme->reset_complete_gen == done, FAIL0);
    reg(kBar + kRegCc, 0u);
    while (reg(kBar + kRegCsts) & 1u)
        wait_ms(1u);
    doorbells(true);
    map_bar_page(0u, kBar);
    for (uint32_t ms = 0; g_nvme->reset_complete_gen == done && is_online() && ms < 10000u; ++ms)
        wait_ms(1u);
    CHECK(is_online() && g_nvme->resets == resets + 1u, g_nvme->resets, resets, 0ULL);
    wait_ms(1000u);
}

/* The health check of every minute, by the last CPU: it asks when g_ask says so. */
uint32_t g_ask;
void health_checks() {
    static uint8_t provider[4096];
    g_prov_inst = provider;
    for (uint32_t asked = 0u; !__atomic_load_n(&g_worker[0].stop, __ATOMIC_ACQUIRE);) {
        if (__atomic_load_n(&g_ask, __ATOMIC_ACQUIRE) == asked) {
            wait_ms(1u);
            continue;
        }
        const uint64_t hours = g_properties;
        poll_smart(++asked * 100000u);
        CHECK(g_properties > hours, asked, 0ULL, 0ULL); /* it was answered */
    }
}
/* The drive hears nothing until 3 s after it was asked for its health log, then everything at once. */
void late_answer() {
    auto *tails = reinterpret_cast<volatile uint32_t *>(g_nowhere);
    constexpr uint32_t kNone = 0xffffffffu, kDoorbells = 4u; /* SQ 0, CQ 0, SQ 1, CQ 1 */
    for (uint32_t i = 0; i < kDoorbells; ++i)
        __atomic_store_n(&tails[i], kNone, __ATOMIC_RELEASE);
    doorbells(false);
    __atomic_add_fetch(&g_ask, 1u, __ATOMIC_ACQ_REL);
    for (uint32_t ms = 0; __atomic_load_n(&tails[0], __ATOMIC_ACQUIRE) == kNone && ms < 2000u; ++ms)
        wait_ms(1u);
    CHECK(__atomic_load_n(&tails[0], __ATOMIC_ACQUIRE) != kNone, FAIL0);
    wait_ms(3000u);
    /* The health check has the lock, so nobody else is at the doorbells. */
    doorbells(true);
    for (uint32_t i = 0; i < kDoorbells; ++i)
        if (tails[i] != kNone) reg(kBar + kPage + 4u * i, tails[i]);
    wait_ms(1000u);
}

/* The tables of generations go onto the disk through the driver as well, for the next start and the host. */
void tables(bool write) {
    Worker me(0u);
    for (uint32_t c = 0; c < kCpus; ++c) {
        uint64_t moved = 0u;
        uint8_t *at = me.window + kPage;
        if (write) copy(at, g_expected[c], sizeof(g_expected[c]));
        const IOReturn st = me.request(write, (kTables + c * sizeof(g_expected[c])) / kUnit,
                                       sizeof(g_expected[c]) / kUnit, at, Kind::General, moved);
        CHECK(st == kIOReturnSuccess, FAIL0);
        if (!write) copy(g_expected[c], at, sizeof(g_expected[c]));
    }
}

void work(uint32_t id) {
    const Worker me(id);
    const uint32_t scenario = g_config.scenario, rounds = g_config.rounds;
    if (scenario == Again) return me.verify_all();
    if (scenario == Bad) return;
    if (scenario == Late && id == kCpus - 1u) return health_checks();
    const bool failures = scenario != Mixed && !comes_back(); /* resets are the driver's business */
    for (uint32_t i = 0;
         scenario == Mixed ? i < rounds : !__atomic_load_n(&g_worker[0].stop, __ATOMIC_ACQUIRE); ++i)
        if (!me.step(failures)) break;
    if (is_online()) me.verify_all();
}

/* The commands in flight, looked at without the lock while the drive is online. */
struct InFlight {
    uint64_t mask;
    uint16_t cid[kIoSlots];
    static InFlight now() {
        InFlight f{};
        f.mask = __atomic_load_n(&g_nvme->io.issued_mask, __ATOMIC_ACQUIRE);
        for (uint32_t i = 0; i < kIoSlots; ++i)
            f.cid[i] = __atomic_load_n(&g_nvme->io.slots[i].cid, __ATOMIC_ACQUIRE);
        return f;
    }
};

/* Whether the drive itself said that this command is done. IDs repeat only after 1024 commands, and the queue
 * doesn't hold that many. */
bool answered(uint16_t cid) {
    const auto *cq = g_nvme->io_q.cq_dma.as<const volatile NvmeCqe>();
    for (uint32_t i = 0; i < g_nvme->io_q.depth; ++i)
        if (cq[i].cid == cid) return true;
    return false;
}

/* The drive is offline but can still write to memory. What it has answered may end, even if the driver reads the
 * answer only now. Nothing else may. */
void only_answered_ones_end(const InFlight &before) {
    wait_ms(1000u);
    platform::ScopedIoLock guard(g_nvme->lock);
    uint32_t waiting = 0u;
    for (uint64_t m = before.mask; m; m &= m - 1u) {
        const auto i = static_cast<uint32_t>(__builtin_ctzll(m));
        if (answered(before.cid[i])) continue;
        const auto &s = g_nvme->io.slots[i];
        const bool still_waits =
            s.state == slots::kIssued && s.cid == before.cid[i] && !g_nvme->io.done(static_cast<int>(i));
        CHECK(still_waits, i, s.state, s.status);
        ++waiting;
    }
    CHECK(waiting > 0u, before.mask, 0ULL, 0ULL); /* or this has shown nothing */
    CHECK((reg(kEcamDrive + 4u) & 4u) != 0u, FAIL0);
}

/* CPU 0 breaks the drive while the others work. */
void disturb() {
    const uint32_t scenario = g_config.scenario;
    wait_ms(1000u);
    if (scenario == Hiccup) {
        for (uint32_t i = 0; g_nvme->resets < 4u && i < 30u; ++i) {
            const uint32_t resets = g_nvme->resets;
            /* Every CPU soon waits for a command that the drive never heard of. Then the drive hears everything
             * again, but nobody tells it anything until the driver has lost patience: after 5 s, or after 1 s if
             * one of the CPUs asked for a setting. By then the outage has to be over, or it hits the reset as well.
             * On a busy PC it takes longer than it says here, so it is short.
             * If a CPU still sends a command after the outage, its doorbell tells the drive about the lost ones
             * too and nothing has to be reset: then the next outage counts. */
            doorbells(false);
            wait_ms(300u);
            /* No look at io.in_flight(): if a question for a setting is lost first, the others wait at the lock and
             * nothing is in flight. An outage that hits nothing causes no reset, and then it doesn't count. */
            doorbells(true);
            for (uint32_t ms = 0; g_nvme->resets == resets && ms < 7000u; ++ms)
                wait_ms(1u);
            CHECK(g_nvme->resets <= resets + 1u, g_nvme->resets, resets, 0ULL);
            wait_ms(1000u);
        }
    } else if (scenario == Longer) {
        for (uint32_t i = 0; i < 2u && is_online(); ++i) {
            const uint32_t resets = g_nvme->resets, done = g_nvme->reset_complete_gen;
            doorbells(false);
            for (uint32_t ms = 0; g_nvme->resets == resets && ms < 10000u; ++ms)
                wait_ms(1u);
            /* The first reset gives up 1 s after it has asked for a setting. There is time until the third does. */
            wait_ms(1500u);
            CHECK(g_nvme->reset_complete_gen == done && g_nvme->resets == resets + 1u, g_nvme->resets, resets,
                  0ULL);
            doorbells(true);
            for (uint32_t ms = 0; g_nvme->reset_complete_gen == done && is_online() && ms < 10000u; ++ms)
                wait_ms(1u);
            CHECK(is_online() && g_nvme->resets == resets + 1u, g_nvme->resets, resets, 0ULL);
            wait_ms(1000u);
        }
    } else if (scenario == Slow) {
        slow_reset(true);
        slow_reset(false);
    } else if (scenario == Late) {
        late_answer();
        late_answer();
    } else {
        const uint32_t resets = g_nvme->resets;
        if (scenario == Gone) *reinterpret_cast<volatile uint32_t *>(g_registers + kLink) = 0u;
        __atomic_store_n(&g_stubborn, scenario == Stubborn, __ATOMIC_RELEASE);
        if (scenario == Silent || scenario == Stubborn)
            doorbells(false);
        else
            allow(scenario == Gone ? 0u : 2u);
        /* A setting that the drive never hears of keeps every other CPU at the lock until the driver gives up. So
         * that commands are certainly lost, nobody asks for one in Stubborn. */
        InFlight before{};
        const uint64_t start = now_usec();
        uint64_t reset = 0u;
        while (is_online() && now_usec() - start < 60000000u) {
            const InFlight f = InFlight::now();
            if (is_online()) before = f; /* it goes offline before any command may end */
            if (!reset && g_nvme->resets != resets) reset = now_usec();
            wait_ms(1u);
        }
        const uint64_t end = now_usec(), gave_up_ms = (end - (reset ? reset : end)) / 1000u;
        g_offline_us = end;
        if (g_config.start == GoingDown) __atomic_store_n(&g_kernel.going_down, 1, __ATOMIC_RELEASE);
        klog("offline after %llu ms, %llu ms after the reset began\n", (end - start) / 1000u, gave_up_ms);
        CHECK(!is_online(), FAIL0);
        /* The reset of a drive that's gone ends after about a second and not after the 7.5 s of CAP.TO. The exact
         * limit is in nvme_gone_drive_driver.cpp; this one is wide enough for a busy PC. */
        if (scenario == Gone) CHECK(gave_up_ms > 500u && gave_up_ms < 5000u, gave_up_ms, 0ULL, 0ULL);
        if (scenario == Stubborn) {
            only_answered_ones_end(before);
            __atomic_store_n(&g_stubborn, false, __ATOMIC_RELEASE);
        }
    }
    __atomic_store_n(&g_worker[0].stop, true, __ATOMIC_RELEASE);
}

void bad_units() {
    const Worker me(0u);
    uint8_t *at = me.window + kPage;
    uint64_t moved = 0u;
    me.make(at, me.first, 4096u, 1u);
    CHECK(me.request(true, me.first, 4096u, at, Kind::General, moved) == kIOReturnSuccess, FAIL0);
    for (uint32_t u = 0; u < 4096u; ++u)
        g_expected[0][u] = 1u;
    /* Unit 1000 fails once: the driver's second try has to hide it. */
    CHECK(me.request(false, me.first, 2048u, at, Kind::General, moved) == kIOReturnSuccess, moved, 0ULL,
          0ULL);
    me.verify(at, 0u, 2048u);
    CHECK(g_nvme->io_errors > 0u, FAIL0);
    /* Unit 3000 always fails: an error, and what came before that command is right. */
    CHECK(me.request(false, me.first, 4096u, at, Kind::General, moved) == kIOReturnIOError, FAIL0);
    const uint64_t step = g_nvme->info.max_transfer_bytes;
    CHECK(moved == 3000u * kUnit / step * step, moved, step, 0ULL);
    me.verify(at, 0u, static_cast<uint32_t>(moved / kUnit));
    CHECK(me.request(false, me.first + 3001u, 1000u, at, Kind::General, moved) == kIOReturnSuccess, FAIL0);
    me.verify(at, 3001u, 1000u);
    CHECK(is_online() && g_nvme->resets == 0u, FAIL0);
}

/* The drive is offline: requests fail at once, and it can't touch memory even if the bus lets it again. */
void after_the_end() {
    const Worker me(0u);
    uint64_t moved = 0u;
    const uint64_t start = now_usec();
    bool on = false;
    CHECK(me.request(false, me.first, 8u, me.window + kPage, Kind::General, moved) != kIOReturnSuccess,
          FAIL0);
    CHECK(blk_doSynchronizeCache(nullptr) != kIOReturnSuccess, FAIL0);
    CHECK(blk_getWriteCache(nullptr, &on) != kIOReturnSuccess, FAIL0);
    CHECK(!shutdown_notify(), FAIL0);
    CHECK(now_usec() - start < 100000u, now_usec() - start, 0ULL, 0ULL);
    if (g_config.scenario == Gone) return;
    doorbells(true);
    CHECK((reg(kEcamDrive + 4u) & 4u) == 0u, FAIL0);
    fill(reinterpret_cast<void *>(kBuffers), kGuard, kCpus * kBufferBytes);
    allow(6u);
    wait_ms(1000u);
    const auto *p = reinterpret_cast<const uint64_t *>(kBuffers);
    uint64_t changed = 0u;
    for (uint64_t i = 0; i < kCpus * kBufferBytes / 8u; ++i)
        changed += p[i] != kGuard;
    CHECK(!changed, changed, 0ULL, 0ULL);
}

void finish(int32_t live) {
    auto &d = *g_nvme;
    CHECK(d.io.in_flight() == 0u && !d.io_pollers && !d.io_free_waiters, d.io.in_flight(), d.io_pollers,
          d.io_free_waiters);
    for (uint32_t i = 0; i < kIoSlots; ++i)
        CHECK(!d.io_sleeping[i], FAIL0);
    uint32_t slots_free = 0u;
    while (d.io.try_acquire() >= 0)
        ++slots_free;
    CHECK(slots_free == kIoSlots, slots_free, 0ULL, 0ULL);
    for (uint32_t i = 0; i < kIoSlots; ++i)
        d.io.release(static_cast<int>(i));
    CHECK(g_live == live, uint64_t(g_live), uint64_t(live), 0ULL); /* nothing leaked */
    for (uint32_t c = 0; c < kClasses; ++c)
        for (uint32_t i = 0; i < g_free_count[c]; ++i)
            check_freed(g_free[c][i], c);

    uint64_t sum[kCounters] = {}, slowest = 0u;
    for (const auto &w : g_worker) {
        for (uint32_t c = 0; c < kCounters; ++c)
            sum[c] += w.n[c];
        if (w.slowest_us > slowest) slowest = w.slowest_us;
    }
    const WaitStats s = wait_stats();
    klog("RESULT reads=%llu writes=%llu flushes=%llu trims=%llu trimmed=%llu failed=%llu torn=%llu\n",
         sum[Reads], sum[Writes], sum[Flushes], sum[Trims], sum[Trimmed], sum[Failed], sum[Torn]);
    klog("RESULT resets=%u errors=%llu slowest_ms=%llu interrupts=%llu msix=%u sleeps=%llu combined=%u\n",
         d.resets, d.io_errors, slowest / 1000u, g_line.taken, d.msix && s.interrupts ? 1u : 0u, s.sleeps,
         memory_attribute(d.io_q.sq_dma.as<const void>()) == 0x44u ? 1u : 0u);
    klog("RESULT single_pages=%llu\n", d.fast_4k_hits);
}

bool wait_for(const uint32_t &count, uint32_t n, uint32_t seconds) {
    const uint64_t start = now_usec();
    while (__atomic_load_n(&count, __ATOMIC_ACQUIRE) < n) {
        wait_ms(1u);
        if (now_usec() - start >= seconds * 1000000ULL) return false;
    }
    return true;
}

/* The drive is offline: lost, or stopped by a shutdown. The exact time of the panic is in nvme_lost_drive_driver.cpp; these
 * limits are wide enough for a busy PC. */
void check_panic(bool wanted) {
    while (now_usec() - g_offline_us < (wanted ? 20000000u : 9000000u) &&
           !__atomic_load_n(&g_kernel.panics, __ATOMIC_ACQUIRE))
        wait_ms(1u);
    const uint64_t after_ms = g_kernel.panics ? (g_kernel.panic_us - g_offline_us) / 1000u : 0u;
    klog("RESULT panics=%u panic_after_ms=%llu\n", g_kernel.panics, after_ms);
    CHECK(g_kernel.panics == (wanted ? 1u : 0u), g_kernel.panics, 0ULL, 0ULL);
    CHECK(!wanted || (after_ms > 4500u && after_ms < 15000u), after_ms, 0ULL, 0ULL);
    CHECK(g_kernel.started == (g_config.start == SecondDrive ? 0u : 1u), g_kernel.started, 0ULL, 0ULL);
}

void run() {
    const uint32_t scenario = g_config.scenario, start = g_config.start;
    for (auto &vtable : g_vtables)
        vtable[kpi::kSlotMdGetPhysicalSegment] = reinterpret_cast<void *>(&segment);
    *reinterpret_cast<uint32_t *>(g_registers + kLink) = kPcieStatusPhylinkup | kPcieStatusDlActive;
    reg(kEcamDrive + 0x10u, static_cast<uint32_t>(kBar));
    reg(kEcamDrive + 0x14u, 0u);
    (void)register_nvme(); /* false: it doesn't get as far as IOKit */
    if (!is_online()) {
        klog("FAIL: the driver didn't start the drive\n");
        leave(1u);
    }
    const int32_t live = g_live;
    for (uint32_t i = 0; i < kCpus; ++i) {
        g_worker[i].random = 0x2545f4914f6cdd1dULL * (g_config.seed * 16u + i + 1u);
        g_worker[i].generation = (i + 1u) << 24;
    }
    if (scenario == Again) tables(false);
    /* Twice, as when XNU has to look for root again. */
    for (uint32_t i = 0; start && i < 2u; ++i)
        panic_when_lost(start != SecondDrive);
    __atomic_store_n(&g_go, 1u, __ATOMIC_RELEASE);
    if (g_config.irq) {
        wait_ms(50u);
        CHECK(enable_interrupt(), FAIL0); /* while the others already use the drive */
    }
    const bool ends = scenario == Dead || scenario == Gone || scenario == Silent || scenario == Stubborn;
    if (comes_back() || ends)
        disturb();
    else
        work(0u);
    if (scenario == Bad) bad_units();
    /* Once the drive is offline nothing is left to wait for. The driver allows one request 30 s at most. */
    if (!wait_for(g_done, kCpus - 1u, ends ? 40u : 120u)) {
        klog("FAIL: a request never ended: %u of %u CPUs still wait, %u commands in flight\n",
             kCpus - 1u - __atomic_load_n(&g_done, __ATOMIC_ACQUIRE), kCpus - 1u, g_nvme->io.in_flight());
        if (ends) after_the_end(); /* the rest must hold all the same */
        klog("FAILED\n");
        leave(1u);
    }
    if (scenario == Mixed || comes_back()) {
        const uint32_t resets = g_nvme->resets;
        CHECK(comes_back() || (!resets && !g_nvme->io_errors), resets, g_nvme->io_errors, 0ULL);
        tables(true);
        CHECK(blk_doSynchronizeCache(nullptr) == kIOReturnSuccess, FAIL0);
        ++g_worker[0].n[Flushes];
    }
    if (ends) after_the_end();
    finish(live);
    if (!ends) {
        CHECK(!g_kernel.panics, FAIL0);
        g_offline_us = now_usec();
        __atomic_store_n(&g_kernel.going_down, 1, __ATOMIC_RELEASE);
        CHECK(shutdown_notify(), FAIL0);
        CHECK(blk_doSynchronizeCache(nullptr) == kIOReturnNotReady, FAIL0);
    }
    if (start) check_panic(ends && start == StartDrive);
    klog(g_failures ? "FAILED\n" : "PASSED\n");
    leave(g_failures ? 1u : 0u);
}
} // namespace

extern "C" void cpu_main(uint64_t index) {
    if (index == 0u) reg(kGicd, 1u);
    reg(kGicd + 0x100u, 1u << kTimerIrq | 1u);
    reg(kGicc + 4u, 0xffu);
    reg(kGicc, 1u);
    interrupts(true);
    if (index == 0u) {
        for (uint64_t i = 1; i < kCpus; ++i) {
            register uint64_t x0 __asm__("x0") = 0xc4000003u; /* PSCI CPU_ON */
            register uint64_t x1 __asm__("x1") = i;
            register uint64_t x2 __asm__("x2") = reinterpret_cast<uint64_t>(&secondary);
            register uint64_t x3 __asm__("x3") = i;
            __asm__ volatile("smc #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)::"memory");
            CHECK(x0 == 0u, i, x0, 0ULL);
        }
        run();
    }
    while (!__atomic_load_n(&g_go, __ATOMIC_ACQUIRE))
        wait_ms(1u);
    const bool worker = !g_config.start || index != kCpus - 1u;
    if (worker) work(static_cast<uint32_t>(index));
    __atomic_add_fetch(&g_done, 1u, __ATOMIC_ACQ_REL);
    if (worker) return;
    while (!__atomic_load_n(&g_kernel.run, __ATOMIC_ACQUIRE))
        wait_ms(1u);
    g_kernel.run(g_kernel.arg);
}
