// SPDX-License-Identifier: MIT
/* RK3588 Apple USB 3.0 non-coherent 32-bit DMA maintenance hooks for core/kext/apple_usb_patches.py.
 *
 * RK3588 DWC3 controllers report HCCPARAMS1.AC64=0 (32-bit DMA only) and perform non-coherent
 * 1:1 DRAM accesses. When macOS RAM sits below 4 GiB, transfers run zero-copy with explicit
 * D-cache clean/invalidate maintenance and write-combine ring mappings; any segment >= 4 GiB on a
 * 32-bit controller is explicitly refused rather than silently truncated.
 */

#include <stddef.h>
#include <stdint.h>

#include "vma2_kpi.hpp"

extern "C" {
bool kpi_IODMACommand_OutputHost64(void *target, uint64_t address, uint64_t length, void *segments,
                                   uint32_t index);
uint64_t kpi_IOMemoryDescriptor_getPhysicalAddress(void *md);
void *kpi_AppleUSBHostDMABufferMemoryDescriptor_inTaskWithOptions(void *task, uint32_t options,
                                                                  size_t capacity, size_t alignment,
                                                                  uint32_t address_bits, void *mapper);
malum::IOReturn kpi_IOSetProcessorCacheMode(malum::task_t task, uintptr_t address, uint64_t length,
                                            uint32_t cache_mode);
extern malum::task_t kpi_kernel_task;
uintptr_t kpi_ml_static_ptovirt(uint64_t paddr);
}

namespace malum::rk3588_usb3 {
namespace {

constexpr uint64_t kDma32Limit = 0x100000000ULL;
constexpr uint64_t kPhysChunk = 0x4000u;
constexpr uint32_t kIOWriteCombineCache = 4u;
constexpr uint32_t kIOMemoryIncoherentIOFlush = 1u;
constexpr uint32_t kIOMemoryMapperNone = 0x800u;

bool g_dma32_only;

void dcache_maintain(uintptr_t va, uint64_t len, bool invalidate) noexcept {
    uint64_t ctr = 0u;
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

bool dcache_maintain_phys(uint64_t pa, uint64_t len, bool invalidate) noexcept {
    if (len > UINT64_MAX - pa) return false;
    while (len != 0u) {
        uint64_t n = kPhysChunk - (pa & (kPhysChunk - 1u));
        if (n > len) n = len;
        const uintptr_t va = kpi_ml_static_ptovirt(pa);
        if (va == 0u) return false;
        dcache_maintain(va, n, invalidate);
        pa += n;
        len -= n;
    }
    return true;
}

bool make_uncached(void *md, size_t capacity) noexcept {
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
        klog("[RK3588-USB] DMA buffer %p pa %#llx +%#llx -> write-combine failed: %#x\n", va,
             static_cast<unsigned long long>(kpi_IOMemoryDescriptor_getPhysicalAddress(md)),
             static_cast<unsigned long long>(len), static_cast<uint32_t>(ret));
        return false;
    }
    return true;
}

} // namespace

void dma_mark_32bit_only() noexcept {
    g_dma32_only = true;
}

} // namespace malum::rk3588_usb3

using namespace malum;
using namespace malum::rk3588_usb3;

#define MALUM_HOOK __attribute__((section(".text.malum_hooks"), used))

extern "C" MALUM_HOOK bool malum_apple_usb_output_host64(void *target, uint64_t address, uint64_t length,
                                                         void *segments, uint32_t index) {
    if (g_dma32_only && (address >= kDma32Limit || length > kDma32Limit - address)) {
        klog("[RK3588-USB] refusing DMA segment crossing/above 4 GiB: pa=%#llx len=%#llx\n",
             static_cast<unsigned long long>(address), static_cast<unsigned long long>(length));
        return false;
    }
    if (!dcache_maintain_phys(address, length, true)) return false;
    return kpi_IODMACommand_OutputHost64(target, address, length, segments, index);
}

