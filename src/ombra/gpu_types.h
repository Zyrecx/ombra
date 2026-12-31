// What the capture source, the scaler and the encoder pass to each other, by names both systems share. On
// Windows they are the D3D11 types themselves, so code that belongs to Windows uses either name.
#pragma once

#ifdef _WIN32
#include <windows.h>
#include <d3d11.h>
#else
#include <cstdint>
#endif

namespace ombra {

#ifdef _WIN32
using GpuDevice  = ID3D11Device;
using GpuTexture = ID3D11Texture2D;
using AdapterId  = LUID;  // changes on reboot: never saved
#else
// Defined by the capture source that makes them; everything between only passes pointers on.
struct GpuDevice;
struct GpuTexture;
struct AdapterId {
    uint64_t value = 0;
};
#endif

// Which encoder a pipeline uses. X264 is the CPU encoder (x264_encoder.h): its "adapter" is only where
// capture runs.
enum class EncoderBackend { Nvenc, Amf, X264, Qsv };

}  // namespace ombra
