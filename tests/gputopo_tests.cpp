// PickEncodeAdapter: pure, headless, no GPU. AdapterForMonitor: read-only DXGI.

#include <doctest/doctest.h>

#include "ombra/config.h"
#include "ombra/encode_target.h"
#include "ombra/gputopo.h"
#include "ombra/nvenc.h"
#include "ombra-ui/monitor_adapter.h"

#include <algorithm>

namespace ombra::test {

namespace {

AdapterFacts Adapter(UINT vendor, DWORD luid_low, const wchar_t* name, bool software = false,
                     bool has_output = false) {
    AdapterFacts a;
    a.vendor_id     = vendor;
    a.luid.LowPart  = luid_low;
    a.description   = name;
    a.software      = software;
    if (has_output) a.output_devices.push_back(L"\\\\.\\DISPLAY1");
    return a;
}

// What a passed AMF probe reports for one adapter.
AmfAdapterCaps Amf(DWORD luid_low, bool av1 = false) {
    AmfAdapterCaps c;
    c.luid.LowPart = luid_low;
    c.h264         = true;
    c.av1          = av1;
    if (av1) c.av1_align_w = 64, c.av1_align_h = 16;
    return c;
}

// What a passed Quick Sync probe reports for one adapter: H.264 always, AV1 when asked.
QsvAdapterCaps Qsv(DWORD luid_low, bool av1 = false) {
    QsvAdapterCaps c;
    c.luid.LowPart = luid_low;
    c.h264.state   = QsvCodecState::kOk;
    if (av1) c.av1.state = QsvCodecState::kOk;
    return c;
}

}  // namespace

TEST_CASE("PickEncodeAdapter: auto with no recorded monitor prefers NVIDIA, then AMD once AMF passed its probe") {
    const std::vector<AdapterFacts> hybrid = {Adapter(kVendorNvidia, 1, L"RTX"),
                                              Adapter(kVendorAmd, 2, L"780M"),
                                              Adapter(0x1414, 3, L"WARP", /*software=*/true)};
    auto picked = PickEncodeAdapter(hybrid, "auto", {{Amf(2)}});
    REQUIRE(picked);
    CHECK(picked->backend == EncoderBackend::Nvenc);
    CHECK(picked->luid.LowPart == 1);

    const std::vector<AdapterFacts> amd_only = {Adapter(kVendorAmd, 2, L"780M")};
    picked = PickEncodeAdapter(amd_only, "auto", {{Amf(2)}});
    REQUIRE(picked);
    CHECK(picked->backend == EncoderBackend::Amf);
    // An AMD adapter whose AMF runtime didn't pass the probe is not a hardware encoder: the CPU
    // records, capturing on that adapter.
    picked = PickEncodeAdapter(amd_only, "auto", {});
    REQUIRE(picked);
    CHECK(picked->backend == EncoderBackend::X264);
    CHECK(picked->luid.LowPart == 2);
    // A software adapter never hardware-encodes, but the CPU can still record through it.
    picked = PickEncodeAdapter({Adapter(0x1414, 3, L"WARP", true)}, "auto", {{Amf(3)}});
    REQUIRE(picked);
    CHECK(picked->backend == EncoderBackend::X264);
    CHECK_FALSE(PickEncodeAdapter({}, "auto", {}));
}

TEST_CASE("PickEncodeAdapter: auto records a game on the NVIDIA GPU it renders on") {
    std::vector<AdapterFacts> panel = {Adapter(kVendorNvidia, 1, L"RTX"),
                                       Adapter(kVendorAmd, 2, L"780M", false, /*has_output=*/true)};
    panel[1].owns_target_monitor = true;
    const LUID rtx = panel[0].luid, igpu = panel[1].luid;

    auto picked = PickEncodeAdapter(panel, "auto", {{Amf(2)}}, nullptr, &rtx);
    REQUIRE(picked);
    CHECK(picked->backend == EncoderBackend::Nvenc);
    CHECK(picked->luid.LowPart == 1);
    // A game on the display's own GPU, or no game known: the display's GPU.
    picked = PickEncodeAdapter(panel, "auto", {{Amf(2)}}, nullptr, &igpu);
    REQUIRE(picked);
    CHECK(picked->backend == EncoderBackend::Amf);
    picked = PickEncodeAdapter(panel, "auto", {{Amf(2)}}, nullptr, nullptr);
    REQUIRE(picked);
    CHECK(picked->backend == EncoderBackend::Amf);
    // The RTX left out (its encoder refused): the game's GPU isn't in the list, AMF records.
    picked = PickEncodeAdapter({panel[1]}, "auto", {{Amf(2)}}, nullptr, &rtx);
    REQUIRE(picked);
    CHECK(picked->backend == EncoderBackend::Amf);
    // Explicit choices ignore the game.
    picked = PickEncodeAdapter(panel, "amd", {{Amf(2)}}, nullptr, &rtx);
    REQUIRE(picked);
    CHECK(picked->backend == EncoderBackend::Amf);
    picked = PickEncodeAdapter(panel, "cpu", {{Amf(2)}}, nullptr, &rtx);
    REQUIRE(picked);
    CHECK(picked->backend == EncoderBackend::X264);
    // The RTX driving the display: NVENC either way.
    std::vector<AdapterFacts> external = panel;
    external[0].owns_target_monitor = true;
    external[1].owns_target_monitor = false;
    picked = PickEncodeAdapter(external, "auto", {{Amf(2)}}, nullptr, &igpu);
    REQUIRE(picked);
    CHECK(picked->backend == EncoderBackend::Nvenc);
}

TEST_CASE("ParseEngineInstanceLuid reads the LUID out of a GPU Engine instance name") {
    LUID luid{};
    REQUIRE(ParseEngineInstanceLuid(L"\\GPU Engine(pid_1234_luid_0x00000000_0x00013413_phys_0_eng_0_engtype_3D)\\Utilization Percentage", &luid));
    CHECK(luid.HighPart == 0);
    CHECK(luid.LowPart == 0x13413u);
    REQUIRE(ParseEngineInstanceLuid(L"pid_8_luid_0x00000001_0x0000ABCD_phys_0", &luid));
    CHECK(luid.HighPart == 1);
    CHECK(luid.LowPart == 0xABCDu);
    CHECK_FALSE(ParseEngineInstanceLuid(L"pid_8_phys_0", &luid));
}

TEST_CASE("PickEncodeAdapter: auto records on the GPU that drives the recorded monitor when it can encode") {
    // Hybrid laptop on its panel: the 780M owns the monitor, the RTX enumerates first.
    std::vector<AdapterFacts> panel = {Adapter(kVendorNvidia, 1, L"RTX"),
                                       Adapter(kVendorAmd, 2, L"780M", false, /*has_output=*/true),
                                       Adapter(0x1414, 3, L"WARP", true)};
    panel[1].owns_target_monitor = true;
    auto picked = PickEncodeAdapter(panel, "auto", {{Amf(2, true)}});
    REQUIRE(picked);
    CHECK(picked->backend == EncoderBackend::Amf);
    CHECK(picked->luid.LowPart == 2);
    CHECK(picked->av1_align_w == 64);
    // Its AMF didn't pass the probe: NVIDIA next, not the CPU on the owner.
    picked = PickEncodeAdapter(panel, "auto", {});
    REQUIRE(picked);
    CHECK(picked->backend == EncoderBackend::Nvenc);
    // Explicit choices don't follow the display.
    picked = PickEncodeAdapter(panel, "nvidia", {{Amf(2)}});
    REQUIRE(picked);
    CHECK(picked->backend == EncoderBackend::Nvenc);
    picked = PickEncodeAdapter(panel, "cpu", {{Amf(2)}});
    REQUIRE(picked);
    CHECK(picked->backend == EncoderBackend::X264);
    CHECK(picked->luid.LowPart == 2);
    // "nvidia" that isn't there falls back to auto, which follows the display too.
    std::string note;
    picked = PickEncodeAdapter({panel[1]}, "nvidia", {{Amf(2)}}, &note);
    REQUIRE(picked);
    CHECK(picked->backend == EncoderBackend::Amf);

    // The external monitor wired to the RTX: NVENC.
    std::vector<AdapterFacts> external = panel;
    external[1].owns_target_monitor = false;
    external[0].owns_target_monitor = true;
    external[0].output_devices.push_back(L"\\\\.\\DISPLAY2");
    picked = PickEncodeAdapter(external, "auto", {{Amf(2, true)}});
    REQUIRE(picked);
    CHECK(picked->backend == EncoderBackend::Nvenc);
    CHECK(picked->luid.LowPart == 1);

    // A Ryzen iGPU drives the monitor beside a Radeon dGPU: the owner, though PickAmd's own
    // preference (more memory) is the dGPU.
    AdapterFacts igpu = Adapter(kVendorAmd, 1, L"Radeon 780M", false, true);
    AdapterFacts dgpu = Adapter(kVendorAmd, 2, L"Radeon RX 7800M");
    igpu.dedicated_mb        = 512;
    dgpu.dedicated_mb        = 12288;
    igpu.owns_target_monitor = true;
    picked = PickEncodeAdapter({igpu, dgpu}, "auto", {{Amf(1, true), Amf(2, true)}});
    REQUIRE(picked);
    CHECK(picked->luid.LowPart == 1);
    // A software adapter that owns it (a remote session) is skipped.
    std::vector<AdapterFacts> remote = {Adapter(kVendorNvidia, 1, L"RTX"), Adapter(0x1414, 3, L"WARP", true)};
    remote[1].owns_target_monitor = true;
    picked = PickEncodeAdapter(remote, "auto", {});
    REQUIRE(picked);
    CHECK(picked->backend == EncoderBackend::Nvenc);
}

TEST_CASE("PickEncodeAdapter: cpu captures on the adapter that drives a display") {
    // Hybrid laptop: the RTX enumerates first but the panel hangs off the iGPU.
    const std::vector<AdapterFacts> hybrid = {Adapter(kVendorNvidia, 1, L"RTX"),
                                              Adapter(kVendorAmd, 2, L"780M", false, /*has_output=*/true),
                                              Adapter(0x1414, 3, L"WARP", true)};
    auto picked = PickEncodeAdapter(hybrid, "cpu", {{Amf(2)}});
    REQUIRE(picked);
    CHECK(picked->backend == EncoderBackend::X264);
    CHECK(picked->luid.LowPart == 2);
    // Both GPUs drive a display (an HDMI port wired to the dGPU): the one owning the captured monitor.
    std::vector<AdapterFacts> both = hybrid;
    both[0].output_devices.push_back(L"\\\\.\\DISPLAY2");
    both[0].owns_target_monitor = true;
    picked = PickCpuEncodeAdapter(both);
    REQUIRE(picked);
    CHECK(picked->luid.LowPart == 1);
    // No adapter reports an output (a headless box): the first hardware one, never WARP over it.
    picked = PickCpuEncodeAdapter({Adapter(0x1414, 3, L"WARP", true), Adapter(kVendorNvidia, 1, L"RTX")});
    REQUIRE(picked);
    CHECK(picked->luid.LowPart == 1);
}

TEST_CASE("PickEncodeAdapter: an explicit vendor wins, and a missing one falls back to auto with a note") {
    const std::vector<AdapterFacts> hybrid = {Adapter(kVendorNvidia, 1, L"RTX"),
                                              Adapter(kVendorAmd, 2, L"780M")};
    std::string note;
    auto picked = PickEncodeAdapter(hybrid, "amd", {{Amf(2)}}, &note);
    REQUIRE(picked);
    CHECK(picked->backend == EncoderBackend::Amf);
    CHECK(note.empty());

    // "amd" with a failed probe: falls back rather than refusing to record.
    picked = PickEncodeAdapter(hybrid, "amd", {}, &note);
    REQUIRE(picked);
    CHECK(picked->backend == EncoderBackend::Nvenc);
    CHECK(note.find("AMF probe failed") != std::string::npos);

    // "nvidia" after a MUX switch or on an AMD-only machine.
    note.clear();
    picked = PickEncodeAdapter({Adapter(kVendorAmd, 2, L"780M")}, "nvidia", {{Amf(2)}}, &note);
    REQUIRE(picked);
    CHECK(picked->backend == EncoderBackend::Amf);
    CHECK(note.find("no such adapter") != std::string::npos);
}

TEST_CASE("AmfReprobe: an AMD adapter that comes back under a new LUID is probed, the startup ones never again") {
    const AmfReprobe::Clock::time_point t0{};
    int                         probes = 0;
    std::vector<AmfAdapterCaps> answer;
    AmfReprobe reprobe({Adapter(kVendorNvidia, 1, L"RTX"), Adapter(kVendorAmd, 2, L"780M")}, [&] {
        ++probes;
        AmfProbeResult r;
        r.adapters = answer;
        return r;
    });
    // Nothing new: the startup probe's answer stands, even if it was a failure.
    CHECK(reprobe.Check({Adapter(kVendorNvidia, 1, L"RTX"), Adapter(kVendorAmd, 2, L"780M")}, t0).empty());
    // Not AMD, or not hardware.
    CHECK(reprobe.Check({Adapter(kVendorNvidia, 7, L"RTX"), Adapter(kVendorAmd, 8, L"WARP", true)}, t0).empty());
    CHECK(probes == 0);

    const std::vector<AdapterFacts> back = {Adapter(kVendorAmd, 9, L"780M")};
    SUBCASE("a pass is final") {
        AmfAdapterCaps startup_one = Amf(2);  // the child answers for it too, worse this time
        startup_one.h264           = false;
        answer = {startup_one, Amf(9)};
        const auto found = reprobe.Check(back, t0);
        REQUIRE(found.size() == 1);
        CHECK(found[0].luid.LowPart == 9);
        const auto picked = PickEncodeAdapter(back, "amd", {found});
        REQUIRE(picked);
        CHECK(picked->backend == EncoderBackend::Amf);
        CHECK(reprobe.Check(back, t0 + std::chrono::hours(1)).empty());
        CHECK(probes == 1);
    }
    SUBCASE("a failure is retried, spaced out, a few times") {
        reprobe.Check(back, t0);
        reprobe.Check(back, t0 + std::chrono::seconds(30));
        CHECK(probes == 1);
        for (int i = 1; i < 10; ++i) reprobe.Check(back, t0 + i * AmfReprobe::kRetryAfter);
        CHECK(probes == AmfReprobe::kTries);
    }
}

TEST_CASE("AmfRuntimeReplaced: only two known, different versions") {
    CHECK(AmfRuntimeReplaced("1.5.1", "1.4.36"));
    CHECK(AmfRuntimeReplaced("1.4.36", "1.5.1"));
    CHECK_FALSE(AmfRuntimeReplaced("1.5.1", "1.5.1"));
    CHECK(AmfRuntimeReplaced("none", "1.4.36"));    // the load failed here, a new process can
    CHECK_FALSE(AmfRuntimeReplaced("", "1.4.36"));  // never loaded here: the open loads the new one
    CHECK_FALSE(AmfRuntimeReplaced("1.5.1", ""));   // no reprobe, or one that never got that far
}

TEST_CASE("QsvReprobe: an Intel adapter that comes back is probed until H.264 passes, AMD ones never") {
    const QsvReprobe::Clock::time_point t0{};
    int                         probes = 0;
    std::vector<QsvAdapterCaps> answer;
    QsvReprobe reprobe({Adapter(kVendorIntel, 2, L"Iris Xe")}, [&] {
        ++probes;
        QsvProbeResult r;
        r.adapters = answer;
        return r;
    });
    CHECK(reprobe.Check({Adapter(kVendorIntel, 2, L"Iris Xe"), Adapter(kVendorAmd, 8, L"780M")}, t0).empty());
    CHECK(probes == 0);

    const std::vector<AdapterFacts> back = {Adapter(kVendorIntel, 9, L"Iris Xe")};
    QsvAdapterCaps                  failed = Qsv(9, false);
    failed.h264                            = {QsvCodecState::kFailed, 0, "stale picture"};
    answer                                 = {failed};
    CHECK(reprobe.Check(back, t0).size() == 1);  // a failure is reported too, and retried later
    CHECK(reprobe.Check(back, t0 + std::chrono::seconds(30)).empty());
    answer = {Qsv(9, false)};
    const auto found = reprobe.Check(back, t0 + QsvReprobe::kRetryAfter);
    REQUIRE(found.size() == 1);
    CHECK(PickEncodeAdapter(back, "intel", {{}, found}));
    CHECK(reprobe.Check(back, t0 + std::chrono::hours(1)).empty());
    CHECK(probes == 2);
}

TEST_CASE("PickEncodeAdapter: AMF records on an adapter its probe passed, preferring the discrete one") {
    // Ryzen iGPU + Radeon dGPU, the iGPU enumerating first.
    AdapterFacts igpu = Adapter(kVendorAmd, 1, L"Radeon 780M", false, /*has_output=*/true);
    AdapterFacts dgpu = Adapter(kVendorAmd, 2, L"Radeon RX 7800M");
    igpu.dedicated_mb = 512;
    dgpu.dedicated_mb = 12288;
    const std::vector<AdapterFacts> both = {igpu, dgpu};

    // Both passed: the discrete one, with its own AV1 alignment.
    auto picked = PickEncodeAdapter(both, "auto", {{Amf(1, true), Amf(2, true)}});
    REQUIRE(picked);
    CHECK(picked->backend == EncoderBackend::Amf);
    CHECK(picked->luid.LowPart == 2);
    CHECK(picked->av1_align_w == 64);
    // Only the iGPU passed (dGPU driver broken): never the adapter the probe didn't clear.
    picked = PickEncodeAdapter(both, "amd", {{Amf(1)}});
    REQUIRE(picked);
    CHECK(picked->backend == EncoderBackend::Amf);
    CHECK(picked->luid.LowPart == 1);
    CHECK(picked->av1_align_w == 1);
    // AV1 outranks memory: the codec default is AV1.
    picked = PickEncodeAdapter(both, "auto", {{Amf(1, true), Amf(2, false)}});
    REQUIRE(picked);
    CHECK(picked->luid.LowPart == 1);
    // A probe entry without H.264 isn't usable.
    AmfAdapterCaps no_h264 = Amf(2);
    no_h264.h264 = false;
    picked = PickEncodeAdapter(both, "auto", {{no_h264}});
    REQUIRE(picked);
    CHECK(picked->backend == EncoderBackend::X264);
}

TEST_CASE("PickEncodeAdapter: an Intel GPU is treated like AMD once Quick Sync passed its probe") {
    std::vector<AdapterFacts> laptop = {Adapter(kVendorNvidia, 1, L"RTX"),
                                        Adapter(kVendorIntel, 2, L"Iris Xe", false, /*has_output=*/true)};
    laptop[1].owns_target_monitor = true;
    const LUID rtx = laptop[0].luid;

    // The panel's Intel GPU records the desktop; a game on the RTX records there.
    auto picked = PickEncodeAdapter(laptop, "auto", {{}, {Qsv(2)}});
    REQUIRE(picked);
    CHECK(picked->backend == EncoderBackend::Qsv);
    CHECK(picked->luid.LowPart == 2);
    picked = PickEncodeAdapter(laptop, "auto", {{}, {Qsv(2)}}, nullptr, &rtx);
    REQUIRE(picked);
    CHECK(picked->backend == EncoderBackend::Nvenc);
    // No probe answer, or H.264 failed while HEVC passed: never Quick Sync.
    picked = PickEncodeAdapter(laptop, "auto", {});
    REQUIRE(picked);
    CHECK(picked->backend == EncoderBackend::Nvenc);
    QsvAdapterCaps hevc_only = Qsv(2);
    hevc_only.h264.state = QsvCodecState::kFailed;
    hevc_only.hevc.state = QsvCodecState::kOk;
    picked = PickEncodeAdapter({laptop[1]}, "auto", {{}, {hevc_only}});
    REQUIRE(picked);
    CHECK(picked->backend == EncoderBackend::X264);
    // An encode that couldn't be checked still counts.
    QsvAdapterCaps unverified = Qsv(2);
    unverified.h264.state = QsvCodecState::kUnverified;
    picked = PickEncodeAdapter(laptop, "auto", {{}, {unverified}});
    REQUIRE(picked);
    CHECK(picked->backend == EncoderBackend::Qsv);

    // Named.
    picked = PickEncodeAdapter(laptop, "intel", {{}, {Qsv(2)}}, nullptr, &rtx);
    REQUIRE(picked);
    CHECK(picked->backend == EncoderBackend::Qsv);
    std::string note;
    picked = PickEncodeAdapter(laptop, "intel", {}, &note);
    REQUIRE(picked);
    CHECK(picked->backend == EncoderBackend::Nvenc);
    CHECK(note.find("Quick Sync probe failed") != std::string::npos);
    note.clear();
    picked = PickEncodeAdapter({laptop[0]}, "intel", {}, &note);
    CHECK(note.find("no such adapter") != std::string::npos);

    // Fallback order when no encoder drives the display: NVIDIA, AMD, Intel, CPU.
    std::vector<AdapterFacts> three = {Adapter(kVendorIntel, 2, L"Iris Xe"), Adapter(kVendorAmd, 3, L"RX")};
    picked = PickEncodeAdapter(three, "auto", {{Amf(3)}, {Qsv(2)}});
    REQUIRE(picked);
    CHECK(picked->backend == EncoderBackend::Amf);
    picked = PickEncodeAdapter(three, "auto", {{}, {Qsv(2)}});
    REQUIRE(picked);
    CHECK(picked->backend == EncoderBackend::Qsv);

    // An Arc card beside the iGPU: the AV1 one, then the one with more memory; alignment travels along.
    AdapterFacts igpu = Adapter(kVendorIntel, 2, L"Iris Xe");
    AdapterFacts arc  = Adapter(kVendorIntel, 4, L"Arc A770");
    igpu.dedicated_mb = 128;
    arc.dedicated_mb  = 16384;
    QsvAdapterCaps arc_caps = Qsv(4, true);
    arc_caps.av1_align_w = arc_caps.av1_align_h = 16;
    picked = PickEncodeAdapter({igpu, arc}, "intel", {{}, {Qsv(2), arc_caps}});
    REQUIRE(picked);
    CHECK(picked->luid.LowPart == 4);
    CHECK(picked->av1_align_h == 16);
    picked = PickEncodeAdapter({igpu, arc}, "intel", {{}, {Qsv(2, true), Qsv(4)}});
    REQUIRE(picked);
    CHECK(picked->luid.LowPart == 2);
}

// The driver's NVENC API picks the vendored copy: 13.0 from driver 570, 11.1 from 471.41, else none.
TEST_CASE("NvencApiFor picks the newest vendored NVENC API the driver accepts") {
    CHECK(NvencApiFor(0) == NvencApi::TooOld);
    CHECK(NvencApiFor(0xB0) == NvencApi::TooOld);  // 11.0
    CHECK(NvencApiFor(0xB1) == NvencApi::V11_1);
    CHECK(NvencApiFor(0xC2) == NvencApi::V11_1);  // 12.2: a 12.x driver still refuses 13.0 structs
    CHECK(NvencApiFor(0xD0) == NvencApi::V13_0);
    CHECK(NvencApiFor(0xD1) == NvencApi::V13_0);
}

TEST_CASE("NvencEffectiveMaxApi caps the driver's API only downwards") {
    SetNvencMaxApiForTest(0xB1);
    CHECK(NvencEffectiveMaxApi(0xD0) == 0xB1);
    CHECK(NvencEffectiveMaxApi(0xA0) == 0xA0);  // a cap never raises an older driver
    CHECK(NvencEffectiveMaxApi(0) == 0);
    SetNvencMaxApiForTest(0);
    CHECK(NvencEffectiveMaxApi(0xD0) == 0xD0);
}

}  // namespace ombra::test

// The overlay and toast draw on the GPU that drives their monitor (monitor_adapter.h). Read-only:
// enumerates this machine's adapters, opens no device.
TEST_CASE("monitor adapter: the primary monitor's adapter is the one the engine calls its owner") {
    const HMONITOR primary = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    const auto adapter = ombra_ui::AdapterForMonitor(primary);
    const auto facts = ombra::EnumerateAdapters(primary);
    const auto owner = std::find_if(facts.begin(), facts.end(), [](const ombra::AdapterFacts& a) { return a.owns_target_monitor; });
    if (owner == facts.end()) {
        CHECK_FALSE(adapter);  // no adapter reports an output (a remote session): default device
        return;
    }
    REQUIRE(adapter);
    DXGI_ADAPTER_DESC1 desc{};
    REQUIRE(SUCCEEDED(adapter->GetDesc1(&desc)));
    CHECK(desc.AdapterLuid.LowPart == owner->luid.LowPart);
    CHECK(desc.AdapterLuid.HighPart == owner->luid.HighPart);
    CHECK_FALSE(ombra_ui::AdapterForMonitor(nullptr));
}
