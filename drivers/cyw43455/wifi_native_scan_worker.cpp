/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission. */
#include "wifi_native_scan_worker.hpp"
#include "cyw43455_link.hpp"

namespace malum::wifi_native::native {

bool run_passive_wcl_scan(ControlLink &radio, ScanEvents &events) noexcept {
    const auto report = [](void *context, const ScanBss &bss) {
        static_cast<ScanEvents *>(context)->report(bss);
    };
    ControlLink::ScanCompletion completion{};
    const bool success = radio.passive_scan(nullptr, report, &events, &completion);
    constexpr uint32_t io_return_error = 0xe00002bcu; // kIOReturnError
    uint32_t status = 0;
    if (!success)
        status = completion.received && completion.firmware_status
                     ? wcl_scan_status(completion.firmware_status)
                     : io_return_error;
    events.complete(status);
    return success;
}

} // namespace malum::wifi_native::native
