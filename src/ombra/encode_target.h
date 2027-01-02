// Which GPU records: the adapter whose hardware encoder a pipeline uses. Capture's D3D11 device lives
// on the same adapter (WGC copies into textures the encoder reads directly), so this one choice
// places both.
//
// `encode.adapter` is persisted as a vendor ("auto" | "nvidia" | "amd" | "intel" | "cpu"), never a LUID: LUIDs change
// on reboot. It is re-resolved on every pipeline build, so an adapter that vanished (MUX switch,
// driver reset) falls back to auto on the next rebuild instead of refusing to start.
//
// What names a GPU is shared. Finding, probing and picking one is below for Windows, gpus_linux.h for Linux.
#pragma once

#include "ombra/gpu_types.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#ifdef _WIN32
#include "ombra/amf_probe.h"
#include "ombra/gputopo.h"
#include "ombra/qsv_probe.h"

#include <windows.h>
#include <d3d11.h>

#include <winrt/base.h>

#include <chrono>
#include <functional>
#include <string_view>
#endif

namespace ombra {

// PCI vendor ids.
inline constexpr uint32_t kVendorNvidia = 0x10DE;
inline constexpr uint32_t kVendorAmd    = 0x1002;
inline constexpr uint32_t kVendorIntel  = 0x8086;

const char*    BackendName(EncoderBackend b);  // "NVENC" / "AMF" / "x264" / "Quick Sync" / "VAAPI"
EncoderBackend BackendForVendor(uint32_t vendor_id);  // the hardware encoder of an NVIDIA, AMD or Intel GPU
inline bool HasHardwareEncoder(const AdapterFacts& a) {
    return !a.software && (a.vendor_id == kVendorNvidia || a.vendor_id == kVendorAmd || a.vendor_id == kVendorIntel);
}

struct EncodeAdapter {
    EncoderBackend backend = EncoderBackend::Nvenc;
    AdapterId      luid{};
    std::wstring   description;
    // Sizes its AV1 encoder codes exactly (PlanEncode). 1x1 for NVENC, the probe's caps for AMF.
    uint32_t       av1_align_w = 1, av1_align_h = 1;
};

inline bool SameLuid(const AdapterId& a, const AdapterId& b) {
#ifdef _WIN32
    return a.HighPart == b.HighPart && a.LowPart == b.LowPart;
#else
    return a.value == b.value;
#endif
}

// The CPU target alone: it captures on the adapter that owns the captured monitor (AdapterFacts::
// owns_target_monitor: no cross-adapter copy), else one that drives any display, else any hardware
// adapter (a sleeping one last), else a software one.
std::optional<EncodeAdapter> PickCpuEncodeAdapter(const std::vector<AdapterFacts>& adapters);

#ifdef _WIN32

// How the probe children write one (amf_probe.h, qsv_probe.h).
inline uint64_t LuidToU64(const LUID& l) {
    return (static_cast<uint64_t>(static_cast<uint32_t>(l.HighPart)) << 32) | l.LowPart;
}
inline LUID U64ToLuid(uint64_t v) {
    return LUID{static_cast<DWORD>(v & 0xFFFFFFFFu), static_cast<LONG>(v >> 32)};
}

// What the out-of-process probes found, per adapter. A vendor whose probe didn't run or failed has
// no entry for its adapters, and they don't hardware-encode.
struct EncoderProbeCaps {
    EncoderProbeCaps() = default;
    EncoderProbeCaps(std::vector<AmfAdapterCaps> amf_caps, std::vector<QsvAdapterCaps> qsv_caps = {})
        : amf(std::move(amf_caps)), qsv(std::move(qsv_caps)) {}

