#pragma once
#include "v3d71_hw.hpp"

namespace malum::v3d_svc {

inline bool valid_wait_input(const uint64_t *in, uint32_t count) noexcept {
    return in && (count == 2 || (count == 3 && in[2] == MALUM_WAIT_RELEASE)) && in[0] != 0;
}

// Metal pads all requests to five words. A completion sequence may use all 64 bits.
// Operation 3 is operation 0 for a driver that maps all MALUM_DISPLAY_BUFFERS buffers.
inline bool valid_direct_input(const uint64_t *in, uint32_t count) noexcept {
    if (!in || count < 3 || count > 6 || in[0] > 4 || (in[1] | in[2]) > UINT32_MAX) return false;
    if (in[0] == 0 || in[0] == 3)
        return count >= 5 && (in[3] | in[4]) <= UINT32_MAX && (count < 6 || in[5] < 2);
    if (count > 5) return false;
    if (in[0] == 4) return !in[2];
    return in[2] < MALUM_DISPLAY_BUFFERS && (count < 5 || in[4] < 2) && (in[0] == 1 || count < 4 || !in[3]);
}

inline IOReturn completion(bool finished) noexcept {
    return finished ? kIOReturnSuccess : kIOReturnIOError;
}

inline IOReturn completion(v3d::V2Result result) noexcept {
    using Status = v3d::V2Result;
    switch (result) {
    case Status::kOk:
        return kIOReturnSuccess;
    case Status::kRejected:
        return static_cast<IOReturn>(0xe00002e2U); // kIOReturnNotPermitted
    case Status::kQueueFull:
        return kIOReturnBusy;
    case Status::kOffline:
        return kIOReturnNotReady;
    case Status::kBadArgs:
        return kIOReturnBadArgument;
    }
    return kIOReturnBadArgument;
}

// Infer the wire size and completion contract directly from the engine entry point.
// Queued work needs a receipt. A synchronous caller can discard its duration.
// Inlined, the compiler merges what the variants have in common; as functions they are larger.
template <class Result, class Job>
__attribute__((always_inline)) inline IOReturn submit(IOExternalMethodArguments &request, uintptr_t owner,
                                                      Result (*run)(const Job &, uintptr_t,
                                                                    uint64_t *) noexcept) noexcept {
    const bool output = request.scalarOutput && request.scalarOutputCount;
    if (!request.structureInput || request.structureInputSize < sizeof(Job) ||
        (__is_same(Result, v3d::V2Result) && !output))
        return kIOReturnBadArgument;

    Job copy;
    mem_copy(&copy, request.structureInput, sizeof copy);
    uint64_t value = 0;
    const auto status = completion(run(copy, owner, &value));
    if (status == kIOReturnSuccess && output) {
        request.scalarOutput[0] = value;
        request.scalarOutputCount = 1;
    }
    return status;
}

// Check reply capacity before creating a buffer, even if the operation may hit a cache.
template <class Acquire>
IOReturn publish_buffer(IOExternalMethodArguments &request, IOReturn failure, Acquire acquire) noexcept {
    if (!request.scalarOutput || request.scalarOutputCount < 3) return kIOReturnBadArgument;
    v3d::BoCreateResult result{};
    if (!acquire(result)) return failure;
    request.scalarOutput[0] = result.handle;
    request.scalarOutput[1] = result.gpu_va;
    request.scalarOutput[2] = result.aligned_size;
    request.scalarOutputCount = 3;
    return kIOReturnSuccess;
}

} // namespace malum::v3d_svc
