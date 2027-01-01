#include "ombra/encode_target.h"

#include "ombra/amf_encoder.h"
#include "ombra/die.h"
#include "ombra/log.h"

#include <dxgi1_2.h>

#include <cstdio>
#include <mutex>

namespace ombra {

namespace {

std::mutex                  g_amf_caps_mutex;
std::vector<AmfAdapterCaps> g_amf_caps;
std::mutex                  g_qsv_caps_mutex;
std::vector<QsvAdapterCaps> g_qsv_caps;

const AdapterFacts* FindVendor(const std::vector<AdapterFacts>& adapters, UINT vendor) {
    for (const auto& a : adapters)
        if (a.vendor_id == vendor && !a.software) return &a;
    return nullptr;
}

EncodeAdapter MakeTarget(const AdapterFacts& a, EncoderBackend b) {
    return EncodeAdapter{b, a.luid, a.description};
}

const AmfAdapterCaps* CapsFor(const std::vector<AmfAdapterCaps>& amf, const LUID& luid) {
    for (const auto& c : amf)
        if (SameLuid(c.luid, luid)) return &c;
    return nullptr;
}

// The AMD adapter AMF records on, per the probe; nullptr when none passed.
const AdapterFacts* PickAmd(const std::vector<AdapterFacts>& adapters, const std::vector<AmfAdapterCaps>& amf) {
    const AdapterFacts*   best      = nullptr;
    const AmfAdapterCaps* best_caps = nullptr;
    for (const auto& a : adapters) {
        if (a.vendor_id != kVendorAmd || a.software) continue;
        const AmfAdapterCaps* c = CapsFor(amf, a.luid);
        if (!c || !c->h264) continue;
        if (!best || (c->av1 && !best_caps->av1) ||
            (c->av1 == best_caps->av1 && a.dedicated_mb > best->dedicated_mb)) {
            best      = &a;
            best_caps = c;
        }
    }
    return best;
}

const QsvAdapterCaps* QsvCapsFor(const std::vector<QsvAdapterCaps>& qsv, const LUID& luid) {
    for (const auto& c : qsv)
        if (SameLuid(c.luid, luid)) return &c;
    return nullptr;
}

// An Intel adapter whose Quick Sync H.264 passed the probe. HEVC or AV1 failing only means H.264
// (QsvEncoder::Open); H.264 failing means none of it can be trusted.
const QsvAdapterCaps* UsableQsv(const std::vector<QsvAdapterCaps>& qsv, const AdapterFacts& a) {
    if (a.vendor_id != kVendorIntel || a.software) return nullptr;
    const QsvAdapterCaps* c = QsvCapsFor(qsv, a.luid);
    return c && c->h264.Usable() ? c : nullptr;
}

// The Intel adapter Quick Sync records on, as PickAmd chooses (an Arc card beside the iGPU).
const AdapterFacts* PickIntel(const std::vector<AdapterFacts>& adapters, const std::vector<QsvAdapterCaps>& qsv) {
    const AdapterFacts*   best      = nullptr;
    const QsvAdapterCaps* best_caps = nullptr;
    for (const auto& a : adapters) {
        const QsvAdapterCaps* c = UsableQsv(qsv, a);
        if (!c) continue;
        const bool av1 = c->av1.Usable(), best_av1 = best_caps && best_caps->av1.Usable();
        if (!best || (av1 && !best_av1) || (av1 == best_av1 && a.dedicated_mb > best->dedicated_mb)) {
            best      = &a;
            best_caps = c;
        }
    }
    return best;
}

}  // namespace

std::optional<EncodeAdapter> PickCpuEncodeAdapter(const std::vector<AdapterFacts>& adapters) {
    const AdapterFacts* pick = nullptr;
    for (const auto& a : adapters)
        if (!pick && !a.software && a.owns_target_monitor) pick = &a;
    for (const auto& a : adapters)
        if (!pick && !a.software && !a.output_devices.empty()) pick = &a;
    for (const auto& a : adapters)
        if (!pick && !a.software) pick = &a;
    if (!pick && !adapters.empty()) pick = &adapters.front();
    if (!pick) return std::nullopt;
    return MakeTarget(*pick, EncoderBackend::X264);
}

std::optional<EncodeAdapter> PickEncodeAdapter(const std::vector<AdapterFacts>& adapters,
                                               std::string_view preference,
                                               const EncoderProbeCaps& probed,
                                               std::string* note, const LUID* game_gpu) {
    const std::vector<AmfAdapterCaps>& amf = probed.amf;
    const AdapterFacts* nvidia = FindVendor(adapters, kVendorNvidia);
    const AdapterFacts* amd    = PickAmd(adapters, amf);
    const AdapterFacts* intel  = PickIntel(adapters, probed.qsv);
    auto amf_target = [&](const AdapterFacts& a) {
        EncodeAdapter t = MakeTarget(a, EncoderBackend::Amf);
        const AmfAdapterCaps* c = CapsFor(amf, a.luid);
        t.av1_align_w = c->av1_align_w;
        t.av1_align_h = c->av1_align_h;
        return t;
    };
    auto qsv_target = [&](const AdapterFacts& a) {
        EncodeAdapter t = MakeTarget(a, EncoderBackend::Qsv);
        const QsvAdapterCaps* c = QsvCapsFor(probed.qsv, a.luid);
        t.av1_align_w = c->av1_align_w;
        t.av1_align_h = c->av1_align_h;
        return t;
    };

    if (preference == "cpu") return PickCpuEncodeAdapter(adapters);
    if (preference == "nvidia" && nvidia) return MakeTarget(*nvidia, EncoderBackend::Nvenc);
    if (preference == "amd" && amd) return amf_target(*amd);
    if (preference == "intel" && intel) return qsv_target(*intel);
    if (note && (preference == "nvidia" || preference == "amd" || preference == "intel")) {
        const char* why = "no such adapter";
        if (preference == "amd" && FindVendor(adapters, kVendorAmd)) why = "AMF probe failed";
        if (preference == "intel" && FindVendor(adapters, kVendorIntel)) why = "Quick Sync probe failed";
        *note = std::string("encode.adapter=") + std::string(preference) + " is not available (" + why + "); using auto";
    }
    // Auto. NVENC looks clearly better than AMF on game footage (VMAF, 60 fps, a 780M against an
    // RTX 5060): GTA V H.264 at 15 Mbps 95.8 vs 90.2, and AMF needs 15.4 Mbps where NVENC needs 10
    // for VMAF 90; Dota 2 and CS:GO 1-2.5 points apart. So a game rendering on the NVIDIA GPU, which
    // is awake for it anyway, records there.
    if (game_gpu)
        for (const auto& a : adapters)
            if (!a.software && a.vendor_id == kVendorNvidia && SameLuid(a.luid, *game_gpu))
                return MakeTarget(a, EncoderBackend::Nvenc);
    // Otherwise the GPU that drives the recorded monitor, when it can encode: frames never cross
    // adapters, and a sleeping NVIDIA GPU isn't woken just to record. On the panel (780M owns it,
    // 1080p30 H.264), AMF against NVENC: encode p99 9.5 vs 14.8 ms on the desktop, 10.0 vs 14.3 with
    // a game on the 780M (its 1% low 170 vs 149 fps); 3-6 W less in every case. An Intel GPU that
    // drives the display is treated the same way.
    for (const auto& a : adapters) {
        if (a.software || !a.owns_target_monitor) continue;
        if (a.vendor_id == kVendorNvidia) return MakeTarget(a, EncoderBackend::Nvenc);
        const AmfAdapterCaps* c = a.vendor_id == kVendorAmd ? CapsFor(amf, a.luid) : nullptr;
        if (c && c->h264) return amf_target(a);
        if (UsableQsv(probed.qsv, a)) return qsv_target(a);
    }
    if (nvidia) return MakeTarget(*nvidia, EncoderBackend::Nvenc);
    if (amd) return amf_target(*amd);
    if (intel) return qsv_target(*intel);
    return PickCpuEncodeAdapter(adapters);
}

void SetAmfAdapterCaps(const std::vector<AmfAdapterCaps>& caps) {
    std::lock_guard<std::mutex> lock(g_amf_caps_mutex);
    g_amf_caps = caps;
}


bool AmfUsable() {
    std::lock_guard<std::mutex> lock(g_amf_caps_mutex);
    for (const auto& c : g_amf_caps)
        if (c.h264) return true;
    return false;
}

void SetQsvAdapterCaps(const std::vector<QsvAdapterCaps>& caps) {
    std::lock_guard<std::mutex> lock(g_qsv_caps_mutex);
    g_qsv_caps = caps;
}

EncoderProbeCaps EncoderProbeCapsSnapshot() {
    EncoderProbeCaps caps;
    {
        std::lock_guard<std::mutex> lock(g_amf_caps_mutex);
        caps.amf = g_amf_caps;
    }
    std::lock_guard<std::mutex> lock(g_qsv_caps_mutex);
    caps.qsv = g_qsv_caps;
    return caps;
}

std::optional<QsvAdapterCaps> QsvAdapterCapsFor(const LUID& luid) {
    std::lock_guard<std::mutex> lock(g_qsv_caps_mutex);
    for (const auto& c : g_qsv_caps)
        if (SameLuid(c.luid, luid)) return c;
    return std::nullopt;
}

EncoderProbeResults ProbeEncoders(bool use_kept) {
    EncoderProbeResults r;
    r.amf = ProbeAmfOutOfProcess(use_kept);
    SetAmfAdapterCaps(r.amf.adapters);
    r.qsv = ProbeQsvOutOfProcess(use_kept);
    SetQsvAdapterCaps(r.qsv.adapters);
    return r;
}

namespace {
std::mutex                g_reprobe_mutex;  // held through a probe: a second pipeline waits for its answer
std::optional<AmfReprobe> g_amf_reprobe;
std::optional<QsvReprobe> g_qsv_reprobe;
std::mutex                g_reprobed_runtime_mutex;
std::string               g_reprobed_amf_runtime;  // the last AMF reprobe's runtime version

// A new answer replaces any older one for the same adapter.
template <class Caps>
void MergeCaps(std::mutex& mutex, std::vector<Caps>& into, const std::vector<Caps>& found) {
    if (found.empty()) return;
    std::lock_guard<std::mutex> lock(mutex);
    for (const auto& c : found) {
        std::erase_if(into, [&](const Caps& old) { return SameLuid(old.luid, c.luid); });
        into.push_back(c);
    }
}

void ReprobeNewAdapters(const std::vector<AdapterFacts>& adapters) {
    std::lock_guard<std::mutex> lock(g_reprobe_mutex);
    // Each reads the clock itself: the first may have just spent seconds in its probe.
    if (g_amf_reprobe) MergeCaps(g_amf_caps_mutex, g_amf_caps, g_amf_reprobe->Check(adapters, AmfReprobe::Clock::now()));
    if (g_qsv_reprobe) MergeCaps(g_qsv_caps_mutex, g_qsv_caps, g_qsv_reprobe->Check(adapters, QsvReprobe::Clock::now()));
}
}  // namespace

void EnableEncoderReprobe() {
    std::lock_guard<std::mutex> lock(g_reprobe_mutex);
    const auto adapters = EnumerateAdapters(nullptr);
    // A GPU back after its driver restarted runs the real probe: same driver, but it just reset.
    g_amf_reprobe.emplace(adapters, [] {
        AmfProbeResult r = ProbeAmfOutOfProcess(false);
        if (!r.runtime_version.empty()) {
            std::lock_guard<std::mutex> runtime_lock(g_reprobed_runtime_mutex);
            g_reprobed_amf_runtime = r.runtime_version;
        }
        return r;
    });
    g_qsv_reprobe.emplace(adapters, [] { return ProbeQsvOutOfProcess(false); });
}

bool AmfRuntimeReplaced() {
    std::lock_guard<std::mutex> lock(g_reprobed_runtime_mutex);
    return AmfRuntimeReplaced(LoadedAmfRuntimeVersion(), g_reprobed_amf_runtime);
}

std::optional<EncodeAdapter> ResolveEncodeAdapter(std::string_view preference, HMONITOR capture_monitor,
                                                  const LUID* exclude, const LUID* game_gpu) {
    // DXGI enumeration only: no device opens, so a sleeping GPU stays asleep through the recheck.
    // The exception is an AMD or Intel adapter that wasn't there at startup, probed when it appears.
    auto adapters = EnumerateAdapters(capture_monitor);
    if (preference != "cpu") ReprobeNewAdapters(adapters);
    if (exclude)
        std::erase_if(adapters, [&](const AdapterFacts& a) { return SameLuid(a.luid, *exclude); });
    std::string note;
    auto        picked = PickEncodeAdapter(adapters, preference, EncoderProbeCapsSnapshot(), &note, game_gpu);
    if (!note.empty()) {
        static std::mutex  mutex;
        static std::string last_note;
        std::lock_guard<std::mutex> lock(mutex);
        if (note != last_note) {
            Log::Warn("%s", note.c_str());
            last_note = note;
        }
    }
    return picked;
}

EncodeAdapter RequireEncodeAdapter(std::string_view preference) {
    auto picked = ResolveEncodeAdapter(preference);
    if (!picked) die("no adapter to capture on");
    Log::InfoW(L"encode adapter    %s  (%hs)", picked->description.c_str(), BackendName(picked->backend));
    return *picked;
}

bool CreateD3D11DeviceOnAdapter(const LUID& luid, winrt::com_ptr<ID3D11Device>& device,
                                winrt::com_ptr<ID3D11DeviceContext>& context, std::string& error,
                                UINT extra_flags) {
    winrt::com_ptr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(winrt::guid_of<IDXGIFactory1>(), factory.put_void()))) {
        error = "CreateDXGIFactory1 failed";
        return false;
    }
    winrt::com_ptr<IDXGIAdapter1> adapter;
    for (UINT i = 0;; ++i) {
        winrt::com_ptr<IDXGIAdapter1> candidate;
        if (factory->EnumAdapters1(i, candidate.put()) == DXGI_ERROR_NOT_FOUND) break;
        DXGI_ADAPTER_DESC1 desc{};
        candidate->GetDesc1(&desc);
        if (SameLuid(desc.AdapterLuid, luid)) {
            adapter = candidate;
            break;
        }
    }
    if (!adapter) {
        error = "encode adapter is no longer present";
        return false;
    }
    D3D_FEATURE_LEVEL got_level{};
    const HRESULT hr = D3D11CreateDevice(adapter.get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                                         D3D11_CREATE_DEVICE_BGRA_SUPPORT | extra_flags, nullptr, 0,
                                         D3D11_SDK_VERSION, device.put(), &got_level, context.put());
    if (FAILED(hr)) {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "D3D11CreateDevice failed (hr=0x%08lX)",
                      static_cast<unsigned long>(hr));
        error = buf;
        return false;
    }
    return true;
}

}  // namespace ombra
