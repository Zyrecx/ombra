// What the capture source, the scaler and the encoder pass to each other, by names both systems share. On
// Windows they are the D3D11 types themselves, so code that belongs to Windows uses either name.
#pragma once

#ifdef _WIN32
#include <windows.h>
#include <d3d11.h>
#endif

#include <cstdint>
#include <string>
#include <vector>

namespace ombra {

#ifdef _WIN32
using GpuDevice  = ID3D11Device;
using GpuTexture = ID3D11Texture2D;
using AdapterId  = LUID;  // changes on reboot: never saved
#else
// gpu_linux.h.
struct GpuDevice;
struct GpuTexture;
struct AdapterId {
    uint64_t value = 0;  // the device number of its render node; 0: no GPU (GpuDevice::Open draws on the CPU)
};
#endif

// Which encoder a pipeline uses. X264 is the CPU encoder (x264_encoder.h): its "adapter" is only where
// capture runs.
enum class EncoderBackend { Nvenc, Amf, X264, Qsv, Vaapi };  // Amf, Qsv: Windows; Vaapi: Linux, AMD and Intel

// A GPU in the system.
struct AdapterFacts {
    AdapterId                 luid{};
    std::wstring              description;
    uint32_t                  vendor_id    = 0;
    double                    dedicated_mb = 0;
    bool                      software     = false;
    std::wstring              driver_version;  // user-mode driver, "32.0.15.6614"; empty if unknown
    std::vector<std::wstring> output_devices;  // e.g. L"\\\\.\\DISPLAY1", this adapter's outputs
    bool                      owns_target_monitor = false;
    bool                      asleep              = false;  // powered down; Linux only, Windows doesn't say
};

}  // namespace ombra