extern "C" MALUM_HOOK IOReturn malum_apple_usb_incoherent_io(void *md, uint32_t op, uint64_t offset,
                                                             uint64_t length) {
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
        if (!dcache_maintain_phys(pa, seg, invalidate)) return kIOReturnIOError;
        offset += seg;
        length -= seg;
    }
    return kIOReturnSuccess;
}

extern "C" MALUM_HOOK uint64_t malum_apple_usb_get_physical_address(void *md) {
    const uint64_t pa = kpi_IOMemoryDescriptor_getPhysicalAddress(md);
    if (g_dma32_only && pa >= kDma32Limit) {
        klog("[RK3588-USB] refusing ring/context PA %#llx >= 4 GiB on 32-bit xHCI\n",
             static_cast<unsigned long long>(pa));
        return 0ULL;
    }
    return pa;
}

extern "C" MALUM_HOOK void *malum_apple_usb_dma_buffer(void *task, uint32_t options, size_t capacity,
                                                       size_t alignment, uint32_t address_bits,
                                                       void *mapper) {
    void *md = kpi_AppleUSBHostDMABufferMemoryDescriptor_inTaskWithOptions(task, options, capacity, alignment,
                                                                           address_bits, mapper);
    if (md && task == kpi_kernel_task && !make_uncached(md, capacity)) {
        klog("[RK3588-USB] cannot remap DMA ring write-combine; refusing buffer\n");
        kpi_OSObject_release(static_cast<OSObject *>(md));
        return nullptr;
    }
    return md;
}

__asm__(".pushsection .text.malum_hooks,\"ax\"\n"
        ".p2align 2\n"
        ".globl malum_apple_usb_setspec_hook\n"
        "malum_apple_usb_setspec_hook:\n"
        "  adrp x16, malum_apple_usb_output_host64\n"
        "  add  x16, x16, :lo12:malum_apple_usb_output_host64\n"
        "  cmp  x1, x16\n"
        "  b.ne 1f\n"
        "  and  w3, w3, #0xfffffff0\n"
        "  orr  w3, w3, #2\n"
        "1:\n"
        "  b    kpi_IODMACommand_setSpecification + 4\n"
        "\n"
        ".globl malum_apple_usb_prepare_hook\n"
        "malum_apple_usb_prepare_hook:\n"
        "  ldr  x16, [x0, #80]\n"
        "  adrp x17, malum_apple_usb_output_host64\n"
        "  add  x17, x17, :lo12:malum_apple_usb_output_host64\n"
        "  cmp  x16, x17\n"
        "  b.ne 1f\n"
        "  mov  w3, #1\n"
        "1:\n"
        "  b    kpi_IODMACommand_prepare + 4\n"
        "\n"
        ".globl malum_apple_usb_complete_hook\n"
        "malum_apple_usb_complete_hook:\n"
        "  ldr  x16, [x0, #80]\n"
        "  adrp x17, malum_apple_usb_output_host64\n"
        "  add  x17, x17, :lo12:malum_apple_usb_output_host64\n"
        "  cmp  x16, x17\n"
        "  b.ne 1f\n"
        "  mov  w1, #1\n"
        "1:\n"
        "  ldr  w8, [x0, #104]\n"
        "  b    kpi_IODMACommand_complete + 4\n"
        "\n"
        ".globl malum_apple_usb_perfop_hook\n"
        "malum_apple_usb_perfop_hook:\n"
        "  sub  w16, w1, #1\n"
        "  cmp  w16, #1\n"
        "  b.ls malum_apple_usb_incoherent_io\n"
        "  b    kpi_IOMemoryDescriptor_performOperation + 4\n"
        "\n"
        /* Zero-copy 32-bit DMA path: pass through directly to AppleUSBHostDMABufferMemoryDescriptor. */
        ".globl malum_apple_usb_dmabuf_segment_hook\n"
        "malum_apple_usb_dmabuf_segment_hook:\n"
        "  b    kpi_AppleUSBHostDMABufferMemoryDescriptor_getPhysicalSegment + 4\n"
        ".popsection\n");
