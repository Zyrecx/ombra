#include "ombra/frame_scaler.h"

#include "ombra/gpu_linux.h"

namespace ombra {

namespace {

// The area filter of shaders/scale.hlsl, which explains it.
constexpr const char* kScale = R"(#version 330 core
uniform sampler2D src;
uniform vec2 src_size;  // in texels
uniform vec2 ratio;     // source texels per output pixel
out vec4 colour;
void main() {
    vec2  lo    = (gl_FragCoord.xy - 0.5) * ratio;
    vec2  hi    = min((gl_FragCoord.xy + 0.5) * ratio, src_size);
    ivec2 first = ivec2(floor(lo));
    ivec2 last  = ivec2(ceil(hi)) - 1;
    vec4  total = vec4(0.0);
    for (int y = first.y; y <= last.y; ++y) {
        float h = min(hi.y, float(y) + 1.0) - max(lo.y, float(y));
        for (int x = first.x; x <= last.x; ++x) {
            float w = min(hi.x, float(x) + 1.0) - max(lo.x, float(x));
            total += texelFetch(src, ivec2(x, y), 0) * (w * h);
        }
    }
    colour = total / ((hi.x - lo.x) * (hi.y - lo.y));
}
)";

}  // namespace

struct FrameScaler::Gpu {
    GpuPass                                  pass;
    std::vector<std::shared_ptr<GpuTexture>> sources;
    std::shared_ptr<GpuTexture>              output;
};

FrameScaler::FrameScaler()  = default;
FrameScaler::~FrameScaler() = default;

GpuTexture* FrameScaler::Output() const { return gpu_ ? gpu_->output.get() : nullptr; }

bool FrameScaler::Open(GpuDevice* device, const std::vector<GpuTexture*>& sources, uint32_t src_w, uint32_t src_h,
                       uint32_t dst_w, uint32_t dst_h, std::string& error) {
    gpu_   = std::make_unique<Gpu>();
    Gpu& g = *gpu_;
    if (g.pass.Open(*device, "scale", kScale, error)) g.output = GpuTexture::Create(*device, GL_RGBA8, dst_w, dst_h, error);
    if (!g.output) {
        error = "FrameScaler: " + error;
        return false;
    }
    g.pass.Set("src_size", static_cast<float>(src_w), static_cast<float>(src_h));
    g.pass.Set("ratio", static_cast<float>(src_w) / static_cast<float>(dst_w),
               static_cast<float>(src_h) / static_cast<float>(dst_h));
    for (GpuTexture* const source : sources) {
        if (!source) {
            error = "FrameScaler: a slot has no picture";
            return false;
        }
        g.sources.push_back(source->shared_from_this());
    }
    dst_w_ = dst_w;
    dst_h_ = dst_h;
    return true;
}

void FrameScaler::Scale(uint32_t slot) { gpu_->pass.Draw(*gpu_->sources[slot], *gpu_->output); }

}  // namespace ombra
