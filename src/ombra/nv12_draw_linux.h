// A picture drawn as NV12 (BT.709, limited range) into two textures: GL_R8 of its size, GL_RG8 of half.
#pragma once

#include "ombra/gpu_linux.h"

#include <string>

namespace ombra {

class Nv12Draw {
public:
    bool Open(GpuDevice& device, std::string& error);
    void Draw(const GpuTexture& picture, const GpuTexture& luma, const GpuTexture& chroma) const;

private:
    GpuPass luma_, chroma_;
};

}  // namespace ombra
