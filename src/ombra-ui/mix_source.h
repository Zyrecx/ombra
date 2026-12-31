// The media source the clip preview plays: a clip's video as Media Foundation reads it, and one PCM
// track mixed here from all the clip's audio tracks, each at its own level. The media engine has one
// volume for everything, and its audio effects reach a single stream. Mixing ahead of it keeps its
// clock, its pitch at other speeds and its seeking, and a level changes without a new topology.
#pragma once

#include "ombra-ui/clip_mix.h"

#include <windows.h>
#include <mfidl.h>
#include <mfmediaengine.h>
#include <wrl/client.h>

#include <memory>

namespace ombra_ui {

// Goes in the engine's MF_MEDIA_ENGINE_EXTENSION attribute: every file it opens then comes through
// here. A clip without audio, or one whose audio can't be read, plays as the engine would play it.
Microsoft::WRL::ComPtr<IMFMediaEngineExtension> MakeMixExtension(std::shared_ptr<TrackGains> gains);

}  // namespace ombra_ui
