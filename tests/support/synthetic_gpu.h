// SyntheticCapture's GPU half: the device it draws on and its slot textures. synthetic_gpu_win.cpp and
// synthetic_gpu_linux.cpp each do it. One thread at a time (the source's mutex).
#pragma once

#include "ombra/capture_source.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace ombra::test {

class SyntheticGpu {
public:
    SyntheticGpu();
    ~SyntheticGpu();

    bool        Open(const AdapterId& adapter, std::string& error);
    GpuDevice*  Device() const;
    bool        Lost() const;
    GpuTexture* Slot(uint32_t slot) const;  // null when it couldn't be made

    void MakeSlot(uint32_t slot, uint32_t w, uint32_t h, const float rgba[4]);
    void DropSlots();
    void Fill(uint32_t slot, const float rgba[4]);
    // As ICaptureSource::ReadSlotRegionBGRA: nothing in `bgra` when it fails.
    void Read(uint32_t slot, uint32_t x, uint32_t y, uint32_t w, uint32_t h, std::vector<uint8_t>& bgra,
              uint32_t& row_pitch);
    void ReleaseStaging();

private:
    struct Gpu;
    std::unique_ptr<Gpu> gpu_;
};

}  // namespace ombra::test
