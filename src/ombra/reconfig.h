#pragma once

#include "ombra/config.h"
#include "ombra/encoder.h"
#include "ombra/controller.h"
#include "ombra/audio_tracks.h"
#include "ombra/json.h"
#include "ombra/marker.h"
#include "ombra/ring.h"
#include "ombra/save_context.h"
#include "ombra/supervisor.h"
#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace ombra {

class TrayIcon;

// The encode.* keys an encoder opens with. Startup and both reconfigure tiers go through this.
EncoderOptions EncoderOptionsFor(const Config& cfg);

// Whether the engine starts when the user signs in (engine.autostart). False when that couldn't be set.
bool SetAutostart(bool enable);

// The file path a file-backed ring maps, derived from buffer.file_path (or a
// default when that's empty — %LOCALAPPDATA%\Ombra\ring.dat, matching where autotune_result.json
// already lives) with `suffix` (a MonitorSpec::suffix, e.g. " - DISPLAY2") inserted before the
// extension so N>1 file-backed pipelines don't memory-map the same file. `suffix` is "" for the
// sole/first pipeline, byte-identical to the base path.
std::wstring ResolveRingFilePath(const Config& cfg, const std::string& suffix);

struct LiveApplyResult {
    bool ok = true;
    ApplyTier tier = ApplyTier::Free;
    bool buffer_dropped = false;
    std::vector<std::string> accepted;
    std::vector<ConfigIssue> rejected;
    std::string note;
    std::string error;
    // Set when a Realloc-tier apply re-Inited the rings: what they were sized to, so get_status's
    // memory report follows a live change instead of describing the startup allocation.
    std::optional<RingSizing> realloc_sizing;
    bool realloc_file_backed = false;
};

template <class Read>
auto ReadLiveConfig(const Config& cfg, Read&& read) {
    std::lock_guard<std::mutex> lock(LiveConfigMutex());
    return read(cfg);
}

// One monitor's share of a live change; `suffix` is its MonitorSpec::suffix.
struct LivePipeline {
    PipelineSupervisor& supervisor;
    SaveContext&        save_ctx;
    Ring&               ring;
    std::string         suffix;
};

// Applies a patch to every pipeline, or to none if one of them refuses it. Non-empty, `pipelines[0]`
// is what the preview and the tray read.
LiveApplyResult ApplyLiveConfig(Config& live_cfg, const JsonValue& patch_json,
                                const std::vector<LivePipeline>& pipelines,
                                BufferController& controller,
                                TrayIcon* tray = nullptr,
                                const std::vector<RecordingGpuCaps>& gpus = {});

// The same with one pipeline, the tests' usual case.
LiveApplyResult ApplyLiveConfig(Config& live_cfg, const JsonValue& patch_json,
                                PipelineSupervisor& supervisor,
                                BufferController& controller,
                                SaveContext& save_ctx,
                                Ring& ring,
                                TrayIcon* tray = nullptr,
                                const std::vector<RecordingGpuCaps>& gpus = {});

}  // namespace ombra