    std::vector<AmfAdapterCaps> amf;  // amf_probe.h
    std::vector<QsvAdapterCaps> qsv;  // qsv_probe.h
};

// Pure: picks from an enumerated adapter list. `probed.amf` is the out-of-process probe's per-adapter
// caps (amf_probe.h): an AMD adapter alone is not enough (AMF init can hang or crash on a bad
// driver), and on a Ryzen iGPU + Radeon dGPU machine each has its own answer. Only an adapter the
// probe found H.264-capable encodes through AMF; of several, the AV1-capable one, then the one with
// the most dedicated memory (the discrete GPU). "auto" takes NVIDIA when `game_gpu` (nullable: the
// adapter the recorded game renders on) is an NVIDIA adapter in the list, as that GPU is awake
// anyway; else the adapter that owns the captured monitor (AdapterFacts::owns_target_monitor) when
// it encodes (NVIDIA, or AMD or Intel with its probe passed), else NVIDIA, then AMD, then Intel, then
// the CPU. Intel follows the AMD rules with `probed.qsv`: H.264 must have passed. An
// explicit vendor that isn't available falls back to auto and says so in `note`. nullopt only when
// there is no adapter at all to capture on (not even WARP).
std::optional<EncodeAdapter> PickEncodeAdapter(const std::vector<AdapterFacts>& adapters,
                                               std::string_view preference,
                                               const EncoderProbeCaps& probed,
                                               std::string* note = nullptr, const LUID* game_gpu = nullptr);

// Process-wide result of the AMF probe, set at startup before any pipeline is built. Default
// empty: no AMF until something has checked it's safe.
void SetAmfAdapterCaps(const std::vector<AmfAdapterCaps>& caps);
bool AmfUsable();  // some adapter's AMF H.264 encoder passed the probe
// Both process-wide results, for PickEncodeAdapter.
EncoderProbeCaps EncoderProbeCapsSnapshot();

// The same for the Quick Sync probe (qsv_probe.h). QsvEncoder::Open reads its GPU's entry: which
// codecs passed, and how fast each is. nullopt for a GPU no probe has answered for.
void SetQsvAdapterCaps(const std::vector<QsvAdapterCaps>& caps);
std::optional<QsvAdapterCaps> QsvAdapterCapsFor(const LUID& luid);

// Runs the AMF and Quick Sync probes (each a child process, skipped cheaply without that vendor's
// GPU) and stores what they found (SetAmfAdapterCaps, SetQsvAdapterCaps): what every entry point
// does before it resolves an adapter. `use_kept`: a pass kept from an earlier start may stand in
// (probe_cache.h); false where only a fresh answer will do (gputest, after a crash).
struct EncoderProbeResults {
    AmfProbeResult amf;
    QsvProbeResult qsv;
};
EncoderProbeResults ProbeEncoders(bool use_kept);

// Whether a probe's answer for an adapter lets it record: H.264 passed.
inline bool ProbePassed(const AmfAdapterCaps& c) { return c.h264; }
inline bool ProbePassed(const QsvAdapterCaps& c) { return c.h264.Usable(); }

// Probes an adapter of one vendor that shows up after startup. A driver that restarts (a reset
// Windows couldn't recover in place, an update) brings its GPU back under a new LUID, which the
// startup probe's caps don't cover. `Result` is AmfProbeResult or QsvProbeResult.
template <class Result>
class AdapterReprobe {
public:
    using Caps  = typename decltype(Result::adapters)::value_type;
    using Clock = std::chrono::steady_clock;
    static constexpr int  kTries      = 3;  // a driver still installing may fail the first
    static constexpr auto kRetryAfter = std::chrono::seconds(60);

    // `probed`: the adapters the startup probe already answered for, pass or fail.
    AdapterReprobe(UINT vendor, const std::vector<AdapterFacts>& probed, std::function<Result()> probe)
        : vendor_(vendor), probe_(std::move(probe)) {
        for (const auto& a : probed)
            if (a.vendor_id == vendor_ && !a.software) seen_.push_back({a.luid, 0, {}});
    }

