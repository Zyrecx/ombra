// The supervisor's system half on Linux: no capture source and no encoder exist here yet. ResolveAdapter
// finds no GPU, so a build stops there and never asks for either.
#include "ombra/supervisor_system.h"

#include "ombra/crash.h"

namespace ombra::supervisor_system {

// Nothing a build calls here throws to say that it failed.
bool GuardBuild(const char*, const std::function<bool()>& build) { return build(); }

std::unique_ptr<ICaptureSource> MakeCapture() { crash::Fatal("no capture source on Linux yet"); }
std::unique_ptr<IVideoEncoder>  MakeEncoder(EncoderBackend) { crash::Fatal("no video encoder on Linux yet"); }

std::optional<EncodeAdapter> ResolveAdapter(const std::string&, const CaptureTarget&, const AdapterId*, const AdapterId*) {
    return std::nullopt;
}
std::vector<AdapterFacts> ListAdapters() { return {}; }
bool                      RuntimeReplaced() { return false; }

// Never a pass: that would open an encoder on a GPU that hung.
EncoderHealthResult CheckHealth(const EncoderHealthRequest&, WakeEvent*) {
    return {.verdict = HealthVerdict::kOpenFailed, .detail = "no test encode on Linux yet"};
}

bool DisplayShows(const std::string&) { return false; }
int  DisplayPaths() { return 0; }
bool WindowExists(uint64_t) { return false; }

}  // namespace ombra::supervisor_system
