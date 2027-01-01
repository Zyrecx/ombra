// What the startup GPU probe found, and how the display, the game and the recording GPU relate: plain
// data and the rules over it. Probing is gputopo.h's.
#pragma once

#include "ombra/config.h"
#include "ombra/gpu_types.h"

#include <cstdint>
#include <string>
#include <vector>

namespace ombra {

enum class Topology { T1, T2, T3, T4, T5, T6, Unknown };
// More than one adapter drives a display (Topology::T6).
bool MixedOutputOwnership(const std::vector<AdapterFacts>& adapters);

// Where the display and the game sit relative to the *encode* adapter (the GPU that captures and
// encodes, encode_target.h), whatever its vendor. `display_on_encoder`/`game_on_encoder` are
// meaningless when the matching "found"/"present" flag is false; T5 (no usable encoder) wins over
// every other input.
Topology ClassifyTopology(bool encoder_present, bool display_on_encoder, bool game_found,
                           bool game_on_encoder, bool mixed_output_ownership);

const char* TopologyLabel(Topology t);   // "T2", ...
const char* TopologyDescription(Topology t);   // "hybrid, display on integrated GPU", ...

// The subset of a startup topology probe worth handing back to a caller instead of just logging
// it — get_status wants this so ombra-ui's first-run screen and the engine's
// own log agree, rather than ombra-ui recomputing topology itself (a second machine-state probe
// that disagreed with the engine's own gputest run across sessions on
// a test machine — T1 one run, T2 another). `game_found` is always false here (no game pid known
// at startup), so only T1/T2/T5/T6 are reachable; T3/T4 need a real gputest --pid call.
struct StartupGpuSummary {
    Topology     topology = Topology::Unknown;
    std::wstring display_owner_description;  // empty if unknown
    AdapterId    display_owner_luid{};
    bool         mixed_output_ownership = false;
    // PickEncodeAdapter found something to record with: a hardware encoder, or the CPU on some
    // adapter (false only with no adapter at all).
    bool         encoder_available = false;

    // Every GPU that can record H.264, for the Settings GPU picker. Probed once at startup; the
    // engine reports these, the UI never probes itself.
    struct RecordingGpu {
        const char*  vendor  = "";  // encode.adapter value: "nvidia" | "amd" | "intel" | "cpu"
        const char*  backend = "";  // "NVENC" | "AMF" | "Quick Sync" | "x264"
        std::wstring description;
        bool         hevc = false, av1 = false;
        uint32_t     av1_align_w = 1, av1_align_h = 1;  // EncodeAdapter's, for the UI's Codec card
        bool         drives_display = false;  // owns the first recorded monitor: auto records here
        bool         driver_too_old = false;  // NVENC won't open until the driver is updated
        bool         av1_needs_driver = false;  // records H.264 only until the driver is updated
    };
    std::vector<RecordingGpu> recording_gpus;
};

// Re-classifies against the adapter a pipeline actually encodes on, which can differ from the
// startup guess once encode.adapter changes. No enumeration: cheap enough for get_status.
Topology ClassifyForEncoder(const StartupGpuSummary& summary, const AdapterId& encoder_luid);

// The summary's recording GPUs as config.h's plain caps, for the preset's recorded codec.
std::vector<RecordingGpuCaps> RecordingGpuCapsOf(const StartupGpuSummary& summary);

}  // namespace ombra
