/* RK3588 Apple USB 3.0 32-bit DMA maintenance and Low-DRAM ring/bounce hooks.
 *
 * RK3588 DWC3 controllers report HCCPARAMS1.AC64=0 (32-bit DMA only) and perform non-coherent
 * 1:1 DRAM accesses. Under --mem-gb 3 (all XNU RAM < 4 GiB), transfers run zero-copy with
 * explicit D-cache maintenance. Under --mem-gb 12 (all XNU RAM >= 4 GiB), a 64 MiB Write-Combine
 * Low-DRAM window ([0x50000000..0x54000000)) backs persistent xHCI rings (16 MiB) and transient
 * IODMACommand segments (48 MiB).
 */

#include <stddef.h>
#include <stdint.h>

#include "rk3588_dma32.hpp"
#include "vma2_kpi.hpp"

extern "C" {
bool kpi_IODMACommand_OutputHost64(void *target, uint64_t address, uint64_t length, void *segments,
                                   uint32_t index);
uint64_t kpi_IOMemoryDescriptor_getPhysicalAddress(void *md);
void *kpi_AppleUSBHostDMABufferMemoryDescriptor_inTaskWithOptions(void *task, uint32_t options,
                                                                  size_t capacity, size_t alignment,
                                                                  uint32_t address_bits, void *mapper);
void *kpi_IOBufferMemoryDescriptor_inTaskWithPhysicalMask(void *task, uint32_t options, size_t capacity,
                                                          uint64_t physical_mask);
ravyn::IOReturn kpi_IOSetProcessorCacheMode(ravyn::task_t task, uintptr_t address, uint64_t length,
                                            uint32_t cache_mode);
extern ravyn::task_t kpi_kernel_task;
uintptr_t kpi_ml_static_ptovirt(uint64_t paddr);
uint64_t kpi_AppleUSBHostDMABufferMemoryDescriptor_getPhysicalSegment(void *md, uint64_t offset,
                                                                      uint64_t *length, uint32_t options);

/* Shared with assembly hooks in .text.malum_hooks. */
uint8_t ravyn_apple_usb_high_dram_bounce = 0u;
uint32_t ravyn_apple_usb_ring_count = 0u;
uint32_t ravyn_apple_usb_bounce_count = 0u;
}

