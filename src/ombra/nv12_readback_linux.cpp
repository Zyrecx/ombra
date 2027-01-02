#include "ombra/nv12_readback.h"

#include "ombra/gpu_linux.h"
#include "ombra/nv12_draw_linux.h"

#include <vector>

namespace ombra {

struct Nv12Readback::Gpu {
    std::shared_ptr<GpuDevice>               device;
    Nv12Draw                                 draw;
    std::shared_ptr<GpuTexture>              luma, chroma;
    std::vector<uint8_t>                     luma_bytes, chroma_bytes;
    std::vector<std::shared_ptr<GpuTexture>> slots;
};

Nv12Readback::Nv12Readback() : gpu_(std::make_unique<Gpu>()) {}
Nv12Readback::~Nv12Readback() = default;

bool Nv12Readback::Open(GpuDevice* device, uint32_t width, uint32_t height, std::string& error) {
    Gpu& g   = *gpu_;
    g.device = device->shared_from_this();
    if (!g.draw.Open(*device, error)) return false;
    g.luma = GpuTexture::Create(*device, GL_R8, width, height, error);
    if (!g.luma) return false;
    g.chroma = GpuTexture::Create(*device, GL_RG8, width / 2, height / 2, error);
    if (!g.chroma) return false;
    g.luma_bytes.resize(static_cast<size_t>(width) * height);
    g.chroma_bytes.resize(static_cast<size_t>(width) * (height / 2));
    return true;
}

bool Nv12Readback::AddSlot(GpuTexture* texture, std::string& error) {
    if (!texture) {
        error = "the slot has no picture";
        return false;
    }
    if (texture->width < gpu_->luma->width || texture->height < gpu_->luma->height) {
        error = "the picture is smaller than the recording";
        return false;
    }
    gpu_->slots.push_back(texture->shared_from_this());
    return true;
}

uint32_t Nv12Readback::Slots() const { return static_cast<uint32_t>(gpu_->slots.size()); }
void     Nv12Readback::ClearSlots() { gpu_->slots.clear(); }

bool Nv12Readback::Map(uint32_t slot, Planes& planes, std::string& error) {
    Gpu& g = *gpu_;
    {
        const GpuUse use(*g.device);
        g.draw.Draw(*g.slots[slot], *g.luma, *g.chroma);
        if (!g.luma->ReadPixels(0, 0, g.luma->width, g.luma->height, g.luma_bytes.data(), error) ||
            !g.chroma->ReadPixels(0, 0, g.chroma->width, g.chroma->height, g.chroma_bytes.data(), error))
            return false;
    }
    if (g.device->Lost()) {  // drawing and reading on a reset GPU can succeed without doing anything
        error = "the GPU was reset";
        return false;
    }
    const int pitch = static_cast<int>(g.luma->width);
    planes          = {g.luma_bytes.data(), pitch, g.chroma_bytes.data(), pitch};
    return true;
}

void Nv12Readback::Unmap() {}  // copies already

}  // namespace ombra
