#include "ombra/amf_probe.h"

#include "ombra/amf_encoder.h"
#include "ombra/child_process.h"
#include "ombra/encode_target.h"
#include "ombra/log.h"
#include "ombra/probe_cache.h"

#include <d3d11.h>
#include <dxgi1_2.h>

#include <winrt/base.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <sstream>

namespace ombra {

namespace {

// The child's deadlines (EndChildWhenStuck), and the parent's (longer, so the child's report of a hang
// wins when it can). OBS gives the whole probe 2.5 s; here each step gets that (a healthy one takes
// ~150 ms in all), and a PC busy starting up that keeps moving may run to 12 s.
constexpr DWORD kChildStallMs    = 2500;
constexpr DWORD kChildCapMs      = 12000;
constexpr DWORD kParentTimeoutMs = 13500;

}  // namespace

AmfProbeResult ParseAmfProbeOutput(const std::string& text) {
    AmfProbeResult     r;
    r.ran = true;
    std::istringstream in(text);
    std::string        line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.rfind("version=", 0) == 0) {
            r.runtime_version = line.substr(8);
        } else if (line.rfind("error=", 0) == 0) {
            if (r.error.empty()) r.error = line.substr(6);
        } else if (line.rfind("adapter=", 0) == 0) {
            AmfAdapterCaps caps;
            std::istringstream fields(line);
            std::string        field;
            while (fields >> field) {
                const auto eq = field.find('=');
                if (eq == std::string::npos) continue;
                const std::string key = field.substr(0, eq), value = field.substr(eq + 1);
                if (key == "adapter") caps.luid = U64ToLuid(std::strtoull(value.c_str(), nullptr, 16));
                else if (key == "h264") caps.h264 = value == "1";
                else if (key == "hevc") caps.hevc = value == "1";
                else if (key == "av1") caps.av1 = value == "1";
                else if (key == "av1_align") {
                    const auto x = value.find('x');
                    if (x != std::string::npos) {
                        caps.av1_align_w = static_cast<uint32_t>((std::max)(1ul, std::strtoul(value.c_str(), nullptr, 10)));
                        caps.av1_align_h = static_cast<uint32_t>((std::max)(1ul, std::strtoul(value.c_str() + x + 1, nullptr, 10)));
                    }
                }
            }
            r.adapters.push_back(caps);
        }
    }
    if (r.error.empty() && !r.H264Usable())
        r.error = r.adapters.empty() ? "probe reported no AMD adapter" : "no AMD adapter can encode H.264";
    return r;
}

AmfProbeResult FinishAmfProbe(const std::string& output, bool timed_out, unsigned long exit_code) {
    AmfProbeResult result = ParseAmfProbeOutput(output);
    if (timed_out && result.error.empty()) result.error = "probe process hung";
    if ((!timed_out && exit_code != 0 && result.error.empty()) ||
        (output.empty() && result.error == "probe reported no AMD adapter")) {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "probe process died (exit 0x%08lX)", exit_code);
        result.error = buf;
    }
    // The child writes an adapter's line before tearing its context down, so a hang or crash after
    // that leaves a report of a driver that just failed the test.
    if (!result.error.empty()) result.adapters.clear();
    return result;
}

