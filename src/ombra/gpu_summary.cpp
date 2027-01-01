#include "ombra/gpu_summary.h"

#include "ombra/encode_target.h"

namespace ombra {

bool MixedOutputOwnership(const std::vector<AdapterFacts>& adapters) {
    int owners = 0;
    for (const auto& a : adapters)
        if (!a.output_devices.empty()) ++owners;
    return owners > 1;
}

Topology ClassifyTopology(bool encoder_present, bool display_on_encoder, bool game_found,
                           bool game_on_encoder, bool mixed_output_ownership) {
    if (!encoder_present) return Topology::T5;
    if (mixed_output_ownership) return Topology::T6;
    if (game_found) {
        if (!display_on_encoder && !game_on_encoder) return Topology::T3;
        if (display_on_encoder && !game_on_encoder) return Topology::T4;
    }
    if (display_on_encoder) return Topology::T1;
    return Topology::T2;
}

std::vector<RecordingGpuCaps> RecordingGpuCapsOf(const StartupGpuSummary& summary) {
    std::vector<RecordingGpuCaps> caps;
    for (const auto& g : summary.recording_gpus)
        caps.push_back({g.vendor, g.av1, g.av1_align_w, g.av1_align_h, g.drives_display, !g.driver_too_old, g.hevc});
    return caps;
}

Topology ClassifyForEncoder(const StartupGpuSummary& summary, const AdapterId& encoder_luid) {
    const bool encoder_present = summary.encoder_available && !SameLuid(encoder_luid, AdapterId{});
    return ClassifyTopology(encoder_present, SameLuid(summary.display_owner_luid, encoder_luid),
                            /*game_found=*/false, /*game_on_encoder=*/false,
                            summary.mixed_output_ownership);
}

const char* TopologyLabel(Topology t) {
    switch (t) {
        case Topology::T1: return "T1";
        case Topology::T2: return "T2";
        case Topology::T3: return "T3";
        case Topology::T4: return "T4";
        case Topology::T5: return "T5";
        case Topology::T6: return "T6";
        default: return "unknown";
    }
}

const char* TopologyDescription(Topology t) {
    switch (t) {
        case Topology::T1: return "optimal — the display is on the recording GPU";
        case Topology::T2: return "hybrid — the display is on another GPU; frames cross adapters";
        case Topology::T3: return "game and display both on a different GPU than the recording one";
        case Topology::T4: return "display on the recording GPU, game on another GPU";
        case Topology::T5: return "no supported hardware encoder (NVIDIA NVENC or AMD AMF) found";
        case Topology::T6: return "mixed — monitors owned by different adapters";
        default: return "unknown";
    }
}

}  // namespace ombra
