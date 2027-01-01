// GPU topology probe + encoder capability enumeration.
//
// Everything here is diagnostic: it must never die() or exit() the process, because the point of
// this module is to report what a machine has,
// including "no NVIDIA adapter" or "NVENC session failed to open" as data, not as a fatal error.
// Every probe function returns a status/result struct instead.
//
// Three call sites share this implementation: `ombra.exe gputest` (RunGpuTest), the
// engine's own startup log block (LogGpuTopologyStartup, called once per run and again on
// foreground change once game-mode arming exists), and eventually ombra-ui.
#pragma once

#include "ombra/amf_probe.h"
#include "ombra/gpu_summary.h"
#include "ombra/gpu_types.h"
#include "ombra/qsv_probe.h"

#include <windows.h>
#include <dxgi1_2.h>

#include <cstdint>
#include <cstdio>
#include <functional>
#include <string>
#include <vector>

namespace ombra {

// Enumerates every DXGI adapter (including software/WARP, reported but not useful) and, for each,
// every output it owns. `target_monitor` (typically the monitor Capture would attach to) is
// compared against each output's HMONITOR so callers get "who owns the display" for free — this is
// the thing to verify first before any classification is built
// on top of it. Never fails outward: an adapter or output that can't be queried is skipped and
// logged, not fatal. `driver_versions` also asks each adapter for its user-mode driver version (for
// the startup log); the encode adapter's periodic recheck leaves it off and only reads DXGI's lists.
std::vector<AdapterFacts> EnumerateAdapters(HMONITOR target_monitor, bool driver_versions = false);

// Opens a throwaway D3D11 device + NVENC session on `adapter`, queries
// nvEncGetEncodeGUIDs/nvEncGetEncodeCaps for H.264/HEVC/AV1, and tears the session down before
// returning — callers (esp. LogGpuTopologyStartup, which runs before the engine's real
// Encoder::Open()) must not leave a session open, or the real session can fail on a session-count
// limit. Never dies: a non-NVIDIA adapter, missing driver, or failed session open is reported in
// `fail_reason`, not exit()'d.
struct NvencProbe {
    bool        session_ok = false;
    bool        h264 = false, hevc = false, av1 = false;  // what this build records there
    bool        av1_needs_newer_driver = false;  // the GPU has AV1, the driver's NVENC API doesn't (nvenc.h)
    std::string driver_version;   // "13.0" style, from NvEncodeAPIGetMaxSupportedVersion
    bool        driver_too_old = false;  // below every NVENC API this build carries: no session tried
    std::string fail_reason;
};
NvencProbe ProbeNvenc(IDXGIAdapter1* adapter);

// Media Foundation MFTEnumEx(MFT_ENUM_FLAG_HARDWARE) over the video
// encoder category. This is a generic MF probe, not backend-specific — it reliably finds Intel
// QSV's MFT encoders. It is NOT used as a substitute for AMF: AMD's MF transform registration is
// partial and does not reliably surface AV1, so a low codec count here would be ambiguous between
// "AMD not probed" and "AMD probed and lacking". Self-contained CoInitializeEx/MFStartup, safe to
// call standalone (matches the audio.cpp / main.cpp RunAacTest precedent).
struct MftCaps {
    std::vector<std::wstring> h264_encoders;
    std::vector<std::wstring> hevc_encoders;
};
MftCaps ProbeMftHardwareEncoders();

// Per-process adapter via PDH `GPU Engine` counters. Two-collect (PDH's utilization
// counters are meaningless on a single sample — see PDH_INVALID_DATA behavior), ~1s apart, so this
// is a one-shot diagnostic call, never a per-frame one.
struct ProcessAdapterResult {
    bool    found = false;
    LUID    luid{};
    double  util_percent = 0;
    std::wstring process_image;   // best-effort, from the PDH instance name where available
};
ProcessAdapterResult QueryProcessAdapter(DWORD pid);

// The adapter LUID in a `GPU Engine` instance name
// (`pid_<pid>_luid_0x<hi>_0x<lo>_phys_<n>_eng_<n>_engtype_<type>`); false when it has none.
bool ParseEngineInstanceLuid(const std::wstring& instance, LUID* luid);

// Read-only lookup of HKCU\...\UserGpuPreferences for one exe's full path.
// 0 = let Windows decide, 1 = power saving (iGPU), 2 = high performance (dGPU). Returns false if
// no preference is set for that path — Ombra never writes this key.
bool ReadUserGpuPreference(const std::wstring& exe_path, int& pref_out);

// Full `ombra.exe gputest [--pid <n>]` implementation: runs every probe above, prints a
// report to `out` and mirrors it to Log::Info, and returns a process exit code
// (always 0 — a topology this module can't fully resolve, e.g. no NVIDIA adapter, is data to
// report, not a tool failure).
int RunGpuTest(FILE* out, DWORD pid, const QsvProbeResult& quick_sync);

// Cut-down version of the same probes for the engine's own startup diagnostic block:
// adapter list, display owner, and NVENC capability enumeration, logged once via
// Log::Info. No `--pid` target (the engine doesn't know which game it's recording yet at startup).
// Returns the classification so a caller (main.cpp's get_status handler) can cache and report it
// without a second probe.
// `encode_preference` is encode.adapter and `monitor` the first recorded one (null: the primary),
// so the startup topology line describes the GPU that will actually record it.
// `probed`: what the encoder probes found (encode_target.h ProbeEncoders).
struct EncoderProbeCaps;
StartupGpuSummary LogGpuTopologyStartup(const std::string& encode_preference,
                                        const EncoderProbeCaps& probed, HMONITOR monitor = nullptr);

}  // namespace ombra
