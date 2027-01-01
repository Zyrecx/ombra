// What PipelineSupervisor asks of the system: the defaults behind its seams (supervisor.h, the Set*
// functions tests stand in with) and the few calls that have none. Only supervisor.cpp and its system
// half include this.
#pragma once

#include "ombra/capture_source.h"
#include "ombra/encode_target.h"
#include "ombra/encoder.h"
#include "ombra/encoder_health.h"
#include "ombra/gpu_types.h"
#include "ombra/wake_event.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace ombra::supervisor_system {

// Runs one pipeline build. What the system's capture calls throw is logged, prefixed with `context`, and
// counts as a failed build; anything else thrown is a bug and goes on to the crash handler.
bool GuardBuild(const char* context, const std::function<bool()>& build);

std::unique_ptr<ICaptureSource> MakeCapture();
std::unique_ptr<IVideoEncoder>  MakeEncoder(EncoderBackend backend);

// The adapter `preference` (encode.adapter) means for recording `target` now: auto follows the display
// being recorded, a window's wherever that window is. `exclude` and `game_gpu` may be null.
std::optional<EncodeAdapter> ResolveAdapter(const std::string& preference, const CaptureTarget& target,
                                            const AdapterId* exclude, const AdapterId* game_gpu);
std::vector<AdapterFacts> ListAdapters();
// The AMD driver was replaced since this process loaded its runtime.
bool                RuntimeReplaced();
EncoderHealthResult CheckHealth(const EncoderHealthRequest& req, WakeEvent* stop);

bool DisplayShows(const std::string& monitor_device);
int  DisplayPaths();  // displays the system drives, whether or not capture can find them
bool WindowExists(uint64_t id);

}  // namespace ombra::supervisor_system
