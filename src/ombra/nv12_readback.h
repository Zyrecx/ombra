// What the CPU encoder reads (x264_encoder.cpp): a picture on the GPU, converted there to BT.709 limited
// NV12 and brought into memory as two planes (~3 MB at 1080p instead of 8 MB of BGRA).
// nv12_readback_win.cpp and nv12_readback_linux.cpp each do it.
#pragma once

#include "ombra/gpu_types.h"

#include <cstdint>
#include <memory>
#include <string>

namespace ombra {

class Nv12Readback {
public:
    Nv12Readback();
    ~Nv12Readback();
    Nv12Readback(const Nv12Readback&) = delete;
    Nv12Readback& operator=(const Nv12Readback&) = delete;

    // Both sizes even. False with `error` naming the failed call and its code.
    bool Open(GpuDevice* device, uint32_t width, uint32_t height, std::string& error);
    // One picture to read, kept until ClearSlots(); its index is the order added.
    bool     AddSlot(GpuTexture* texture, std::string& error);
    uint32_t Slots() const;
    void     ClearSlots();

    struct Planes {
        uint8_t* luma         = nullptr;
        int      luma_pitch   = 0;
        uint8_t* chroma       = nullptr;  // Cb and Cr in turn, half the size
        int      chroma_pitch = 0;
    };
    // Converts `slot` and waits for it. The device is free for others once this returns. The planes stay
    // readable until Unmap(), owed after every Map that returned true.
    bool Map(uint32_t slot, Planes& planes, std::string& error);
    void Unmap();

private:
    struct Gpu;
    std::unique_ptr<Gpu> gpu_;
};

}  // namespace ombra
