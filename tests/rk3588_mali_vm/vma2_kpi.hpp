// SPDX-License-Identifier: MIT
#pragma once
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#define CHECK(x)                                                                                             \
    do {                                                                                                     \
        if (!(x)) {                                                                                          \
            std::fprintf(stderr, "%s:%d: %s\n", __func__, __LINE__, #x);                                     \
            std::abort();                                                                                    \
        }                                                                                                    \
    } while (0)

namespace malum {
using IOReturn = int32_t;
using IOOptionBits = uint32_t;
using task_t = void *;
constexpr unsigned kHostPageSize = 16384, kIODirectionInOut = 3, kIOMemoryKernelUserShared = 0x10000;
constexpr unsigned kIOMapCopybackCache = 0x300, kIOMapWriteCombineCache = 0x400;
constexpr IOReturn kIOReturnSuccess = 0, kIOReturnNoMemory = 1, kIOReturnBadArgument = 2,
                   kIOReturnUnsupported = 3, kIOReturnNotFound = 4, kIOReturnIOError = 5,
                   kIOReturnNotReady = 6, kIOReturnAborted = 7, kIOReturnBusy = 8;
uint64_t kpi_max_mem;

struct IOLock {
    bool held{};
};
IOLock mutex;
IOLock *kpi_IOLockAlloc() {
    return &mutex;
}

enum class Fail {
    None,
    Vm,
    Tables,
    Control,
    TableWire,
    ControlWire,
    TableSegment,
    ControlSegment,
    TableCpu,
    ControlCpu,
    Root,
    Ring,
    Sync,
    Context,
    Buffer,
    Cpu,
    Prepare,
    Lookup,
    Descriptor,
    Cast,
    Map,
    Alias,
};
Fail fail;
struct Counts {
    uint64_t bytes{};
    unsigned vms{}, descriptors{}, wires{}, refs{}, aliases{}, surfaces{};
    bool operator==(const Counts &) const = default;
} live;

struct OSObject {
    unsigned refs{1};
    bool wired{};
    uint64_t size{}, pa{};
    void *data{};
    OSObject *child{};
    enum Kind { Table, Control, Buffer, Surface, Alias } kind;
};
using IOMemoryDescriptor = OSObject;
using IOBufferMemoryDescriptor = OSObject;
using IOSurface = OSObject;
using IOMemoryMap = OSObject;

void *kpi_IOMallocData(size_t n) {
    if (fail == Fail::Vm) return nullptr;
    ++live.vms;
    live.bytes += n;
    return std::malloc(n);
}
void kpi_IOFreeData(void *p, size_t n) {
    CHECK(live.vms && live.bytes >= n);
    --live.vms;
    live.bytes -= n;
    std::free(p);
}
void kpi_OSObject_retain(OSObject *p) {
    CHECK(p && p->refs);
    ++p->refs;
    ++live.refs;
}
int kpi_OSObject_getRetainCount(const OSObject *p) {
    return p->refs;
}
void kpi_OSObject_release(const OSObject *obj) {
    auto *p = const_cast<OSObject *>(obj);
    CHECK(p && p->refs && live.refs);
    --live.refs;
    if (--p->refs) return;
    CHECK(!p->wired);
    if (p->kind == OSObject::Surface) {
        CHECK(live.surfaces);
        --live.surfaces;
    } else if (p->kind == OSObject::Alias) {
        CHECK(live.aliases);
        --live.aliases;
    } else {
        CHECK(live.descriptors);
        --live.descriptors;
        std::free(p->data);
    }
    if (p->child) kpi_OSObject_release(p->child);
    delete p;
}

uint64_t next_pa = 1ULL << 30;
constexpr uint64_t aperture = 1ULL << 44;
OSObject *descriptor(uint64_t n, OSObject::Kind kind) {
    auto *p = new OSObject{};
    ++live.descriptors;
    ++live.refs;
    p->kind = kind;
    p->size = n;
    p->pa = next_pa;
    next_pa += 2 * ((n + kHostPageSize - 1) & ~uint64_t(kHostPageSize - 1));
    // Only tables and control are dereferenced. Large BOs have synthetic, disjoint physical pages.
    if (kind != OSObject::Buffer) {
        CHECK(!posix_memalign(&p->data, kHostPageSize, n));
        std::memset(p->data, 0, n);
    } else {
        p->data = std::malloc(1);
        CHECK(p->data);
    }
    return p;
}
OSObject *kpi_IOBufferMemoryDescriptor_withOptions(unsigned, uint64_t n, unsigned alignment) {
    CHECK(alignment == kHostPageSize);
    return fail == Fail::Buffer ? nullptr : descriptor(n, OSObject::Buffer);
}
void *kpi_IOBufferMemoryDescriptor_getBytesNoCopy(OSObject *p) {
    if (p->kind == OSObject::Buffer && fail == Fail::Cpu) return nullptr;
    return p->data;
}
IOReturn kpi_IOGeneralMemoryDescriptor_prepare(OSObject *p, unsigned) {
    CHECK(!p->wired);
    if ((p->kind == OSObject::Table && fail == Fail::TableWire) ||
        (p->kind == OSObject::Control && fail == Fail::ControlWire) ||
        (p->kind == OSObject::Buffer && fail == Fail::Prepare))
        return kIOReturnNoMemory;
    p->wired = true;
    ++live.wires;
    live.bytes += p->size;
    return 0;
}
IOReturn kpi_IOGeneralMemoryDescriptor_complete(OSObject *p, unsigned) {
    CHECK(p->wired && live.wires && live.bytes >= p->size);
    p->wired = false;
    --live.wires;
    live.bytes -= p->size;
    return 0;
}
uint64_t missing = UINT64_MAX;
unsigned segments;
uint64_t kpi_IOGeneralMemoryDescriptor_getPhysicalSegment(OSObject *p, uint64_t off, uint64_t *n, unsigned) {
    CHECK(p->wired && off < p->size);
    ++segments;
    if (off == missing) return 0;
    *n = kHostPageSize - off % kHostPageSize;
    return p->pa + 2 * (off / kHostPageSize) * kHostPageSize + off % kHostPageSize;
}

uint64_t surface_size = kHostPageSize;
unsigned direction = kIODirectionInOut;
OSObject *kpi_IOSurface_getMemoryDescriptor(OSObject *s) {
    return fail == Fail::Descriptor ? nullptr : s->child;
}
bool kpi_OSMetaClassBase_metaCast(OSObject *, const char *name) {
    CHECK(!std::strcmp(name, "IOGeneralMemoryDescriptor"));
    return fail != Fail::Cast;
}
uint64_t kpi_IOMemoryDescriptor_getLength(OSObject *p) {
    return p->size;
}
unsigned kpi_IOMemoryDescriptor_getDirection(OSObject *) {
    return direction;
}
OSObject *kpi_IOMemoryDescriptor_map(OSObject *md, unsigned) {
    if (fail == Fail::Map) return nullptr;
    auto *p = new OSObject{};
    ++live.aliases;
    ++live.refs;
    p->kind = OSObject::Alias;
    kpi_OSObject_retain(md);
    p->child = md;
    return p;
}
uintptr_t kpi_IOMemoryMap_getVirtualAddress(OSObject *p) {
    return fail == Fail::Alias ? 0 : reinterpret_cast<uintptr_t>(p->child->data);
}
void klog(const char *) {}
void cpu_cache_clean(void *, size_t) {}
void cpu_cache_clean_inv(void *, size_t) {}
// The only metadata zeroed by the VM is the Vm itself.
template <class T> void mem_zero(T *p, size_t n) {
    CHECK(sizeof(T) == n);
    std::memset(p, 0, n);
}
void mem_zero(uint8_t *, size_t) {}
} // namespace malum
