#include "support/synthetic_gpu.h"

#include "ombra/gpu_linux.h"

#include <doctest/doctest.h>

namespace ombra::test {

struct SyntheticGpu::Gpu {
    std::shared_ptr<GpuDevice>  device;
    std::shared_ptr<GpuTexture> slots[ICaptureSource::kSlots];
};

SyntheticGpu::SyntheticGpu() : gpu_(std::make_unique<Gpu>()) {}
SyntheticGpu::~SyntheticGpu() = default;

bool SyntheticGpu::Open(const AdapterId& adapter, std::string& error) {
    gpu_->device = GpuDevice::Open(adapter, error);
    return gpu_->device != nullptr;
}

GpuDevice*  SyntheticGpu::Device() const { return gpu_->device.get(); }
bool        SyntheticGpu::Lost() const { return gpu_->device->Lost(); }
GpuTexture* SyntheticGpu::Slot(uint32_t slot) const { return gpu_->slots[slot].get(); }

void SyntheticGpu::MakeSlot(uint32_t slot, uint32_t w, uint32_t h, const float rgba[4]) {
    std::string error;
    gpu_->slots[slot] = GpuTexture::Create(*gpu_->device, GL_RGBA8, w, h, error);
    CHECK_MESSAGE(gpu_->slots[slot], error);
    if (gpu_->slots[slot]) Fill(slot, rgba);
}

void SyntheticGpu::DropSlots() {
    for (auto& slot : gpu_->slots) slot = nullptr;
}

void SyntheticGpu::Fill(uint32_t slot, const float rgba[4]) { gpu_->slots[slot]->Clear(rgba); }

void SyntheticGpu::Read(uint32_t slot, uint32_t x, uint32_t y, uint32_t w, uint32_t h, std::vector<uint8_t>& bgra,
                        uint32_t& row_pitch) {
    bgra.resize(static_cast<size_t>(w) * h * 4);
    std::string error;
    if (gpu_->slots[slot]->ReadPixels(x, y, w, h, bgra.data(), error)) row_pitch = w * 4;
    else bgra.clear();
}

void SyntheticGpu::ReleaseStaging() {}

}  // namespace ombra::test