namespace ravyn::rk3588_usb {
namespace {

constexpr uint64_t kDma32Limit = rk3588_dma32::kDma32Limit;
constexpr uint64_t kMaxDramPhys = 0x400000000ULL; /* Covers both 3 GiB low-DRAM and 12 GiB high-DRAM */
constexpr uint64_t kPhysChunk = 0x4000u;
/* kIOMapWriteThruCache (0x200 -> VM_WIMG_WTHRU=0xb) maps to PTE 0x208 (Outer Shareable, MAIR
 * AttrIndx=2 = 0xBB) unconditionally without wimg_to_pte's is_dram_addr(pa) check. Using
 * kIOMapWriteCombineCache (0x400) for PA 0x50000000 < dram_base (0x100f04000) falls back to
 * Device-GRE (AttrIndx=7), which faults on _bzero()'s DC ZVA. Both Cortex-A55 and Cortex-A76
 * implement Normal Write-Through (0xBB) as Normal Non-Cacheable while permitting DC ZVA and
 * unaligned accesses. */
constexpr uint32_t kIOMapWriteThruCache = 0x200u;
constexpr uint32_t kIOWriteCombineCache = 4u;
constexpr uint32_t kIOMemoryIncoherentIOFlush = 1u;
constexpr uint32_t kIOMemoryMapperNone = 0x800u;
constexpr uintptr_t kNotOurRing = 1u;

bool g_dma32_only;

/* Heap-allocated only under --mem-gb 12 so static .bss stays well below KEXT_RW_MAX (24 KiB). */
struct DmaState {
    rk3588_dma32::PageBitmapPool<1024u> ring_pool;   /* 16 MiB @ 0x50000000 */
    rk3588_dma32::PageBitmapPool<3072u> bounce_pool; /* 48 MiB @ 0x51000000 */
    rk3588_dma32::RingTable<256u> rings;
    rk3588_dma32::BounceTable<1024u> bounces;
};
IOSimpleLock *g_dma_lock;
IOMemoryDescriptor *g_pool_md;
IOMemoryMap *g_pool_map;
DmaState *g_dma;

void mem_copy(void *dst, const void *src, size_t n) noexcept {
    auto *d = static_cast<uint8_t *>(dst);
    const auto *s = static_cast<const uint8_t *>(src);
    while (n >= 8u && ((reinterpret_cast<uintptr_t>(d) | reinterpret_cast<uintptr_t>(s)) & 7u) == 0u) {
        *reinterpret_cast<uint64_t *>(d) = *reinterpret_cast<const uint64_t *>(s);
        d += 8u;
        s += 8u;
        n -= 8u;
    }
    while (n--) *d++ = *s++;
}

void mem_zero(void *dst, size_t n) noexcept {
    auto *d = static_cast<uint8_t *>(dst);
    while (n >= 8u && (reinterpret_cast<uintptr_t>(d) & 7u) == 0u) {
        *reinterpret_cast<uint64_t *>(d) = 0ULL;
        d += 8u;
        n -= 8u;
    }
    while (n--) *d++ = 0u;
}

struct IrqSpinGuard {
    bool prev_irq;
    IrqSpinGuard() noexcept : prev_irq(kpi_ml_set_interrupts_enabled(false)) { kpi_IOSimpleLockLock(g_dma_lock); }
    ~IrqSpinGuard() noexcept {
        kpi_IOSimpleLockUnlock(g_dma_lock);
        kpi_ml_set_interrupts_enabled(prev_irq);
    }
};

bool in_low_dram_pool(uint64_t pa, uint64_t len) noexcept {
    constexpr uint64_t kEnd = rk3588_dma32::kLowDramPoolPhys + rk3588_dma32::kLowDramPoolBytes;
    return pa >= rk3588_dma32::kLowDramPoolPhys && pa < kEnd && len <= kEnd - pa;
}

bool copy_phys_to_va(uintptr_t dst_va, uint64_t src_pa, uint64_t len) noexcept {
    if (src_pa < kDma32Limit || src_pa >= kMaxDramPhys || len > kMaxDramPhys - src_pa) return false;
    while (len != 0u) {
        uint64_t n = kPhysChunk - (src_pa & (kPhysChunk - 1u));
        if (n > len) n = len;
        mem_copy(reinterpret_cast<void *>(dst_va), reinterpret_cast<const void *>(kpi_ml_static_ptovirt(src_pa)),
                 static_cast<size_t>(n));
        src_pa += n;
        dst_va += static_cast<uintptr_t>(n);
        len -= n;
    }
    return true;
}

bool copy_va_to_phys(uint64_t dst_pa, uintptr_t src_va, uint64_t len) noexcept {
    if (dst_pa < kDma32Limit || dst_pa >= kMaxDramPhys || len > kMaxDramPhys - dst_pa) return false;
    while (len != 0u) {
        uint64_t n = kPhysChunk - (dst_pa & (kPhysChunk - 1u));
        if (n > len) n = len;
        mem_copy(reinterpret_cast<void *>(kpi_ml_static_ptovirt(dst_pa)), reinterpret_cast<const void *>(src_va),
                 static_cast<size_t>(n));
        dst_pa += n;
        src_va += static_cast<uintptr_t>(n);
        len -= n;
    }
    return true;
}

IOMemoryDescriptor *cmd_memory_descriptor(void *cmd) noexcept {
    if (!cmd) return nullptr;
    auto *state = *reinterpret_cast<uint8_t *const *>(static_cast<const uint8_t *>(cmd) + 112);
    if (!state) return nullptr;
    return *reinterpret_cast<IOMemoryDescriptor *const *>(state + 176);
}

bool alloc_low_ring_backing(void *md, size_t capacity, size_t alignment) noexcept {
    if (!md || !g_dma || !g_dma_lock || capacity == 0u || capacity > rk3588_dma32::kRingPoolBytes) return false;
    const uint32_t pages =
        static_cast<uint32_t>((capacity + rk3588_dma32::kPageSize - 1u) / rk3588_dma32::kPageSize);
    uint32_t align_pages = 1u;
    while (static_cast<uint64_t>(align_pages) * rk3588_dma32::kPageSize < alignment && align_pages < 256u) {
        align_pages <<= 1u;
    }
    rk3588_dma32::Allocation alloc{};
    {
        IrqSpinGuard guard;
        alloc = g_dma->ring_pool.alloc_pages(pages, align_pages);
    }
    if (!alloc.valid()) {
        klog("[RK3588-USB] Low-DRAM ring pool exhausted (need %u pages, %u/%u used)\n", pages,
             g_dma->ring_pool.used_pages(), g_dma->ring_pool.total_pages());
        return false;
    }
    mem_zero(reinterpret_cast<void *>(alloc.va), static_cast<size_t>(alloc.pages) * rk3588_dma32::kPageSize);
    __asm__ volatile("dsb sy" ::: "memory");

    IOByteCount seg0_len = 0u;
    const uint64_t seg0_pa = kpi_IOGeneralMemoryDescriptor_getPhysicalSegment(
        static_cast<IOMemoryDescriptor *>(md), 0u, &seg0_len, kIOMemoryMapperNone);
    const uint64_t orig_pa = (seg0_pa != 0ULL && seg0_len >= capacity) ? seg0_pa : 0ULL;

    const rk3588_dma32::RingEntry entry{md, alloc.pa, alloc.va, orig_pa, capacity, alloc.pages};
    bool ok = false;
    {
        IrqSpinGuard guard;
        ok = g_dma->rings.insert(entry);
        if (ok) {
            __atomic_store_n(&ravyn_apple_usb_ring_count, g_dma->rings.count(), __ATOMIC_RELEASE);
        } else {
            g_dma->ring_pool.free_pages(alloc.pa, alloc.pages);
        }
    }
    if (!ok) {
        klog("[RK3588-USB] Low-DRAM ring table full (count=%u)\n", g_dma->rings.count());
    }
    return ok;
}

bool resolve_ring_dma_pa(const rk3588_dma32::RingEntry &ring, IOMemoryDescriptor *fmem, uint64_t address,
                         uint64_t length, uint64_t &out_low_pa) noexcept {
    if (ring.orig_pa != 0ULL && address >= ring.orig_pa) {
        const uint64_t off = address - ring.orig_pa;
        if (off <= ring.size && length <= ring.size - off) {
            out_low_pa = ring.low_pa + off;
            return true;
        }
    }
    if (!fmem) return false;
    uint64_t off = 0u;
    while (off < ring.size) {
        IOByteCount seg_len = 0u;
        const uint64_t seg_pa =
            kpi_IOGeneralMemoryDescriptor_getPhysicalSegment(fmem, off, &seg_len, kIOMemoryMapperNone);
        if (seg_pa == 0ULL || seg_len == 0u) break;
        if (address >= seg_pa && address - seg_pa < seg_len && length <= seg_len - (address - seg_pa)) {
            const uint64_t ring_off = off + (address - seg_pa);
            if (ring_off <= ring.size && length <= ring.size - ring_off) {
                out_low_pa = ring.low_pa + ring_off;
                return true;
            }
            return false;
        }
        off += seg_len;
    }
    return false;
}

void dcache_maintain(uintptr_t va, uint64_t len, bool invalidate) {
    uint64_t ctr = 0;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const uint64_t line = 4ULL << ((ctr >> 16) & 0xFu);
    __asm__ volatile("dsb sy" ::: "memory");
    for (uintptr_t p = va & ~(line - 1u); p < va + len; p += line) {
        if (invalidate)
            __asm__ volatile("dc civac, %0" ::"r"(p) : "memory");
        else
            __asm__ volatile("dc cvac, %0" ::"r"(p) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

void dcache_maintain_phys(uint64_t pa, uint64_t len, bool invalidate) {
    if (in_low_dram_pool(pa, len)) {
        __asm__ volatile("dsb sy" ::: "memory");
        return;
    }
    if (pa >= kMaxDramPhys || len > kMaxDramPhys - pa) return;
    while (len != 0u) {
        uint64_t n = kPhysChunk - (pa & (kPhysChunk - 1u));
        if (n > len) n = len;
        dcache_maintain(kpi_ml_static_ptovirt(pa), n, invalidate);
        pa += n;
        len -= n;
    }
}

bool make_uncached(void *md, size_t capacity) {
    void *va = kpi_IOBufferMemoryDescriptor_getBytesNoCopy(static_cast<IOBufferMemoryDescriptor *>(md));
    const uintptr_t addr = reinterpret_cast<uintptr_t>(va);
    constexpr size_t mask = kHostPageSize - 1u;
    if (!va || (addr & mask) != 0u || capacity == 0u || capacity > SIZE_MAX - mask) {
        klog("[RK3588-USB] DMA buffer %p (%#llx B) not page-granular\n", va,
             static_cast<unsigned long long>(capacity));
        return false;
    }
    const uint64_t len = (capacity + mask) & ~mask;
    dcache_maintain(addr, len, true);
    const IOReturn ret = kpi_IOSetProcessorCacheMode(kpi_kernel_task, addr, len, kIOWriteCombineCache);
    dcache_maintain(addr, len, true);
    if (ret != kIOReturnSuccess) {
        klog("[RK3588-USB] DMA buffer %p pa %#llx +%#llx -> write-combine: %#x\n", va,
             static_cast<unsigned long long>(kpi_IOMemoryDescriptor_getPhysicalAddress(md)),
             static_cast<unsigned long long>(len), static_cast<uint32_t>(ret));
        return false;
    }
    return true;
}

} // namespace

bool dma_enable_high_dram_bounce() noexcept {
    if (g_dma) {
        __atomic_store_n(&ravyn_apple_usb_high_dram_bounce, 1u, __ATOMIC_RELEASE);
        return true;
    }
    auto *state = static_cast<DmaState *>(kpi_IOMallocData(sizeof(DmaState)));
    if (!state) return false;
    mem_zero(state, sizeof(DmaState));
    g_dma_lock = kpi_IOSimpleLockAlloc();
    if (!g_dma_lock) {
        kpi_IOFreeData(state, sizeof(DmaState));
        return false;
    }
    g_pool_md = kpi_IOMemoryDescriptor_withPhysicalAddress(rk3588_dma32::kLowDramPoolPhys,
                                                           rk3588_dma32::kLowDramPoolBytes, kIODirectionInOut);
    if (!g_pool_md) {
        kpi_IOFreeData(state, sizeof(DmaState));
        return false;
    }
    g_pool_map = kpi_IOMemoryDescriptor_map(g_pool_md, kIOMapWriteThruCache);
    if (!g_pool_map) {
        kpi_IOFreeData(state, sizeof(DmaState));
        return false;
    }
    const uintptr_t base_va = kpi_IOMemoryMap_getVirtualAddress(g_pool_map);
    if (!base_va) {
        kpi_IOFreeData(state, sizeof(DmaState));
        return false;
    }
    const bool ok_ring = state->ring_pool.init(
        rk3588_dma32::kLowDramPoolPhys, base_va,
        static_cast<uint32_t>(rk3588_dma32::kRingPoolBytes / rk3588_dma32::kPageSize));
    const bool ok_bounce = state->bounce_pool.init(
        rk3588_dma32::kLowDramPoolPhys + rk3588_dma32::kRingPoolBytes,
        base_va + static_cast<uintptr_t>(rk3588_dma32::kRingPoolBytes),
        static_cast<uint32_t>(rk3588_dma32::kBouncePoolBytes / rk3588_dma32::kPageSize));
    if (!ok_ring || !ok_bounce) {
        kpi_IOFreeData(state, sizeof(DmaState));
        return false;
    }
    g_dma = state;
    __atomic_store_n(&ravyn_apple_usb_high_dram_bounce, 1u, __ATOMIC_RELEASE);
    klog("[RK3588-USB] Low-DRAM 32-bit DMA pool online: PA %#llx +%uMiB -> VA %p (16MiB rings + 48MiB bounce)\n",
         static_cast<unsigned long long>(rk3588_dma32::kLowDramPoolPhys),
         static_cast<unsigned>(rk3588_dma32::kLowDramPoolBytes >> 20), reinterpret_cast<const void *>(base_va));
    return true;
}

void dma_mark_32bit_only() noexcept { g_dma32_only = true; }

} // namespace ravyn::rk3588_usb

using namespace ravyn;
using namespace ravyn::rk3588_usb;

#define MALUM_HOOK __attribute__((section(".text.malum_hooks"), used))

extern "C" MALUM_HOOK bool ravyn_apple_usb_output_host64(void *target, uint64_t address, uint64_t length,
                                                         void *segments, uint32_t index) {
    if (address < kDma32Limit) {
        if (length > kDma32Limit - address) {
            klog("[RK3588-USB] refusing DMA segment crossing 4 GiB: pa=%#llx len=%#llx\n",
                 static_cast<unsigned long long>(address), static_cast<unsigned long long>(length));
            return false;
        }
        dcache_maintain_phys(address, length, true);
        return kpi_IODMACommand_OutputHost64(target, address, length, segments, index);
    }

    if (!__atomic_load_n(&ravyn_apple_usb_high_dram_bounce, __ATOMIC_ACQUIRE)) {
        if (g_dma32_only) {
            klog("[RK3588-USB] refusing DMA segment above 4 GiB on 32-bit xHCI: pa=%#llx len=%#llx\n",
                 static_cast<unsigned long long>(address), static_cast<unsigned long long>(length));
            return false;
        }
        dcache_maintain_phys(address, length, true);
        return kpi_IODMACommand_OutputHost64(target, address, length, segments, index);
    }

    if (length == 0u || address >= kMaxDramPhys || length > kMaxDramPhys - address) {
        klog("[RK3588-USB] refusing out-of-range High-DRAM DMA: pa=%#llx len=%#llx\n",
             static_cast<unsigned long long>(address), static_cast<unsigned long long>(length));
        return false;
    }

    if (!g_dma || !g_dma_lock) return false;
    IOMemoryDescriptor *fmem = cmd_memory_descriptor(target);
    if (fmem && __atomic_load_n(&ravyn_apple_usb_ring_count, __ATOMIC_ACQUIRE) != 0u) {
        rk3588_dma32::RingEntry ring{};
        bool is_ring = false;
        {
            IrqSpinGuard guard;
            if (const auto *r = g_dma->rings.find(fmem)) {
                ring = *r;
                is_ring = true;
            }
        }
        if (is_ring) {
            uint64_t low_pa = 0ULL;
            if (!resolve_ring_dma_pa(ring, fmem, address, length, low_pa)) {
                klog("[RK3588-USB] cannot map ring segment pa=%#llx len=%#llx\n",
                     static_cast<unsigned long long>(address), static_cast<unsigned long long>(length));
                return false;
            }
            __asm__ volatile("dsb sy" ::: "memory");
            return kpi_IODMACommand_OutputHost64(target, low_pa, length, segments, index);
        }
    }

    if (length > rk3588_dma32::kBouncePoolBytes) {
        klog("[RK3588-USB] DMA segment %#llx B exceeds bounce pool\n", static_cast<unsigned long long>(length));
        return false;
    }
    const uint32_t pages =
        static_cast<uint32_t>((length + rk3588_dma32::kPageSize - 1u) / rk3588_dma32::kPageSize);
    rk3588_dma32::Allocation alloc{};
    {
        IrqSpinGuard guard;
        alloc = g_dma->bounce_pool.alloc_pages(pages);
    }
    if (!alloc.valid()) {
        klog("[RK3588-USB] Low-DRAM bounce pool exhausted (need %u pages, %u/%u used)\n", pages,
             g_dma->bounce_pool.used_pages(), g_dma->bounce_pool.total_pages());
        return false;
    }

    const uint32_t dir = fmem ? kpi_IOMemoryDescriptor_getDirection(fmem) : 0u;
    if (dir == 0u || (dir & kIODirectionOut) != 0u) {
        if (!copy_phys_to_va(alloc.va, address, length)) {
            IrqSpinGuard guard;
            g_dma->bounce_pool.free_pages(alloc.pa, alloc.pages);
            return false;
        }
    }
    __asm__ volatile("dsb sy" ::: "memory");

    const rk3588_dma32::BounceEntry entry{target, address, alloc.pa, alloc.va, length, alloc.pages, dir};
    bool added = false;
    {
        IrqSpinGuard guard;
        added = g_dma->bounces.add(entry);
        if (added) {
            __atomic_store_n(&ravyn_apple_usb_bounce_count, g_dma->bounces.count(), __ATOMIC_RELEASE);
        } else {
            g_dma->bounce_pool.free_pages(alloc.pa, alloc.pages);
        }
    }
    if (!added) {
        klog("[RK3588-USB] Low-DRAM bounce table full (count=%u)\n", g_dma->bounces.count());
        return false;
    }

    const bool ok = kpi_IODMACommand_OutputHost64(target, alloc.pa, length, segments, index);
    if (!ok) {
        IrqSpinGuard guard;
        rk3588_dma32::BounceEntry removed{};
        if (g_dma->bounces.remove_by_pa(alloc.pa, removed)) {
            __atomic_store_n(&ravyn_apple_usb_bounce_count, g_dma->bounces.count(), __ATOMIC_RELEASE);
            g_dma->bounce_pool.free_pages(removed.bounce_pa, removed.pages);
        }
    }
    return ok;
}

extern "C" MALUM_HOOK void ravyn_apple_usb_bounce_complete(void *cmd, uint32_t copy_back) {
    if (!cmd || !g_dma || !g_dma_lock) return;
    for (;;) {
        rk3588_dma32::BounceEntry e{};
        {
            IrqSpinGuard guard;
            if (!g_dma->bounces.pop_for_cmd(cmd, e)) break;
            __atomic_store_n(&ravyn_apple_usb_bounce_count, g_dma->bounces.count(), __ATOMIC_RELEASE);
        }
        if (copy_back != 0u && (e.direction == 0u || (e.direction & kIODirectionIn) != 0u)) {
            __asm__ volatile("dsb sy" ::: "memory");
            copy_va_to_phys(e.orig_pa, e.bounce_va, e.length);
        }
        IrqSpinGuard guard;
        g_dma->bounce_pool.free_pages(e.bounce_pa, e.pages);
    }
}

extern "C" MALUM_HOOK IOReturn ravyn_apple_usb_incoherent_io(void *md, uint32_t op, uint64_t offset,
                                                             uint64_t length) {
    if (__atomic_load_n(&ravyn_apple_usb_ring_count, __ATOMIC_ACQUIRE) != 0u && g_dma && g_dma_lock) {
        bool is_ring = false;
        {
            IrqSpinGuard guard;
            is_ring = (g_dma->rings.find(md) != nullptr);
        }
        if (is_ring) {
            __asm__ volatile("dsb sy" ::: "memory");
            return kIOReturnSuccess;
        }
    }
    using GetLength = uint64_t (*)(void *);
    using GetSegment = uint64_t (*)(void *, uint64_t, uint64_t *, uint32_t);
    void *const *vt = *static_cast<void *const *const *>(md);
    const uint64_t total = reinterpret_cast<GetLength>(vt[kpi::kSlotMdGetLength])(md);
    const auto get_segment = reinterpret_cast<GetSegment>(vt[kpi::kSlotMdGetPhysicalSegment]);
    if (offset >= total) return kIOReturnSuccess;
    if (length > total - offset) length = total - offset;
    const bool invalidate = (op == kIOMemoryIncoherentIOFlush);
    while (length != 0u) {
        uint64_t seg = 0u;
        const uint64_t pa = get_segment(md, offset, &seg, kIOMemoryMapperNone);
        if (pa == 0u || seg == 0u) return kIOReturnIOError;
        if (seg > length) seg = length;
        dcache_maintain_phys(pa, seg, invalidate);
        offset += seg;
        length -= seg;
    }
    return kIOReturnSuccess;
}

extern "C" MALUM_HOOK uint64_t ravyn_apple_usb_get_physical_address(void *md) {
    if (__atomic_load_n(&ravyn_apple_usb_ring_count, __ATOMIC_ACQUIRE) != 0u && g_dma && g_dma_lock) {
        IrqSpinGuard guard;
        if (const auto *r = g_dma->rings.find(md)) return r->low_pa;
    }
    const uint64_t pa = kpi_IOMemoryDescriptor_getPhysicalAddress(md);
    if (g_dma32_only && pa >= kDma32Limit) {
        klog("[RK3588-USB] refusing ring/context PA %#llx >= 4 GiB on 32-bit xHCI\n",
             static_cast<unsigned long long>(pa));
        return 0ULL;
    }
    return pa;
}

extern "C" MALUM_HOOK void *ravyn_apple_usb_dma_buffer(void *task, uint32_t options, size_t capacity,
                                                       size_t alignment, uint32_t address_bits,
                                                       void *mapper) {
    if (__atomic_load_n(&ravyn_apple_usb_high_dram_bounce, __ATOMIC_ACQUIRE) != 0u &&
        task == kpi_kernel_task && address_bits <= 32u) {
        void *md = kpi_AppleUSBHostDMABufferMemoryDescriptor_inTaskWithOptions(task, options, capacity,
                                                                               alignment, 64u, mapper);
        if (!md) return nullptr;
        if (!alloc_low_ring_backing(md, capacity, alignment)) {
            kpi_OSObject_release(static_cast<OSObject *>(md));
            return nullptr;
        }
        return md;
    }
    void *md = kpi_AppleUSBHostDMABufferMemoryDescriptor_inTaskWithOptions(task, options, capacity, alignment,
                                                                           address_bits, mapper);
    if (md && task == kpi_kernel_task && !make_uncached(md, capacity)) {
        klog("[RK3588-USB] cannot remap DMA ring write-combine; refusing buffer\n");
        kpi_OSObject_release(static_cast<OSObject *>(md));
        return nullptr;
    }
    return md;
}

extern "C" MALUM_HOOK void *ravyn_apple_usb_iobuf_physmask(void *task, uint32_t options, size_t capacity,
                                                           uint64_t physical_mask) {
    if (__atomic_load_n(&ravyn_apple_usb_high_dram_bounce, __ATOMIC_ACQUIRE) != 0u &&
        task == kpi_kernel_task && physical_mask != 0ULL && physical_mask < kDma32Limit) {
        const uint64_t req_align = physical_mask & (~physical_mask + 1ULL);
        const uint64_t high_mask = physical_mask | 0xFFFFFFFF00000000ULL;
        void *md = kpi_IOBufferMemoryDescriptor_inTaskWithPhysicalMask(task, options, capacity, high_mask);
        if (!md) return nullptr;
        if (!alloc_low_ring_backing(md, capacity, static_cast<size_t>(req_align))) {
            kpi_OSObject_release(static_cast<OSObject *>(md));
            return nullptr;
        }
        return md;
    }
    return kpi_IOBufferMemoryDescriptor_inTaskWithPhysicalMask(task, options, capacity, physical_mask);
}

extern "C" MALUM_HOOK uintptr_t ravyn_apple_usb_lookup_ring_va(void *md) {
    if (!md || !g_dma || !g_dma_lock) return kNotOurRing;
    IrqSpinGuard guard;
    const auto *r = g_dma->rings.find(md);
    return r ? r->low_va : kNotOurRing;
}

extern "C" MALUM_HOOK uintptr_t ravyn_apple_usb_lookup_ring_va_range(void *md, size_t start, size_t length) {
    if (!md || !g_dma || !g_dma_lock) return kNotOurRing;
    IrqSpinGuard guard;
    const auto *r = g_dma->rings.find(md);
    if (!r) return kNotOurRing;
    if (start > r->size || length > r->size - start) return 0u;
    return r->low_va + start;
}

extern "C" MALUM_HOOK uint64_t ravyn_apple_usb_dmabuf_segment(void *md, uint64_t offset, uint64_t *length,
                                                              uint32_t) {
    if (!md || !g_dma || !g_dma_lock) return kNotOurRing;
    IrqSpinGuard guard;
    const auto *r = g_dma->rings.find(md);
    if (!r) return kNotOurRing;
    if (offset >= r->size) {
        if (length) *length = 0u;
        return 0ULL;
    }
    if (length) *length = r->size - offset;
    return r->low_pa + offset;
}

extern "C" MALUM_HOOK void ravyn_apple_usb_release_ring(void *md) {
    if (!md || !g_dma || !g_dma_lock) return;
    IrqSpinGuard guard;
    rk3588_dma32::RingEntry removed{};
    if (g_dma->rings.remove(md, removed)) {
        __atomic_store_n(&ravyn_apple_usb_ring_count, g_dma->rings.count(), __ATOMIC_RELEASE);
        g_dma->ring_pool.free_pages(removed.low_pa, removed.pages);
    }
}

__asm__(
    ".pushsection .text.malum_hooks,\"ax\"\n"
    ".p2align 2\n"
    ".globl ravyn_apple_usb_setspec_hook\n"
    "ravyn_apple_usb_setspec_hook:\n"
    "  adrp x16, ravyn_apple_usb_output_host64\n"
    "  add  x16, x16, :lo12:ravyn_apple_usb_output_host64\n"
    "  cmp  x1, x16\n"
    "  b.ne 1f\n"
    "  and  w3, w3, #0xfffffff0\n"
    "  orr  w3, w3, #2\n"
    "  adrp x16, ravyn_apple_usb_high_dram_bounce\n"
    "  ldrb w17, [x16, :lo12:ravyn_apple_usb_high_dram_bounce]\n"
    "  cbz  w17, 1f\n"
    "  cbz  x2, 1f\n"
    "  sub  sp, sp, #80\n"
    "  stp  x29, x30, [sp, #64]\n"
    "  add  x29, sp, #64\n"
    "  ldp  x16, x17, [x2, #0]\n"
    "  stp  x16, x17, [sp, #0]\n"
    "  ldp  x16, x17, [x2, #16]\n"
    "  stp  x16, x17, [sp, #16]\n"
    "  ldp  x16, x17, [x2, #32]\n"
    "  stp  x16, x17, [sp, #32]\n"
    "  ldp  x16, x17, [x2, #48]\n"
    "  stp  x16, x17, [sp, #48]\n"
    "  mov  w16, #64\n"
    "  strb w16, [sp, #1]\n"
    "  mov  x2, sp\n"
    "  bl   kpi_IODMACommand_setSpecification + 4\n"
    "  ldp  x29, x30, [sp, #64]\n"
    "  add  sp, sp, #80\n"
    "  ret\n"
    "1:\n"
    "  b    kpi_IODMACommand_setSpecification + 4\n"
    "\n"
    ".globl ravyn_apple_usb_prepare_hook\n"
    "ravyn_apple_usb_prepare_hook:\n"
    "  ldr  x16, [x0, #80]\n"
    "  adrp x17, ravyn_apple_usb_output_host64\n"
    "  add  x17, x17, :lo12:ravyn_apple_usb_output_host64\n"
    "  cmp  x16, x17\n"
    "  b.ne 1f\n"
    "  mov  w3, #1\n"
    "  ldr  w16, [x0, #104]\n"
    "  cbnz w16, 1f\n"
    "  adrp x16, ravyn_apple_usb_bounce_count\n"
    "  ldr  w17, [x16, :lo12:ravyn_apple_usb_bounce_count]\n"
    "  cbz  w17, 1f\n"
    "  stp  x29, x30, [sp, #-64]!\n"
    "  mov  x29, sp\n"
    "  stp  x0, x1, [sp, #16]\n"
    "  stp  x2, x3, [sp, #32]\n"
    "  str  x4, [sp, #48]\n"
    "  mov  w1, #0\n"
    "  bl   ravyn_apple_usb_bounce_complete\n"
    "  ldp  x0, x1, [sp, #16]\n"
    "  ldp  x2, x3, [sp, #32]\n"
    "  ldr  x4, [sp, #48]\n"
    "  ldp  x29, x30, [sp], #64\n"
    "1:\n"
    "  b    kpi_IODMACommand_prepare + 4\n"
    "\n"
    ".globl ravyn_apple_usb_complete_hook\n"
    "ravyn_apple_usb_complete_hook:\n"
    "  ldr  x16, [x0, #80]\n"
    "  adrp x17, ravyn_apple_usb_output_host64\n"
    "  add  x17, x17, :lo12:ravyn_apple_usb_output_host64\n"
    "  cmp  x16, x17\n"
    "  b.ne 1f\n"
    "  mov  w1, #1\n"
    "  ldr  w8, [x0, #104]\n"
    "  cmp  w8, #1\n"
    "  b.ne 2f\n"
    "  adrp x16, ravyn_apple_usb_bounce_count\n"
    "  ldr  w17, [x16, :lo12:ravyn_apple_usb_bounce_count]\n"
    "  cbz  w17, 2f\n"
    "  stp  x29, x30, [sp, #-48]!\n"
    "  mov  x29, sp\n"
    "  stp  x0, x1, [sp, #16]\n"
    "  str  x2, [sp, #32]\n"
    "  mov  w1, #1\n"
    "  bl   ravyn_apple_usb_bounce_complete\n"
    "  ldp  x0, x1, [sp, #16]\n"
    "  ldr  x2, [sp, #32]\n"
    "  ldp  x29, x30, [sp], #48\n"
    "1:\n"
    "  ldr  w8, [x0, #104]\n"
    "2:\n"
    "  b    kpi_IODMACommand_complete + 4\n"
    "\n"
    ".globl ravyn_apple_usb_perfop_hook\n"
    "ravyn_apple_usb_perfop_hook:\n"
    "  sub  w16, w1, #1\n"
    "  cmp  w16, #1\n"
    "  b.ls ravyn_apple_usb_incoherent_io\n"
    "  b    kpi_IOMemoryDescriptor_performOperation + 4\n"
    "\n"
    ".globl ravyn_apple_usb_dmabuf_segment_hook\n"
    "ravyn_apple_usb_dmabuf_segment_hook:\n"
    "  adrp x16, ravyn_apple_usb_ring_count\n"
    "  ldr  w17, [x16, :lo12:ravyn_apple_usb_ring_count]\n"
    "  cbz  w17, 1f\n"
    "  stp  x29, x30, [sp, #-48]!\n"
    "  mov  x29, sp\n"
    "  stp  x0, x1, [sp, #16]\n"
    "  stp  x2, x3, [sp, #32]\n"
    "  bl   ravyn_apple_usb_dmabuf_segment\n"
    "  cmp  x0, #1\n"
    "  b.eq 2f\n"
    "  ldp  x29, x30, [sp], #48\n"
    "  ret\n"
    "2:\n"
    "  ldp  x0, x1, [sp, #16]\n"
    "  ldp  x2, x3, [sp, #32]\n"
    "  ldp  x29, x30, [sp], #48\n"
    "1:\n"
    "  b    kpi_AppleUSBHostDMABufferMemoryDescriptor_getPhysicalSegment + 4\n"
    "\n"
    ".globl ravyn_apple_usb_get_bytes_hook\n"
    "ravyn_apple_usb_get_bytes_hook:\n"
    "  adrp x16, ravyn_apple_usb_ring_count\n"
    "  ldr  w17, [x16, :lo12:ravyn_apple_usb_ring_count]\n"
    "  cbz  w17, 1f\n"
    "  stp  x29, x30, [sp, #-32]!\n"
    "  mov  x29, sp\n"
    "  str  x0, [sp, #16]\n"
    "  bl   ravyn_apple_usb_lookup_ring_va\n"
    "  cmp  x0, #1\n"
    "  b.eq 2f\n"
    "  ldp  x29, x30, [sp], #32\n"
    "  ret\n"
    "2:\n"
    "  ldr  x0, [sp, #16]\n"
    "  ldp  x29, x30, [sp], #32\n"
    "1:\n"
    "  ldrb w8, [x0, #224]\n"
    "  b    kpi_IOBufferMemoryDescriptor_getBytesNoCopy + 4\n"
    "\n"
    ".globl ravyn_apple_usb_get_bytes_range_hook\n"
    "ravyn_apple_usb_get_bytes_range_hook:\n"
    "  adrp x16, ravyn_apple_usb_ring_count\n"
    "  ldr  w17, [x16, :lo12:ravyn_apple_usb_ring_count]\n"
    "  cbz  w17, 1f\n"
    "  stp  x29, x30, [sp, #-48]!\n"
    "  mov  x29, sp\n"
    "  stp  x0, x1, [sp, #16]\n"
    "  str  x2, [sp, #32]\n"
    "  bl   ravyn_apple_usb_lookup_ring_va_range\n"
    "  cmp  x0, #1\n"
    "  b.eq 2f\n"
    "  ldp  x29, x30, [sp], #48\n"
    "  ret\n"
    "2:\n"
    "  ldp  x0, x1, [sp, #16]\n"
    "  ldr  x2, [sp, #32]\n"
    "  ldp  x29, x30, [sp], #48\n"
    "1:\n"
    "  ldrb w8, [x0, #224]\n"
    "  b    kpi_IOBufferMemoryDescriptor_getBytesNoCopy_range + 4\n"
    "\n"
    ".globl ravyn_apple_usb_iobuf_free_hook\n"
    "ravyn_apple_usb_iobuf_free_hook:\n"
    "  adrp x16, ravyn_apple_usb_ring_count\n"
    "  ldr  w17, [x16, :lo12:ravyn_apple_usb_ring_count]\n"
    "  cbz  w17, 1f\n"
    "  stp  x29, x30, [sp, #-32]!\n"
    "  mov  x29, sp\n"
    "  str  x0, [sp, #16]\n"
    "  bl   ravyn_apple_usb_release_ring\n"
    "  ldr  x0, [sp, #16]\n"
    "  ldp  x29, x30, [sp], #32\n"
    "1:\n"
    "  b    kpi_IOBufferMemoryDescriptor_free + 4\n"
    ".popsection\n");
