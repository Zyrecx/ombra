// The capture.resolution downscale: a GPU-local pass between a capture stage slot and the encoder's
// input, on the encode device. Owned by a pipeline generation next to its capture source and
// encoder, and only built when the encoded size differs from the captured one; at native the
// encoder reads the capture slots directly.
//
// It is not an encoder setting: NVENC's built-in rescale is gone from OBS's "NVENC (new)", and a
// shader pass serves NVENC and AMF alike. The area filter is in shaders/scale.hlsl.
#pragma once

#include "ombra/gpu_types.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace ombra {

class FrameScaler {
public:
    FrameScaler();
    ~FrameScaler();

    // `sources` are the capture source's stage slots, all src_w x src_h BGRA with
    // D3D11_BIND_SHADER_RESOURCE on Windows; the output is one dst_w x dst_h BGRA texture (one is enough: the
    // encode is synchronous, so it has been read before the next tick draws into it). Rebuilt
    // whenever the slots are (a capture Recreate). False with `error` set on any GPU failure.
    bool Open(GpuDevice* device, const std::vector<GpuTexture*>& sources, uint32_t src_w,
              uint32_t src_h, uint32_t dst_w, uint32_t dst_h, std::string& error);

    // Draws source `slot` into Output(). Runs on the pacer's per-tick path: GPU calls only, no
    // logging, no allocation. Holds the device's multithread lock for the whole state-set-and-draw
    // sequence, since the capture thread uses the same immediate context.
    void Scale(uint32_t slot);

    GpuTexture* Output() const;
    uint32_t    Width() const { return dst_w_; }
    uint32_t    Height() const { return dst_h_; }

private:
    struct Gpu;  // the system's own objects
    std::unique_ptr<Gpu> gpu_;
    uint32_t             dst_w_ = 0;
    uint32_t             dst_h_ = 0;
};

}  // namespace ombra
