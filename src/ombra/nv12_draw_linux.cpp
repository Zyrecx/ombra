#include "ombra/nv12_draw_linux.h"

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

bool Nv12Draw::Open(GpuDevice& device, std::string& error) {
    return luma_.Open(device, "luma", kLuma, error) && chroma_.Open(device, "chroma", kChroma, error);
}

void Nv12Draw::Draw(const GpuTexture& picture, const GpuTexture& luma, const GpuTexture& chroma) const {
    luma_.Draw(picture, luma);
    chroma_.Draw(picture, chroma);
}

}  // namespace ombra
