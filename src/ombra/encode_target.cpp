#include "ombra/encode_target.h"

namespace ombra {

const char* BackendName(EncoderBackend b) {
    switch (b) {
        case EncoderBackend::Amf: return "AMF";
        case EncoderBackend::X264: return "x264";
        case EncoderBackend::Qsv: return "Quick Sync";
        case EncoderBackend::Vaapi: return "VAAPI";
        default: return "NVENC";
    }
}

EncoderBackend BackendForVendor(uint32_t vendor_id) {
    if (vendor_id == kVendorNvidia) return EncoderBackend::Nvenc;
#ifdef _WIN32
    return vendor_id == kVendorIntel ? EncoderBackend::Qsv : EncoderBackend::Amf;
#else
    return EncoderBackend::Vaapi;
#endif
}

std::optional<EncodeAdapter> PickCpuEncodeAdapter(const std::vector<AdapterFacts>& adapters) {
    const AdapterFacts* pick = nullptr;
    for (const auto& a : adapters)
        if (!pick && !a.software && a.owns_target_monitor) pick = &a;
    for (const auto& a : adapters)
        if (!pick && !a.software && !a.output_devices.empty()) pick = &a;
    for (const auto& a : adapters)
        if (!pick && !a.software && !a.asleep) pick = &a;
    for (const auto& a : adapters)
        if (!pick && !a.software) pick = &a;
    if (!pick && !adapters.empty()) pick = &adapters.front();
    if (!pick) return std::nullopt;
    return EncodeAdapter{EncoderBackend::X264, pick->luid, pick->description};
}

}  // namespace ombra
