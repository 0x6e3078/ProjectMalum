#pragma once
/* SPDX-License-Identifier: MIT */

namespace malum {

/* What a driver knows about a device's access to some memory. Functions that free or reuse memory a device was
 * given ask for one, so that each caller has to say how it knows: the device stopped, confirmed a command or
 * forgot the address. Without that the memory has to stay as it is, even if that means it is lost. */
class DeviceDone {
  public:
    static constexpr DeviceDone when(bool confirmed) noexcept { return DeviceDone{confirmed}; }
    /* The device was never told about the memory. */
    static constexpr DeviceDone never_given() noexcept { return DeviceDone{true}; }
    constexpr explicit operator bool() const noexcept { return done_; }

  private:
    constexpr explicit DeviceDone(bool done) noexcept : done_(done) {}
    bool done_;
};

} // namespace malum