int RunAmfProbeChild() {
    EndChildWhenStuck(kChildStallMs, kChildCapMs, "error=AMF init timed out");

    ChildStep("runtime");
    std::string error;
    const AmfRuntime* rt = LoadAmfRuntime(&error);
    if (!rt) {
        WriteChildLine("error=" + error);
        return 0;
    }
    WriteChildLine("version=" + AmfVersionString(rt->version));

    winrt::com_ptr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(winrt::guid_of<IDXGIFactory1>(), factory.put_void()))) {
        WriteChildLine("error=CreateDXGIFactory1 failed");
        return 0;
    }
    for (UINT i = 0;; ++i) {
        winrt::com_ptr<IDXGIAdapter1> adapter;
        if (factory->EnumAdapters1(i, adapter.put()) == DXGI_ERROR_NOT_FOUND) break;
        DXGI_ADAPTER_DESC1 desc{};
        adapter->GetDesc1(&desc);
        if (desc.VendorId != kVendorAmd || (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) continue;

        ChildStep("adapter");
        winrt::com_ptr<ID3D11Device> device;
        if (FAILED(D3D11CreateDevice(adapter.get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0,
                                     D3D11_SDK_VERSION, device.put(), nullptr, nullptr)))
            continue;
        amf::AMFContextPtr context;
        if (rt->factory->CreateContext(&context) != AMF_OK) continue;
        if (context->InitDX11(device.get()) != AMF_OK) continue;
        ChildStep("codecs");
        auto has = [&](const wchar_t* component) {
            amf::AMFComponentPtr encoder;
            return rt->factory->CreateComponent(context, component, &encoder) == AMF_OK;
        };
        uint32_t   av1_align_w = 1, av1_align_h = 1;
        const bool av1 = AmfAv1Alignment(*rt, context, av1_align_w, av1_align_h);
        char line[192];
        std::snprintf(line, sizeof(line), "adapter=%016llx h264=%d hevc=%d av1=%d av1_align=%ux%u",
                      static_cast<unsigned long long>(LuidToU64(desc.AdapterLuid)),
                      has(AMFVideoEncoderVCE_AVC), has(L"AMFVideoEncoderHW_HEVC"), av1, av1_align_w,
                      av1_align_h);
        WriteChildLine(line);
        context->Terminate();
    }
    return 0;
}

std::vector<std::string> FormatAmfAdapter(const AmfAdapterCaps& a, const std::string& runtime_version) {
    char line[192];
    std::snprintf(line, sizeof(line), "adapter=%016llx h264=%d hevc=%d av1=%d av1_align=%ux%u",
                  static_cast<unsigned long long>(LuidToU64(a.luid)), a.h264, a.hevc, a.av1, a.av1_align_w,
                  a.av1_align_h);
    std::vector<std::string> lines;
    if (!runtime_version.empty()) lines.push_back("version=" + runtime_version);
    lines.push_back(line);
    return lines;
}

AmfProbeResult ProbeAmfOutOfProcess(bool use_kept) {
    AmfProbeResult skipped;
    const std::vector<ProbeGpu> gpus = ProbeGpus(kVendorAmd);
    if (gpus.empty()) return skipped;
    // Loaded as data only: checks the driver shipped the runtime without running any of its code.
    HMODULE as_data = LoadLibraryExW(AMF_DLL_NAME, nullptr, LOAD_LIBRARY_AS_DATAFILE);
    if (!as_data) {
        Log::Info("amf probe         skipped: AMD adapter present but no amfrt64.dll");
        return skipped;
    }
    FreeLibrary(as_data);

    const auto     kept = KeptProbeFor("amf", gpus, use_kept);
    AmfProbeResult result;
    if (kept) {
        result = FinishAmfProbe(*kept, false, 0);
    } else {
        const ChildRun run = RunThisExe({L"amfprobe"}, nullptr, kParentTimeoutMs);
        if (run.error.empty()) {
            result = FinishAmfProbe(run.output, run.timed_out, run.exit_code);
        } else {
            result.ran   = true;
            result.error = run.error;
        }
        result.elapsed_ms = run.elapsed_ms;
        // A failed run also drops an earlier pass for these GPUs.
        std::vector<ProbePass> passed;
        for (const auto& a : result.adapters)
            if (ProbePassed(a)) passed.push_back({a.luid, FormatAmfAdapter(a, result.runtime_version)});
        KeepPassedProbe("amf", gpus, passed);
    }

    std::string caps;
    for (const auto& a : result.adapters) {
        char buf[128];
        std::snprintf(buf, sizeof(buf), "  LUID=0x%016llx H264=%d HEVC=%d AV1=%d (align %ux%u)",
                      static_cast<unsigned long long>(LuidToU64(a.luid)), a.h264, a.hevc, a.av1,
                      a.av1_align_w, a.av1_align_h);
        caps += buf;
    }
    const std::string took = kept ? "kept from an earlier start" : std::to_string(result.elapsed_ms) + " ms";
    Log::Info("amf probe         runtime %s%s  (%s)%s%s",
              result.runtime_version.empty() ? "?" : result.runtime_version.c_str(), caps.c_str(), took.c_str(),
              result.error.empty() ? "" : "  unusable: ", result.error.c_str());
    return result;
}

}  // namespace ombra
