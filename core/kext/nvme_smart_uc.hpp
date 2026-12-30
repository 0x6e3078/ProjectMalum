#pragma once
/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission.
 *
 * NVMe SMART / Health Information IOUserClient (`MalumPi5NVMeSMARTClient`) for macOS
 * `NVMeSMARTLib.plugin` (Stats, smartctl, and IOKit SMART consumers).
 *
 * Pure request decoding, uncached DMA snapshotting, and 30 s rate-limited health caching
 * live in this header (freestanding, zero kernel headers) so host tests exercise them
 * directly. Shares `SmartHealth` and `decode_smart_log()` with `nvme_smart.hpp`.
 */

#include "nvme_smart.hpp"
#include <stdint.h>

namespace malum {
struct IOService;
} // namespace malum

namespace malum::nvme::smart {

/* NVMeSMARTLib.plugin on macOS 26B131. The plug-in passes userspace output addresses
 * in the request, even for SMARTReadData. Only kpi_copyout() may write to them. */
inline constexpr uint32_t kClientType = 12u;
inline constexpr uint32_t kHealthSize = 512u;
inline constexpr uint32_t kIdentifySize = 4096u;
inline constexpr uint64_t kRefreshIntervalUs = 30000000ULL;
/* How long the drive has for its health log: as long as for a read or write. No answer means a controller reset, and a
 * drive that is only busy with itself for a moment shouldn't get one because of a question that can wait. */
inline constexpr uint64_t kHealthTimeoutUs = 5000000ULL;

inline constexpr int32_t kRetSuccess = 0;
inline constexpr int32_t kRetBadArgument = static_cast<int32_t>(0xe00002c2U);
inline constexpr int32_t kRetUnsupported = static_cast<int32_t>(0xe00002c7U);

inline constexpr char kPluginUuid[] = "AA0FA6F9-C2D6-457F-B10B-59A13253292F";
inline constexpr char kPluginName[] = "NVMeSMARTLib.plugin";

enum class Read : uint8_t { health, warning, controller, first_namespace };

struct Request {
    Read read;
    uint64_t destination;
    uint32_t size;
};

namespace detail {
inline constexpr uint32_t le32(const uint8_t *p) noexcept {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}
inline constexpr uint64_t le64(const uint8_t *p) noexcept {
    uint64_t v = 0ULL;
    for (uint32_t i = 0u; i < 8u; ++i)
        v |= static_cast<uint64_t>(p[i]) << (i * 8u);
    return v;
}
} // namespace detail

template <class Args> inline int32_t decode(uint32_t selector, const Args &a, Request &out) noexcept {
    if (a.asyncWakePort || a.structureInputDescriptor || a.structureOutputDescriptor ||
        a.structureOutputSize) {
        return kRetBadArgument;
    }
    if (selector == 18u) { /* GetCriticalWarning */
        if (a.scalarInputCount || a.structureInputSize || a.scalarOutputCount != 1u || !a.scalarOutput) {
            return kRetBadArgument;
        }
        out = {Read::warning, 0ULL, 0u};
        return kRetSuccess;
    }
    if (a.scalarOutputCount) return kRetBadArgument;
    if (selector == 0u) { /* SMARTReadData */
        if (a.scalarInputCount != 1u || !a.scalarInput || a.structureInputSize) {
            return kRetBadArgument;
        }
        out = {Read::health, a.scalarInput[0], kHealthSize};
    } else {
        if (selector != 1u && selector != 5u) return kRetUnsupported;
        const uint32_t expected_size = (selector == 1u) ? 12u : 16u;
        if (a.scalarInputCount || !a.structureInput || a.structureInputSize != expected_size) {
            return kRetBadArgument;
        }
        /* Packed little-endian fields. Never assume alignment of an inline request. */
        const auto *in = static_cast<const uint8_t *>(a.structureInput);
        const uint64_t address = detail::le64(in);
        const uint32_t id = detail::le32(in + 8u);
        if (selector == 1u) { /* GetIdentifyData: controller (0) or first namespace (1) */
            if (id > 1u) return kRetUnsupported;
            out = {id ? Read::first_namespace : Read::controller, address, kIdentifySize};
        } else { /* GetLogPage: SMART / Health Information (log id 2). NUMD is 0-based. */
            if (id != 2u) return kRetUnsupported;
            const uint32_t numd = detail::le32(in + 12u);
            if (numd >= kHealthSize / 4u) return kRetBadArgument;
            out = {Read::health, address, (numd + 1u) * 4u};
        }
    }
    return out.destination ? kRetSuccess : kRetBadArgument;
}

template <unsigned N> inline void snapshot(uint8_t (&output)[N], const volatile uint8_t *dma) noexcept {
    for (unsigned i = 0u; i < N; ++i)
        output[i] = dma[i];
}

/* Access only under the controller lock. Rate-limits failed samples too,
 * without turning an old successful log into a healthy current reading. */
struct HealthLog {
    uint8_t bytes[kHealthSize];
    uint64_t next_us;
    bool available;

    template <class Fetch> bool sample(uint64_t now_us, SmartHealth &summary, Fetch fetch) noexcept {
        if (now_us < next_us) return available;
        next_us = now_us + kRefreshIntervalUs;
        const volatile uint8_t *page = fetch();
        available = (page != nullptr);
        if (available) {
            snapshot(bytes, page);
            summary = decode_smart_log(bytes);
        }
        return available;
    }
};

struct Backend {
    void *ctx;
    /* Acquire controller lock, verify online, and return pointer to immutable 4096-byte
     * Identify Controller (is_ns=false) or Namespace 1 (is_ns=true) snapshot, or nullptr. */
    const uint8_t *(*get_identify)(void *ctx, bool is_ns) noexcept;
    /* Acquire controller lock, verify online, sample SMART log if stale, copy up to copy_size
     * bytes into out_buf (if non-null), and write summary_out (if non-null).
     * Returns kIOReturnSuccess, kIOReturnOffline, or kIOReturnIOError. */
    int32_t (*read_health)(void *ctx, uint8_t *out_buf, uint32_t copy_size,
                           SmartHealth *summary_out) noexcept;
};

/* Register MalumPi5NVMeSMARTClient OSMetaClass (call inside OSMetaClass preModLoad). */
bool init_metaclass() noexcept;

/* Clone IOUserClient vtable, publish IOCFPlugInTypes + NVMe SMART Capable on `block`,
 * and install newUserClient5/4 hooks on `blk_vptr`. */
bool publish(malum::IOService *block, uint64_t *blk_vptr, const Backend &backend) noexcept;

} // namespace malum::nvme::smart
