/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission. */
#include "wifi_native_scan_worker.hpp"

namespace malum::wifi_native::native {

void ScanEvents::report(const ScanBss &bss) noexcept {
    if (completed_ || !post_) return;
    const auto bytes = write_wcl_beacon(bss, storage_, sizeof(storage_));
    if (bytes) post_(context_, kWclBeacon, {storage_, bytes});
}

void ScanEvents::complete(uint32_t status) noexcept {
    if (completed_ || !post_) return;
    completed_ = true;
    store_le32(storage_, status);
    post_(context_, kWclScanDone, {storage_, sizeof(status)});
}

} // namespace malum::wifi_native::native
