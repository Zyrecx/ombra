#include "ombra/nv12_readback.h"

#include "ombra/gpu_linux.h"

#include <vector>

namespace ombra {

namespace {

// shaders/nv12.hlsl, which explains it.
constexpr const char* kLuma = R"(#version 330 core
uniform sampler2D src;
out float luma;
void main() {
    vec3 rgb = texelFetch(src, ivec2(gl_FragCoord.xy), 0).rgb;
    luma = (16.0 + 219.0 * dot(rgb, vec3(0.2126, 0.7152, 0.0722))) / 255.0;
}
)";

constexpr const char* kChroma = R"(#version 330 core
uniform sampler2D src;
out vec2 chroma;
void main() {
    ivec2 p   = ivec2(gl_FragCoord.xy) * 2;
    vec3  rgb = 0.25 * (texelFetch(src, p, 0).rgb + texelFetch(src, p + ivec2(1, 0), 0).rgb +
                        texelFetch(src, p + ivec2(0, 1), 0).rgb + texelFetch(src, p + ivec2(1, 1), 0).rgb);
    float y   = dot(rgb, vec3(0.2126, 0.7152, 0.0722));
    chroma = (128.0 + 224.0 * vec2((rgb.b - y) / 1.8556, (rgb.r - y) / 1.5748)) / 255.0;
}
)";

}  // namespace

struct Nv12Readback::Gpu {
    std::shared_ptr<GpuDevice>               device;
    GpuPass                                  luma_pass, chroma_pass;
    std::shared_ptr<GpuTexture>              luma, chroma;
    std::vector<uint8_t>                     luma_bytes, chroma_bytes;
    std::vector<std::shared_ptr<GpuTexture>> slots;
};

Nv12Readback::Nv12Readback() : gpu_(std::make_unique<Gpu>()) {}
Nv12Readback::~Nv12Readback() = default;

bool Nv12Readback::Open(GpuDevice* device, uint32_t width, uint32_t height, std::string& error) {
    Gpu& g   = *gpu_;
    g.device = device->shared_from_this();
    if (!g.luma_pass.Open(*device, "luma", kLuma, error) || !g.chroma_pass.Open(*device, "chroma", kChroma, error))
        return false;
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
        g.luma_pass.Draw(*g.slots[slot], *g.luma);
        g.chroma_pass.Draw(*g.slots[slot], *g.chroma);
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