    // Runs the probe when `adapters` holds one of this vendor's with no answer yet. Returns what it
    // found for those adapters only.
    std::vector<Caps> Check(const std::vector<AdapterFacts>& adapters, Clock::time_point now) {
        auto is_due = [](const std::vector<LUID>& due, const LUID& l) {
            for (const LUID& d : due)
                if (SameLuid(d, l)) return true;
            return false;
        };
        std::vector<LUID> due;
        for (const auto& a : adapters) {
            if (a.vendor_id != vendor_ || a.software) continue;
            Seen* s = nullptr;
            for (Seen& e : seen_)
                if (SameLuid(e.luid, a.luid)) s = &e;
            if (!s) s = &seen_.emplace_back(Seen{a.luid});
            if (s->tries_left > 0 && now >= s->next) due.push_back(a.luid);
        }
        if (due.empty()) return {};
        std::vector<Caps> found = probe_().adapters;
        // The child probes every adapter of its vendor; the ones already answered for keep their first answer.
        std::erase_if(found, [&](const Caps& c) { return !is_due(due, c.luid); });
        for (Seen& s : seen_) {
            if (!is_due(due, s.luid)) continue;
            bool passed = false;
            for (const Caps& c : found)
                if (SameLuid(c.luid, s.luid)) passed = ProbePassed(c);
            s.tries_left = passed ? 0 : s.tries_left - 1;
            s.next       = now + kRetryAfter;
        }
        return found;
    }

private:
    struct Seen {
        LUID              luid{};
        int               tries_left = kTries;
        Clock::time_point next{};
    };
    UINT                    vendor_;
    std::vector<Seen>       seen_;
    std::function<Result()> probe_;
};
struct AmfReprobe : AdapterReprobe<AmfProbeResult> {
    AmfReprobe(const std::vector<AdapterFacts>& probed, std::function<AmfProbeResult()> probe)
        : AdapterReprobe(kVendorAmd, probed, std::move(probe)) {}
};
struct QsvReprobe : AdapterReprobe<QsvProbeResult> {
    QsvReprobe(const std::vector<AdapterFacts>& probed, std::function<QsvProbeResult()> probe)
        : AdapterReprobe(kVendorIntel, probed, std::move(probe)) {}
};
// The resident engine's, after its startup probes: from here ResolveEncodeAdapter runs both
// reprobes, which can hold its caller for a probe's timeout (a few seconds). Off by default: the
// probes start this executable again (amf_probe.h, qsv_probe.h), which only ombra.exe answers.
void EnableEncoderReprobe();

// An AMD driver replaced while the engine runs leaves the old amfrt64.dll loaded (LoadAmfRuntime
// never unloads it), and a different version of it may refuse every encoder on the new driver. Only
// a new process loads the new one, or tries again after a failed load. `loaded` is this process's runtime version, `probed` the one a
// probe child loaded after the adapter came back; either is empty when unknown.
inline bool AmfRuntimeReplaced(std::string_view loaded, std::string_view probed) {
    return !loaded.empty() && !probed.empty() && loaded != probed;
}
// The same for this process and the last AMF reprobe.
bool AmfRuntimeReplaced();

// Enumerates adapters and picks. Logs a fallback note once per distinct note. `capture_monitor`
// (nullable) is the monitor being recorded; with none, auto has no owner to prefer. `exclude`
// (nullable) leaves one adapter out: the next choice after its encoder wouldn't open. `game_gpu`
// as for PickEncodeAdapter.
std::optional<EncodeAdapter> ResolveEncodeAdapter(std::string_view preference, HMONITOR capture_monitor = nullptr,
                                                  const LUID* exclude = nullptr, const LUID* game_gpu = nullptr);

// For capturebench: resolve or die() with a reason. The
// resident engine never uses this; its pipelines resolve per build and retry.
EncodeAdapter RequireEncodeAdapter(std::string_view preference);

// A hardware D3D11 device with BGRA support (plus `extra_flags`, e.g. VIDEO_SUPPORT for decoding)
// on the adapter with this LUID. Never dies.
bool CreateD3D11DeviceOnAdapter(const LUID& luid, winrt::com_ptr<ID3D11Device>& device,
                                winrt::com_ptr<ID3D11DeviceContext>& context, std::string& error,
                                UINT extra_flags = 0);

#endif  // _WIN32

}  // namespace ombra
