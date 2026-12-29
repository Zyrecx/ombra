// The media source the clip preview plays: a clip's video as Media Foundation reads it, and one PCM
// track mixed here from all the clip's audio tracks, each at its own level. The media engine has one
// volume for everything, and its audio effects reach a single stream. Mixing ahead of it keeps its
// clock, its pitch at other speeds and its seeking, and a level changes without a new topology.
#pragma once

#include <windows.h>
#include <mfidl.h>
#include <mfmediaengine.h>
#include <wrl/client.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <memory>

namespace ombra_ui {

// One gain per audio track in file order, 1 as recorded. Written by the UI thread while Media
// Foundation's threads read it; it holds across clips until written again.
struct TrackGains {
    static constexpr size_t kMax = 32;
    std::array<std::atomic<float>, kMax> gain;
    TrackGains() { Reset(); }
    void Reset() {
        for (auto& g : gain) g = 1.0f;
    }
};

// Goes in the engine's MF_MEDIA_ENGINE_EXTENSION attribute: every file it opens then comes through
// here. A clip without audio, or one whose audio can't be read, plays as the engine would play it.
Microsoft::WRL::ComPtr<IMFMediaEngineExtension> MakeMixExtension(std::shared_ptr<TrackGains> gains);

}  // namespace ombra_ui
