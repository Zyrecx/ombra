#include "ombra/engine_gpu.h"

#include "ombra/amf_probe.h"
#include "ombra/capture.h"
#include "ombra/capturebench.h"
#include "ombra/crash_upload.h"
#include "ombra/encode_target.h"
#include "ombra/encoder_health.h"
#include "ombra/gputopo.h"
#include "ombra/qsv_probe.h"

#include <cstdint>
#include <cstdio>
#include <cwchar>
#include <string_view>

namespace ombra {

std::optional<int> RunEncoderProbeMode(int argc, wchar_t** argv) {
    const std::wstring_view mode = argc > 1 ? argv[1] : L"";
    if (mode == L"amfprobe") return RunAmfProbeChild();
    if (mode == L"qsvprobe") return RunQsvProbeChild();
    if (mode == L"encprobe") {
        std::wstring args;
        for (int i = 2; i < argc; ++i) args.append(i > 2 ? L" " : L"").append(argv[i]);
        return RunEncoderHealthChild(args);
    }
    return std::nullopt;
}

std::optional<int> RunGpuToolMode(int argc, wchar_t** argv, const Config& cfg, const std::string& monitor_device) {
    const std::wstring_view mode = argc > 1 ? argv[1] : L"";
    if (mode == L"gputest") {
        uint32_t pid = 0;
        for (int i = 2; i + 1 < argc; ++i)
            if (std::wstring_view(argv[i]) == L"--pid") pid = static_cast<uint32_t>(std::wcstol(argv[i + 1], nullptr, 10));
        return RunGpuTest(stdout, pid, ProbeEncoders(false).qsv);  // a diagnosis: the real probe
    }
    if (mode == L"capturebench") {
        // Before the bench window exists: the probes are child processes.
        ProbeEncoders(!crash_upload::RunMarkerPresent());
        return RunCaptureBench(cfg, monitor_device);
    }
    return std::nullopt;
}

EngineGpuStart StartEngineGpus(const Config& cfg, const std::string& monitor_device, bool use_kept) {
    // AMF and Quick Sync count as encoders only once a child process has shown their init doesn't
    // hang or crash.
    const EncoderProbeResults probes = ProbeEncoders(use_kept);
    EnableEncoderReprobe();
    EngineGpuStart start;
    start.summary = LogGpuTopologyStartup(cfg.encode_adapter, {probes.amf.adapters, probes.qsv.adapters},
                                          MonitorForDevice(monitor_device));
    for (QsvProbeFailure& f : QsvProbeFailures(probes.qsv))
        start.problems.push_back({std::move(f.code), "Quick Sync", std::move(f.detail), std::move(f.context)});
    return start;
}

}  // namespace ombra
