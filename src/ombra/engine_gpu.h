// The GPU half of the engine's start: engine_gpu_win.cpp and engine_gpu_linux.cpp.
#pragma once

#include "ombra/config.h"
#include "ombra/gpu_summary.h"

#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace ombra {

// A mode that checks an encoder in a process of its own (amf_probe.h, qsv_probe.h, encoder_health.h). Runs beside a
// starting engine, so it comes before the log and the instance lock. Its exit code; nullopt: argv
// names none of them.
std::optional<int> RunEncoderProbeMode(int argc, wchar_t** argv);

// `gputest` and `capturebench`, which need the config. `monitor_device`: the first recorded one.
std::optional<int> RunGpuToolMode(int argc, wchar_t** argv, const Config& cfg, const std::string& monitor_device);

// An encoder whose probe failed in a way worth a report (crash_upload::ReportError).
struct EncoderProbeProblem {
    std::string                                      code;
    std::string                                      encoder;  // "Quick Sync"
    std::string                                      detail;
    std::vector<std::pair<std::string, std::string>> context;
};
struct EngineGpuStart {
    StartupGpuSummary                summary;
    std::vector<EncoderProbeProblem> problems;
};
// Finds out which GPUs can record, and logs them: before any capture or encoder opens. `use_kept`: an
// encoder that passed at an earlier start needs no new probe (probe_cache.h).
EngineGpuStart StartEngineGpus(const Config& cfg, const std::string& monitor_device, bool use_kept);

}  // namespace ombra
