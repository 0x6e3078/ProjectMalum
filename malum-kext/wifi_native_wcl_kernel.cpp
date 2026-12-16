/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission. */
#include "wifi_native_wcl_kernel.hpp"
#include "vma2_kpi.hpp"

namespace ravyn::wifi_native::native {

namespace {

struct ScanMessage {
    const WclKernelTarget &target;
    uint32_t type;
    ByteView payload;
};

IOReturn queue_scan_message(OSObject *, void *opaque, void *, void *, void *) noexcept {
    const auto &message = *static_cast<const ScanMessage *>(opaque);
    // The stock post office checks the work-loop gate before copying the payload.
    kpi_IO80211Controller_postMessage(
        message.target.controller, reinterpret_cast<ravyn::IO80211SkywalkInterface *>(message.target.station),
        message.type, const_cast<uint8_t *>(message.payload.bytes), message.payload.count, true);
    return kIOReturnSuccess;
}

} // namespace

void post_stock_scan_event(void *context, uint32_t type, ByteView payload) noexcept {
    const auto &target = *static_cast<const WclKernelTarget *>(context);
    ScanMessage message{target, type, payload};
    const auto result =
        kpi_IO80211CommandGate_runAction(reinterpret_cast<ravyn::IO80211CommandGate *>(target.gate),
                                         queue_scan_message, &message, nullptr, nullptr, nullptr);
    if (result != kIOReturnSuccess)
        klog("[RAVYN-WIFI-NATIVE] native WCL event gate type=0x%x rc=0x%x\n", type,
             static_cast<uint32_t>(result));
}

} // namespace ravyn::wifi_native::native
