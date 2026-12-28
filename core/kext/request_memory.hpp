// SPDX-License-Identifier: MIT
#pragma once

#include "vma2_kpi.hpp"

/* Physical addresses of memory descriptors that other parts of the system hand to a driver. */
namespace malum::request_memory {

/* Whether segment() may be called on md. IOKit wraps a request's buffer in an IOSubMemoryDescriptor (or its
 * subclass IOBreaker) to split a request that is larger than the driver's limit and to clip one at the end
 * of the medium. Copy the data of any other type with readBytes/writeBytes. */
inline bool has_segments(const IOMemoryDescriptor *md) noexcept {
    const auto *object = reinterpret_cast<const OSObject *>(md);
    return object && (kpi_OSMetaClassBase_metaCast(object, "IOGeneralMemoryDescriptor") ||
                      kpi_OSMetaClassBase_metaCast(object, "IOSubMemoryDescriptor"));
}

/* The physical address at offset, and how many bytes are contiguous from there. The type's own
 * getPhysicalSegment has to be called, and with kIOMemoryMapperNone: without that option the kernel panics
 * ("fMapped") for every type that isn't an IOGeneralMemoryDescriptor. The Pi has no IOMMU mapper, so the
 * addresses are the same. */
inline uint64_t segment(IOMemoryDescriptor *md, IOByteCount offset, IOByteCount *length) noexcept {
    using GetSegment = uint64_t (*)(IOMemoryDescriptor *, IOByteCount, IOByteCount *, uint32_t);
    constexpr uint32_t kIOMemoryMapperNone = 0x800u;
    void *const *vtable = *reinterpret_cast<void *const *const *>(md);
    return reinterpret_cast<GetSegment>(vtable[kpi::kSlotMdGetPhysicalSegment])(md, offset, length,
                                                                                kIOMemoryMapperNone);
}

} // namespace malum::request_memory
