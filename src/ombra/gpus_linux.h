// The GPUs of this computer and the one that records. Read from sysfs, never by opening a GPU: that would wake a
// laptop's sleeping NVIDIA one.
#pragma once

#include "ombra/encode_target.h"

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ombra {

// Where the system keeps what ListGpus reads; tests point it at folders of their own.
struct GpuFiles {
    std::string              drm        = "/sys/class/drm";
    std::string              amd_names  = "/usr/share/libdrm/amdgpu.ids";
    std::vector<std::string> pci_names  = {"/usr/share/hwdata/pci.ids", "/usr/share/misc/pci.ids"};
};

// Every GPU that can draw, by render node. `output_devices` are the connectors in use ("HDMI-A-1"). The one that
// owns the target monitor drives `connector`, or, when no GPU does ("primary", a name from the portal), is the
// one the desktop starts on (boot_vga) if it drives a display, else the first that does.
std::vector<AdapterFacts> ListGpus(const std::string& connector, const GpuFiles& files = {});

// Pure. `preference` is encode.adapter. "auto" follows the order Windows has (PickEncodeAdapter): the NVIDIA GPU
// the game renders on, else the GPU that drives the recorded monitor, else NVIDIA, AMD, Intel, the CPU; but an
// NVIDIA GPU that is asleep is only used when `preference` names it. Whether an encoder opens there is found out
// by opening it; `exclude` (nullable) is one that didn't. nullopt: no GPU at all.
std::optional<EncodeAdapter> PickGpu(const std::vector<AdapterFacts>& gpus, std::string_view preference,
                                     const AdapterId* exclude, const AdapterId* game_gpu);

}  // namespace ombra
