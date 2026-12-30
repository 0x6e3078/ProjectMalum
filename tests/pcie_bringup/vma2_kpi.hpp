#pragma once
/* Host stand-in for malum_vma2_kpi.hpp providing only what pcie_bringup_bcm2712 uses. */

#include <stddef.h>
#include <stdint.h>

namespace malum {

enum class MmioBlock : uint32_t {
    Controller = 0,
    Rescal = 1,
    Reset = 2,
};

struct MmioModel {
    virtual ~MmioModel() = default;
    virtual uint32_t rd32(MmioBlock block, uint32_t off) noexcept = 0;
    virtual void wr32(MmioBlock block, uint32_t off, uint32_t val) noexcept = 0;
    virtual uint16_t rd16(MmioBlock block, uint32_t off) noexcept = 0;
    virtual void wr16(MmioBlock block, uint32_t off, uint16_t val) noexcept = 0;
};

class MmioRegion {
  public:
    MmioRegion() noexcept = default;
    MmioRegion(MmioBlock id, MmioModel *model) noexcept : id_(id), model_(model) {}

    MmioBlock id() const noexcept { return id_; }

    uint16_t rd16(uint32_t off) const noexcept {
        return model_ ? model_->rd16(id_, off) : static_cast<uint16_t>(0xffffu);
    }

    void wr16(uint32_t off, uint16_t val) const noexcept {
        if (model_) {
            model_->wr16(id_, off, val);
        }
    }

    uint32_t rd32(uint32_t off) const noexcept { return model_ ? model_->rd32(id_, off) : 0xffffffffu; }

    void wr32(uint32_t off, uint32_t val) const noexcept {
        if (model_) {
            model_->wr32(id_, off, val);
        }
    }

  private:
    MmioBlock id_ = MmioBlock::Controller;
    MmioModel *model_ = nullptr;
};

void udelay(uint32_t us) noexcept;
void klog(const char *fmt, ...) noexcept __attribute__((format(printf, 1, 2)));

} // namespace malum

void kpi_IOSleep(unsigned int milliseconds) noexcept;
