#include "ombra/frame_scaler.h"

namespace ombra {

// TODO: draw the scale pass once there is a capture source whose frames it can read. Until then a
// pipeline that needs a smaller picture doesn't open.
struct FrameScaler::Gpu {};

FrameScaler::FrameScaler()  = default;
FrameScaler::~FrameScaler() = default;

bool FrameScaler::Open(GpuDevice*, const std::vector<GpuTexture*>&, uint32_t, uint32_t, uint32_t, uint32_t, std::string& error) {
    error = "scaling the recording isn't available on Linux yet";
    return false;
}

void FrameScaler::Scale(uint32_t) {}

GpuTexture* FrameScaler::Output() const { return nullptr; }

}  // namespace ombra
