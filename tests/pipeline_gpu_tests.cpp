// The real pipeline on Windows' encoders and GPUs (support/pipeline_rig.h). The cases Linux runs too are
// in shared_pipeline_gpu_tests.cpp.
//
// "gpu" suite: runs only with `ombra-tests --gpu`.

#include <doctest/doctest.h>

#include "support/amf_caps.h"
#include "support/nvenc_caps.h"
#include "support/pipeline_rig.h"

#include "ombra/config.h"
#include "ombra/capture.h"
#include "ombra/clip_file.h"
#include "ombra/controller.h"
#include "ombra/encode_target.h"
#include "ombra/encoder.h"
#include "ombra/nvenc.h"
#include "ombra/engine_pipe.h"
#include "ombra/json.h"
#include "ombra/log.h"
#include "ombra/audio_tracks.h"
#include "ombra/reconfig.h"
#include "ombra/ring.h"
#include "ombra/save.h"
#include "ombra/supervisor.h"
#include "ombra/util.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <fstream>
#include <future>
#include <iterator>
#include <memory>
#include <numbers>
#include <string>
#include <thread>
#include <vector>

namespace ombra::test {

namespace {

// The ring, the save and the mux on real encoder output: a 3 s window of `requested` asked of
// `adapter` (with encode.amf_av1_unaligned = `unaligned`) saves as a clean constant-rate clip in
// `codec` at `size`, starting on a key frame, whose image is `picture` (the clap; 0: all of `size`).
void SaveThrough(const char* adapter, const std::wstring& name, VideoCodec requested, const char* unaligned,
                 VideoCodec codec, VideoSize size = {320, 180}, VideoSize picture = {}) {
    EncoderOptions opts;
    opts.adapter       = adapter;
    opts.codec         = requested;
    opts.av1_unaligned = unaligned;
    PipelineRig rig(name, opts);
    rig.Start();
    std::this_thread::sleep_for(3500ms);
    const auto params = rig.supervisor.CurrentParams();
    CHECK(params.codec == codec);
    CHECK(params.width == size.width);
    CHECK(params.height == size.height);

    REQUIRE(rig.Save(QpcNow()) == SaveOutcome::kSaved);
    const std::wstring file = rig.SavedPath();
    CheckCleanVideo(file, size.width, size.height, VideoCodecName(codec));
    ClipInfo info;
    REQUIRE(ReadClipInfo(file, info));
    CHECK(info.picture_width == (picture.width ? picture.width : size.width));
    CHECK(info.picture_height == (picture.height ? picture.height : size.height));
    const VideoFrames frames = ProbeVideoFrames(file);
    MESSAGE("frames " << frames.count << ", pts " << frames.first_pts_s << ".." << frames.last_pts_s);
    CHECK(frames.first_is_key);
    CHECK(frames.count >= 3 * kFps - 2);
    CHECK(frames.count <= 4 * kFps + 1);
    CHECK(frames.last_pts_s - frames.first_pts_s ==
          doctest::Approx(double(frames.count - 1) / kFps).epsilon(0.01));
    CHECK(rig.supervisor.RebuildCount() == 0);
}

void SaveAv1Through(const char* adapter, const std::wstring& name, const char* unaligned = "h264",
                    VideoCodec codec = VideoCodec::AV1, VideoSize size = {320, 180}, VideoSize picture = {}) {
    SaveThrough(adapter, name, VideoCodec::AV1, unaligned, codec, size, picture);
}

}  // namespace

TEST_CASE("gpu: NVENC AV1 through the real pipeline saves a clean av01 clip" * doctest::test_suite("gpu")) {
    if (!NvencRecordsAv1()) {
        MESSAGE("this NVIDIA GPU has no AV1 encoder: skipped");
        return;
    }
    SaveAv1Through("nvidia", L"av1-nvenc");
}

// HEVC has no size grid on either vendor: 320x180 records as is, and AMF's 180 isn't padded.
TEST_CASE("gpu: HEVC through the real pipeline saves a clean hvc1 clip" * doctest::test_suite("gpu")) {
    SUBCASE("nvenc") { SaveThrough("nvidia", L"hevc-nvenc", VideoCodec::HEVC, "pad", VideoCodec::HEVC); }
    SUBCASE("amf") {
        bool any_amd = false;
        for (const auto& a : EnumerateAdapters(nullptr)) any_amd |= a.vendor_id == kVendorAmd && !a.software;
        if (!any_amd) {
            MESSAGE("no AMD adapter: skipped");
            return;
        }
        SeedAmfCapsInProcess();
        SaveThrough("amd", L"hevc-amf", VideoCodec::HEVC, "pad", VideoCodec::HEVC);
        SetAmfAdapterCaps({});
    }
}

// The synthetic source is 320x180, off RDNA3's 64x16 AV1 grid, so each encode.amf_av1_unaligned
// mode gives its own result. Sizes assume that grid (MESSAGEd); another AMD GPU may differ.
TEST_CASE("gpu: AMF AV1 through the real pipeline, per encode.amf_av1_unaligned mode" * doctest::test_suite("gpu")) {
    bool any_amd = false;
    for (const auto& a : EnumerateAdapters(nullptr)) any_amd |= a.vendor_id == kVendorAmd && !a.software;
    if (!any_amd) {
        MESSAGE("no AMD adapter: skipped");
        return;
    }
    SeedAmfCapsInProcess();  // what the engine's startup probe does, in-process
    const auto amd = ResolveEncodeAdapter("amd");
    REQUIRE(amd);
    MESSAGE("AV1 alignment " << amd->av1_align_w << "x" << amd->av1_align_h);
    REQUIRE((180 % amd->av1_align_h) != 0);
    SUBCASE("h264") { SaveAv1Through("amd", L"av1-amf-h264", "h264", VideoCodec::H264, {320, 180}); }
    SUBCASE("pad") {
        SaveAv1Through("amd", L"av1-amf-pad", "pad", VideoCodec::AV1,
                       PredictPaddedSize({320, 180}, amd->av1_align_w, amd->av1_align_h, Av1PadRule::kAmf),
                       {320, 180});
    }
    SUBCASE("scale") {
        SaveAv1Through("amd", L"av1-amf-scale", "scale", VideoCodec::AV1,
                       PlanEncode({320, 180}, VideoCodec::AV1, amd->av1_align_w, amd->av1_align_h, "scale").size);
    }
    SetAmfAdapterCaps({});
}

// AV1 asked for, H.264 opened: the segment records what was opened, so the save is a valid H.264
// file rather than H.264 bytes in an av01 box.
TEST_CASE("gpu: an AV1 pipeline on a GPU without AV1 saves H.264" * doctest::test_suite("gpu")) {
    SetAv1UnsupportedForTest(true);
    EncoderOptions opts;
    opts.codec = VideoCodec::AV1;
    PipelineRig rig(L"av1-fallback", opts);
    rig.Start();
    std::this_thread::sleep_for(3500ms);
    CHECK(rig.supervisor.CurrentParams().codec == VideoCodec::H264);
    REQUIRE(rig.Save(QpcNow()) == SaveOutcome::kSaved);
    CheckCleanH264(rig.SavedPath(), 320, 180);
    SetAv1UnsupportedForTest(false);
}

// A driver that stops at NVENC API 11.x records through the 11.1 copy: AV1 asked for, H.264 saved.
TEST_CASE("gpu: NVENC through API 11.1 in the real pipeline saves a clean H.264 clip" * doctest::test_suite("gpu")) {
    NvencApiCapForTest cap(kNvencApi11_1);
    SaveAv1Through("nvidia", L"nvenc-api11", "h264", VideoCodec::H264);
}

// Below 11.1 the pipeline records on the CPU, and the fallback names the driver for the notice.
TEST_CASE("gpu: an NVIDIA driver below API 11.1 falls back to x264 and names the driver" * doctest::test_suite("gpu")) {
    NvencApiCapForTest cap(0xB0);
    EncoderOptions opts;
    opts.adapter = "nvidia";
    PipelineRig      rig(L"nvenc-too-old", opts);
    std::atomic<int> fallbacks{0};
    std::string      code_seen;
    rig.supervisor.SetEncoderFallbackCallback([&](const std::string& code) {
        code_seen = code;
        ++fallbacks;
    });
    rig.Start();
    CHECK(rig.supervisor.CurrentEncodeAdapter().backend == EncoderBackend::X264);
    CHECK(rig.supervisor.CpuFallbackCode() == IVideoEncoder::kFaultDriverTooOld);
    CHECK(fallbacks.load() == 1);
    CHECK(code_seen == IVideoEncoder::kFaultDriverTooOld);
    std::this_thread::sleep_for(3500ms);
    REQUIRE(rig.Save(QpcNow()) == SaveOutcome::kSaved);
    CheckCleanH264(rig.SavedPath(), 320, 180);
}

// Switching to the NVIDIA GPU in Settings with a driver below 11.1: straight to the CPU, without
// the backoff through builds that can't open (1 + 2 s with nothing recording).
TEST_CASE("gpu: picking an NVIDIA GPU whose driver is too old records on the CPU at once" * doctest::test_suite("gpu")) {
    NvencApiCapForTest cap(0xB0);
    EncoderOptions     opts;
    opts.adapter = "cpu";
    PipelineRig rig(L"nvenc-too-old-switch", opts);
    rig.Start();
    REQUIRE(rig.supervisor.CurrentEncodeAdapter().backend == EncoderBackend::X264);

    PipelineSupervisor::SupervisorReconfigParams req;
    req.tier             = ApplyTier::Rebuild;
    req.fps              = kFps;
    req.bitrate_kbps     = kBitrateKbps;
    req.keyframe_sec     = kKeyframeSec;
    req.encoder_opts     = opts;
    req.encoder_opts.adapter = "nvidia";
    const auto t0 = std::chrono::steady_clock::now();
    REQUIRE(rig.supervisor.RequestReconfigure(req));
    REQUIRE(WaitFor([&] { return !rig.supervisor.CpuFallbackCode().empty(); }, 15000ms));
    CHECK(std::chrono::steady_clock::now() - t0 < 1500ms);
    CHECK(rig.supervisor.CpuFallbackCode() == IVideoEncoder::kFaultDriverTooOld);
    CHECK(rig.supervisor.CurrentEncodeAdapter().backend == EncoderBackend::X264);
}

// A driver update: the NVIDIA adapter vanishes, a rebuild lands on AMD, and NVIDIA comes back.
TEST_CASE("gpu: a pipeline that fell to AMD returns to the GPU encode.adapter wants once it's back" *
          doctest::test_suite("gpu")) {
    SetAmfAdapterCaps(AllAmdH264Caps());
    const auto adapters = EnumerateAdapters(nullptr);
    const auto amd = PickEncodeAdapter(adapters, "amd", EncoderProbeCapsSnapshot());
    const auto nvidia = PickEncodeAdapter(adapters, "nvidia", {});
    if (!amd || amd->backend != EncoderBackend::Amf || !nvidia || nvidia->backend != EncoderBackend::Nvenc) {
        MESSAGE("needs both an AMD and an NVIDIA GPU: skipped");
        return;
    }
    std::string preference = "auto";
    bool moves = true;
    SUBCASE("auto moves") {}
    SUBCASE("nvidia moves") { preference = "nvidia"; }
    SUBCASE("an explicit AMD stays") { preference = "amd"; moves = false; }

    EncoderOptions opts;
    opts.adapter = preference;
    // Declared before the rig: its destructor joins the watchdog that calls the lambdas reading them.
    std::atomic<bool> nvidia_back{false};
    PipelineRig rig(L"adapter-return", opts);
    rig.supervisor.SetAdapterResolver(
        [&](const LUID*, const LUID*) -> std::optional<EncodeAdapter> { return nvidia_back.load() ? *nvidia : *amd; }, 200ms);
    rig.Start();
    REQUIRE(WaitFor([&] { return rig.scene->opens.load() == 1; }, 5000ms));
    REQUIRE(rig.supervisor.CurrentEncodeAdapter().backend == EncoderBackend::Amf);
    // Nothing better yet: a healthy pipeline stays put through several checks.
    std::this_thread::sleep_for(1000ms);
    CHECK(rig.supervisor.RebuildCount() == 0);
    CHECK(rig.scene->opens.load() == 1);

    nvidia_back.store(true);
    if (moves) {
        CHECK(WaitFor([&] { return rig.supervisor.CurrentEncodeAdapter().backend == EncoderBackend::Nvenc; }, 8000ms));
        // And it stays, and records: NVENC is first in the order, nothing rebuilds it again, and a
        // save holds the new segment.
        std::this_thread::sleep_for(2000ms);
        CHECK(rig.scene->opens.load() == 2);
        CHECK(rig.ring.BarrierCount() == 1);  // the move's cut; the first segment drops none
        CHECK(rig.Save(QpcNow()) == SaveOutcome::kSaved);
    } else {
        std::this_thread::sleep_for(1500ms);
        CHECK(rig.supervisor.CurrentEncodeAdapter().backend == EncoderBackend::Amf);
        CHECK(rig.scene->opens.load() == 1);
    }
}

// The AMD driver restarts under an explicit encode.adapter=amd: the rebuild finds no AMD encoder
// and lands on the CPU, then the GPU is back.
TEST_CASE("gpu: an explicit AMD that fell to the CPU returns to AMF once the GPU is back" *
          doctest::test_suite("gpu")) {
    SetAmfAdapterCaps(AllAmdH264Caps());
    const auto adapters = EnumerateAdapters(nullptr);
    const auto amd = PickEncodeAdapter(adapters, "amd", EncoderProbeCapsSnapshot());
    const auto cpu = PickEncodeAdapter(adapters, "cpu", {});
    if (!amd || amd->backend != EncoderBackend::Amf || !cpu) {
        MESSAGE("no AMD adapter: skipped");
        return;
    }
    EncoderOptions opts;
    opts.adapter = "amd";
    std::atomic<bool> amd_back{false};
    PipelineRig rig(L"amd-return", opts);
    rig.supervisor.SetAdapterResolver(
        [&](const LUID*, const LUID*) -> std::optional<EncodeAdapter> { return amd_back.load() ? *amd : *cpu; }, 200ms);
    rig.Start();
    REQUIRE(WaitFor([&] { return rig.scene->opens.load() == 1; }, 5000ms));
    REQUIRE(rig.supervisor.CurrentEncodeAdapter().backend == EncoderBackend::X264);
    std::this_thread::sleep_for(1000ms);
    CHECK(rig.scene->opens.load() == 1);  // still missing: the CPU keeps recording, uncut

    amd_back.store(true);
    CHECK(WaitFor([&] { return rig.supervisor.CurrentEncodeAdapter().backend == EncoderBackend::Amf; }, 8000ms));
    std::this_thread::sleep_for(2000ms);
    CHECK(rig.scene->opens.load() == 2);  // and it stays
    CHECK(rig.Save(QpcNow()) == SaveOutcome::kSaved);
}

// A game starts on the NVIDIA GPU while the display's AMD GPU records: auto moves at once (not on
// the slow recheck), and after the game closes it stays until the game's footage has aged out.
TEST_CASE("gpu: auto moves to the NVIDIA GPU a game renders on at once, and back after the hold" *
          doctest::test_suite("gpu")) {
    SetAmfAdapterCaps(AllAmdH264Caps());
    const auto adapters = EnumerateAdapters(nullptr);
    const auto amd = PickEncodeAdapter(adapters, "amd", EncoderProbeCapsSnapshot());
    const auto nvidia = PickEncodeAdapter(adapters, "nvidia", {});
    if (!amd || amd->backend != EncoderBackend::Amf || !nvidia || nvidia->backend != EncoderBackend::Nvenc) {
        MESSAGE("needs both an AMD and an NVIDIA GPU: skipped");
        return;
    }
    EncoderOptions opts;
    opts.adapter = "auto";
    PipelineRig rig(L"game-gpu", opts);
    rig.ring.SetMaxAge(RingMaxAgeQpc(1.0));  // a 3 s hold
    rig.supervisor.SetAdapterResolver(
        [&](const LUID*, const LUID* game) -> std::optional<EncodeAdapter> {
            return game && SameLuid(*game, nvidia->luid) ? *nvidia : *amd;
        },
        60000ms);
    rig.Start();
    REQUIRE(WaitFor([&] { return rig.scene->opens.load() == 1; }, 5000ms));
    REQUIRE(rig.supervisor.CurrentEncodeAdapter().backend == EncoderBackend::Amf);

    // A game on the display's own GPU changes nothing.
    rig.supervisor.SetGameGpu(amd->luid);
    std::this_thread::sleep_for(1000ms);
    CHECK(rig.scene->opens.load() == 1);

    const auto set_at = std::chrono::steady_clock::now();
    rig.supervisor.SetGameGpu(nvidia->luid);
    REQUIRE(WaitFor([&] { return rig.supervisor.CurrentEncodeAdapter().backend == EncoderBackend::Nvenc; }, 5000ms));
    CHECK(std::chrono::steady_clock::now() - set_at < 3000ms);
    CHECK(WaitFor([&] { return rig.scene->opens.load() == 2; }, 2000ms));

    const auto cleared_at = std::chrono::steady_clock::now();
    rig.supervisor.SetGameGpu(std::nullopt);
    std::this_thread::sleep_for(1500ms);
    CHECK(rig.supervisor.CurrentEncodeAdapter().backend == EncoderBackend::Nvenc);
    CHECK(rig.Save(QpcNow()) == SaveOutcome::kSaved);  // the game's footage is still there
    REQUIRE(WaitFor([&] { return rig.supervisor.CurrentEncodeAdapter().backend == EncoderBackend::Amf; }, 6000ms));
    CHECK(std::chrono::steady_clock::now() - cleared_at >= 2500ms);
    CHECK(WaitFor([&] { return rig.scene->opens.load() == 3; }, 5000ms));  // the adapter shows before the open
    std::this_thread::sleep_for(500ms);
    CHECK(rig.scene->opens.load() == 3);  // and it stays there
}

// encode.adapter=amd end to end: the supervisor resolves the AMD adapter, opens the synthetic
// source's device on it, and AmfEncoder feeds the same ring and save path NVENC does.
TEST_CASE("gpu: encode.adapter=amd records through AMF and saves a clean constant-rate clip" *
          doctest::test_suite("gpu")) {
    bool any_amd = false;
    for (const auto& a : EnumerateAdapters(nullptr)) any_amd |= a.vendor_id == kVendorAmd && !a.software;
    if (!any_amd) {
        MESSAGE("no AMD adapter: skipped");
        return;
    }
    SetAmfAdapterCaps(AllAmdH264Caps());  // in-process: see gpu_encode_tests.cpp's AmdAdapter()
    EncoderOptions opts;
    opts.adapter = "amd";
    PipelineRig rig(L"amf-basic", opts);
    rig.Start();
    std::this_thread::sleep_for(3500ms);
    CHECK(rig.supervisor.CurrentEncodeAdapter().backend == EncoderBackend::Amf);

    REQUIRE(rig.Save(QpcNow()) == SaveOutcome::kSaved);
    const std::wstring file = rig.SavedPath();
    CheckCleanH264(file, 320, 180);
    const VideoFrames frames = ProbeVideoFrames(file);
    MESSAGE("frames " << frames.count << ", pts " << frames.first_pts_s << ".." << frames.last_pts_s);
    CHECK(frames.first_is_key);
    CHECK(frames.count >= 3 * kFps - 2);
    CHECK(frames.count <= 4 * kFps + 1);
    CHECK(frames.last_pts_s - frames.first_pts_s ==
          doctest::Approx(double(frames.count - 1) / kFps).epsilon(0.01));
    CHECK(rig.supervisor.RebuildCount() == 0);  // no encoder faults (a lagging AU would fault)
    SetAmfAdapterCaps({});
}

namespace {
// A hardware encoder that never opens: a broken driver, an exhausted NVENC session limit.
class UnopenableEncoder final : public IVideoEncoder {
public:
    explicit UnopenableEncoder(std::string code = {}) : code_(std::move(code)) {}
    bool Open(ID3D11Device*, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, const EncoderOptions&) override {
        FAIL("a hardware encoder must open non-fatally");
        return false;
    }
    bool TryOpen(ID3D11Device*, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, const EncoderOptions&) override {
        faulted_ = true;
        return false;
    }
    VideoCodec                  Codec() const override { return VideoCodec::H264; }
    const std::vector<uint8_t>& SequenceParams() const override { return none_; }
    bool                        RegisterSlot(ID3D11Texture2D*, uint32_t, uint32_t) override { return false; }
    AccessUnit EncodeSlot(uint32_t, uint32_t, uint32_t, uint64_t) override { return AccessUnit{.ok = false}; }
    void               UnlockLast() override {}
    bool               Faulted() const override { return faulted_; }
    const std::string& FaultReason() const override { return reason_; }
    std::string        FaultCode() const override { return code_; }
    void               Close() override {}

private:
    std::string          code_;
    bool                 faulted_ = false;
    std::string          reason_  = "injected: session limit";
    std::vector<uint8_t> none_;
};
}  // namespace

// The fallback that makes "works on every PC" true: a hardware encoder that won't open is replaced
// by x264 on the same capture device -- at startup at once, on a rebuild after
// kHwOpenFailuresBeforeCpu failed builds -- and the engine is told once, not on every rebuild.
TEST_CASE("gpu: a hardware encoder that won't open falls back to x264, once per fallback" *
          doctest::test_suite("gpu")) {
    PipelineRig rig(L"x264-fallback");
    std::atomic<int> fallbacks{0};
    rig.supervisor.SetEncoderFactory([](EncoderBackend b) -> std::unique_ptr<IVideoEncoder> {
        if (b == EncoderBackend::X264) return CreateVideoEncoder(b);
        return std::make_unique<UnopenableEncoder>();
    });
    rig.supervisor.SetEncoderFallbackCallback([&](const std::string& code) {
        CHECK(code.empty());  // a fault without a known cause: the generic notice
        ++fallbacks;
    });
    rig.Start();  // startup: falls back on the first failure instead of dying
    CHECK(rig.supervisor.CurrentEncodeAdapter().backend == EncoderBackend::X264);
    CHECK(fallbacks.load() == 1);
    std::this_thread::sleep_for(3500ms);
    REQUIRE(rig.Save(QpcNow()) == SaveOutcome::kSaved);
    CheckCleanH264(rig.SavedPath(), 320, 180);

    // A fault rebuild tries the GPU again first, fails kHwOpenFailuresBeforeCpu builds on the
    // backoff (1 + 2 + 4 s), then records on the CPU again without a second notice.
    const auto rebuilds = rig.supervisor.RebuildCount();
    rig.supervisor.TestInjectDeviceRemoved();
    REQUIRE(WaitFor([&] { return rig.supervisor.RebuildCount() > rebuilds; }, 15000ms));
    CHECK(rig.supervisor.CurrentEncodeAdapter().backend == EncoderBackend::X264);
    CHECK(fallbacks.load() == 1);
    std::this_thread::sleep_for(2500ms);
    REQUIRE(rig.Save(QpcNow()) == SaveOutcome::kSaved);
    CheckCleanH264(rig.SavedPath(), 320, 180);
}

// A GPU whose driver refuses it a session has no encoder: the notice says so, and a rebuild goes
// straight back to the CPU instead of retrying through the backoff.
TEST_CASE("gpu: a GPU without an encoder falls back to x264 at once and says why" * doctest::test_suite("gpu")) {
    EncoderOptions opts;
    opts.adapter = "nvidia";
    PipelineRig      rig(L"x264-no-encoder", opts);
    std::atomic<int> fallbacks{0};
    std::string      code_seen;
    rig.supervisor.SetEncoderFactory([](EncoderBackend b) -> std::unique_ptr<IVideoEncoder> {
        if (b == EncoderBackend::X264) return CreateVideoEncoder(b);
        return std::make_unique<UnopenableEncoder>(IVideoEncoder::kFaultNoEncoderOnGpu);
    });
    rig.supervisor.SetEncoderFallbackCallback([&](const std::string& code) {
        code_seen = code;
        ++fallbacks;
    });
    rig.Start();
    CHECK(rig.supervisor.CurrentEncodeAdapter().backend == EncoderBackend::X264);
    CHECK(IVideoEncoder::NoHardwareEncoder(code_seen));
    CHECK(rig.supervisor.CpuFallbackCode() == IVideoEncoder::kFaultNoEncoderOnGpu);

    const auto rebuilds = rig.supervisor.RebuildCount();
    const auto t0       = std::chrono::steady_clock::now();
    rig.supervisor.TestInjectDeviceRemoved();
    REQUIRE(WaitFor([&] { return rig.supervisor.RebuildCount() > rebuilds; }, 15000ms));
    CHECK(std::chrono::steady_clock::now() - t0 < 2500ms);  // one build, not 1 + 2 + 4 s of backoff
    CHECK(rig.supervisor.CurrentEncodeAdapter().backend == EncoderBackend::X264);
    CHECK(fallbacks.load() == 1);
}

namespace {
// A real encoder that notes the bitrate it was opened with.
class BitrateSpyEncoder final : public IVideoEncoder {
public:
    BitrateSpyEncoder(std::unique_ptr<IVideoEncoder> inner, std::atomic<uint32_t>& seen) : inner_(std::move(inner)), seen_(seen) {}
    bool Open(ID3D11Device* d, uint32_t w, uint32_t h, uint32_t fps, uint32_t kbps, uint32_t key, const EncoderOptions& o) override {
        seen_.store(kbps);
        return inner_->Open(d, w, h, fps, kbps, key, o);
    }
    bool TryOpen(ID3D11Device* d, uint32_t w, uint32_t h, uint32_t fps, uint32_t kbps, uint32_t key, const EncoderOptions& o) override {
        seen_.store(kbps);
        return inner_->TryOpen(d, w, h, fps, kbps, key, o);
    }
    VideoCodec                  Codec() const override { return inner_->Codec(); }
    VideoCodec                  CodecFor(VideoCodec c) const override { return inner_->CodecFor(c); }
    const std::vector<uint8_t>& SequenceParams() const override { return inner_->SequenceParams(); }
    bool RegisterSlot(ID3D11Texture2D* t, uint32_t w, uint32_t h) override { return inner_->RegisterSlot(t, w, h); }
    AccessUnit EncodeSlot(uint32_t a, uint32_t b, uint32_t c, uint64_t d) override { return inner_->EncodeSlot(a, b, c, d); }
    void               UnlockLast() override { inner_->UnlockLast(); }
    bool               Faulted() const override { return inner_->Faulted(); }
    const std::string& FaultReason() const override { return inner_->FaultReason(); }
    std::string        FaultCode() const override { return inner_->FaultCode(); }
    void               Close() override { inner_->Close(); }

private:
    std::unique_ptr<IVideoEncoder> inner_;
    std::atomic<uint32_t>&         seen_;
};
}  // namespace

namespace {
// A "hardware" encoder (x264 inside) that takes nothing over 256x256, as NVENC and AMF refuse a size
// outside their caps: fault code, limits, no session.
class SizeLimitedEncoder final : public IVideoEncoder {
public:
    explicit SizeLimitedEncoder(std::atomic<int>& refused) : inner_(CreateVideoEncoder(EncoderBackend::X264)), refused_(refused) {}
    bool Open(ID3D11Device*, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, const EncoderOptions&) override {
        FAIL("a hardware encoder must open non-fatally");
        return false;
    }
    bool TryOpen(ID3D11Device* d, uint32_t w, uint32_t h, uint32_t fps, uint32_t kbps, uint32_t key, const EncoderOptions& o) override {
        if (w > 256 || h > 256) {
            ++refused_;
            faulted_ = true;
            return false;
        }
        return inner_->TryOpen(d, w, h, fps, kbps, key, o);
    }
    VideoCodec                  Codec() const override { return inner_->Codec(); }
    VideoCodec                  CodecFor(VideoCodec) const override { return VideoCodec::H264; }
    const std::vector<uint8_t>& SequenceParams() const override { return inner_->SequenceParams(); }
    bool RegisterSlot(ID3D11Texture2D* t, uint32_t w, uint32_t h) override { return inner_->RegisterSlot(t, w, h); }
    AccessUnit EncodeSlot(uint32_t a, uint32_t b, uint32_t c, uint64_t d) override { return inner_->EncodeSlot(a, b, c, d); }
    void               UnlockLast() override { inner_->UnlockLast(); }
    bool               Faulted() const override { return faulted_ || inner_->Faulted(); }
    const std::string& FaultReason() const override { return faulted_ ? reason_ : inner_->FaultReason(); }
    std::string        FaultCode() const override { return faulted_ ? kFaultSizeOutOfRange : inner_->FaultCode(); }
    std::optional<SizeRange> SizeLimits() const override { return SizeRange{64, 64, 256, 256}; }
    void               Close() override { inner_->Close(); }

private:
    std::unique_ptr<IVideoEncoder> inner_;
    std::atomic<int>&              refused_;
    bool                           faulted_ = false;
    std::string                    reason_  = "injected: size outside the range";
};
}  // namespace

namespace {
// x264 (no live preset change: IVideoEncoder's kUnsupported default) that notes each preset it opens at.
class PresetSpyEncoder final : public IVideoEncoder {
public:
    PresetSpyEncoder(std::mutex& m, std::vector<std::string>& seen)
        : inner_(CreateVideoEncoder(EncoderBackend::X264)), m_(m), seen_(seen) {}
    bool Open(ID3D11Device* d, uint32_t w, uint32_t h, uint32_t fps, uint32_t kbps, uint32_t key, const EncoderOptions& o) override {
        Note(o);
        return inner_->Open(d, w, h, fps, kbps, key, o);
    }
    bool TryOpen(ID3D11Device* d, uint32_t w, uint32_t h, uint32_t fps, uint32_t kbps, uint32_t key, const EncoderOptions& o) override {
        Note(o);
        return inner_->TryOpen(d, w, h, fps, kbps, key, o);
    }
    VideoCodec                  Codec() const override { return inner_->Codec(); }
    VideoCodec                  CodecFor(VideoCodec) const override { return VideoCodec::H264; }
    const std::vector<uint8_t>& SequenceParams() const override { return inner_->SequenceParams(); }
    bool RegisterSlot(ID3D11Texture2D* t, uint32_t w, uint32_t h) override { return inner_->RegisterSlot(t, w, h); }
    AccessUnit EncodeSlot(uint32_t a, uint32_t b, uint32_t c, uint64_t d) override { return inner_->EncodeSlot(a, b, c, d); }
    void               UnlockLast() override { inner_->UnlockLast(); }
    bool               Faulted() const override { return inner_->Faulted(); }
    const std::string& FaultReason() const override { return inner_->FaultReason(); }
    std::string        FaultCode() const override { return inner_->FaultCode(); }
    void               Close() override { inner_->Close(); }

private:
    void Note(const EncoderOptions& o) {
        std::lock_guard<std::mutex> lock(m_);
        seen_.push_back(o.preset);
    }
    std::unique_ptr<IVideoEncoder> inner_;
    std::mutex&                    m_;
    std::vector<std::string>&      seen_;
};
}  // namespace

// AMF, Quick Sync and x264 can't change the preset on an open encoder: a Save (or Auto's step) must
// reopen it at once, not wait for some later rebuild.
TEST_CASE("gpu: an encoder that can't change its preset live is reopened at the new one" * doctest::test_suite("gpu")) {
    std::mutex               m;
    std::vector<std::string> opened;
    const auto               opens = [&] {
        std::lock_guard<std::mutex> lock(m);
        return opened;
    };
    EncoderOptions opts;
    opts.preset = "p6";
    PipelineRig rig(L"preset-reopen", opts);
    rig.supervisor.SetEncoderFactory([&](EncoderBackend) -> std::unique_ptr<IVideoEncoder> {
        return std::make_unique<PresetSpyEncoder>(m, opened);
    });
    rig.Start();
    std::this_thread::sleep_for(1000ms);
    REQUIRE(opens() == std::vector<std::string>{"p6"});
    const uint64_t rebuilds = rig.supervisor.RebuildCount();

    PipelineSupervisor::SupervisorReconfigParams req;
    req.tier                = ApplyTier::Free;
    req.encoder_opts        = opts;
    req.encoder_opts.preset = "p2";
    REQUIRE(rig.supervisor.RequestReconfigure(req));
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (opens().size() < 2 && std::chrono::steady_clock::now() < deadline) std::this_thread::sleep_for(20ms);
    CHECK(opens() == std::vector<std::string>{"p6", "p2"});
    CHECK(rig.supervisor.RebuildCount() == rebuilds);  // the encoder alone, not a fault rebuild

    // Applied once: no reopen loop, and the reopened encoder records.
    std::this_thread::sleep_for(3500ms);
    CHECK(opens().size() == 2);
    CHECK(rig.supervisor.RunningPreset() == 2);
    REQUIRE(rig.Save(QpcNow()) == SaveOutcome::kSaved);
}

namespace {
// The real encoder, made slow at p4 and slower: each of those frames takes `extra` more, past the
// 13.3 ms Auto allows at 60 fps (auto_preset.h). A GPU that can't keep up, without a game.
class SlowPresetEncoder final : public IVideoEncoder {
public:
    static constexpr int kFirstSlowPreset = 4;
    SlowPresetEncoder(std::unique_ptr<IVideoEncoder> inner, std::atomic<int>& live_changes, std::chrono::milliseconds extra)
        : inner_(std::move(inner)), live_changes_(live_changes), extra_(extra) {}
    bool Open(ID3D11Device* d, uint32_t w, uint32_t h, uint32_t fps, uint32_t kbps, uint32_t key, const EncoderOptions& o) override {
        preset_.store(PresetIndex(o.preset));
        return inner_->Open(d, w, h, fps, kbps, key, o);
    }
    bool TryOpen(ID3D11Device* d, uint32_t w, uint32_t h, uint32_t fps, uint32_t kbps, uint32_t key, const EncoderOptions& o) override {
        preset_.store(PresetIndex(o.preset));
        return inner_->TryOpen(d, w, h, fps, kbps, key, o);
    }
    PresetChange SetPreset(const std::string& preset) override {
        const PresetChange r = inner_->SetPreset(preset);
        if (r == PresetChange::kApplied) preset_.store(PresetIndex(preset)), ++live_changes_;
        return r;
    }
    AccessUnit EncodeSlot(uint32_t a, uint32_t b, uint32_t c, uint64_t d) override {
        if (preset_.load() >= kFirstSlowPreset) std::this_thread::sleep_for(extra_);
        return inner_->EncodeSlot(a, b, c, d);
    }
    VideoCodec                  Codec() const override { return inner_->Codec(); }
    VideoCodec                  CodecFor(VideoCodec c) const override { return inner_->CodecFor(c); }
    const std::vector<uint8_t>& SequenceParams() const override { return inner_->SequenceParams(); }
    bool RegisterSlot(ID3D11Texture2D* t, uint32_t w, uint32_t h) override { return inner_->RegisterSlot(t, w, h); }
    void               UnlockLast() override { inner_->UnlockLast(); }
    bool               Faulted() const override { return inner_->Faulted(); }
    const std::string& FaultReason() const override { return inner_->FaultReason(); }
    std::string        FaultCode() const override { return inner_->FaultCode(); }
    void               Close() override { inner_->Close(); }

private:
    std::unique_ptr<IVideoEncoder> inner_;
    std::atomic<int>&              live_changes_;
    const std::chrono::milliseconds extra_;
    std::atomic<int>               preset_{0};
};

// get_status's preset_slow condition, or nullptr.
const JsonValue* PresetSlowCondition(const JsonValue& status) {
    const JsonValue* list = status.Find("conditions");
    if (!list || list->type != JsonValue::Type::Array) return nullptr;
    for (const JsonValue& c : list->arr)
        if (const JsonValue* kind = c.Find("kind"); kind && kind->str == "preset_slow") return &c;
    return nullptr;
}
}  // namespace

// The "can't keep up" path end to end on a real GPU encoder: an explicit preset the encoder can't
// keep up with shows preset_slow in get_status; Use Auto (encode.preset "auto", applied live) clears
// it, Auto steps one preset faster without a rebuild and holds there, and a save across it is clean.
TEST_CASE("gpu: a slow preset is reported, and Auto steps it faster live" * doctest::test_suite("gpu")) {
    EncoderBackend want = EncoderBackend::Nvenc;
    EncoderOptions opts;
    std::chrono::milliseconds extra = 15ms;
    SUBCASE("nvidia") { opts.adapter = "nvidia"; }
    SUBCASE("amd") {
        SetAmfAdapterCaps(AllAmdH264Caps());  // in-process: see gpu_encode_tests.cpp's AmdAdapter()
        opts.adapter = "amd";
        want = EncoderBackend::Amf;
        extra = 40ms;  // too slow for even half the frames
    }
    opts.preset = "p6";
    std::atomic<int> live_changes{0};
    PipelineRig rig(L"preset-slow-auto", opts);
    BufferController controller(&rig.supervisor);
    rig.ctx.controller = &controller;
    rig.supervisor.SetEncoderFactory([&](EncoderBackend b) -> std::unique_ptr<IVideoEncoder> {
        return std::make_unique<SlowPresetEncoder>(CreateVideoEncoder(b), live_changes, extra);
    });
    rig.Start();
    if (rig.supervisor.CurrentEncodeAdapter().backend != want) {
        MESSAGE("no " << opts.adapter << " hardware encoder here: skipped");
        return;
    }
    Config cfg{};
    cfg.capture_framerate   = kFps;
    cfg.encode_bitrate_kbps = kBitrateKbps;
    cfg.encode_keyframe_sec = kKeyframeSec;
    cfg.encode_preset       = "p6";
    auto status = [&] {
        JsonValue req = JsonValue::MakeObject();
        req.Set("type", JsonValue::MakeStr("get_status"));
        StdoutSilencer quiet;
        return HandlePipeRequest(req, cfg, rig.supervisor, controller, rig.ctx);
    };

    // An explicit p6: two over-budget windows (6 s each) and it is reported, with nothing stepped.
    REQUIRE(WaitFor([&] { return rig.supervisor.PresetOverloaded(); }, 30s));
    CHECK(rig.supervisor.RunningPreset() == 6);
    {
        const JsonValue s = status();
        const JsonValue* slow = PresetSlowCondition(s);
        REQUIRE(slow);
        const JsonValue* preset = slow->Find("preset");
        REQUIRE(preset);
        CHECK(preset->str == "p6");
    }

    // Use Auto: a Free-tier apply. Auto starts at p4, still slow here, so it steps to p3.
    const uint64_t rebuilds = rig.supervisor.RebuildCount();
    JsonValue patch = JsonValue::MakeObject();
    patch.Set("encode.preset", JsonValue::MakeStr("auto"));
    const LiveApplyResult res = ApplyLiveConfig(cfg, patch, rig.supervisor, controller, rig.ctx, rig.ring);
    REQUIRE(res.ok);
    CHECK(res.tier == ApplyTier::Free);
    CHECK(rig.supervisor.PresetAuto());
    CHECK_FALSE(PresetSlowCondition(status()));  // Auto is the fix, never the condition
    REQUIRE(WaitFor([&] { return rig.supervisor.RunningPreset() == 3; }, 40s));
    CHECK(rig.supervisor.RebuildCount() == rebuilds);
    // Each change (p6 -> p4 -> p3) either applied live or reopened the encoder alone.
    MESSAGE(live_changes.load() << " of 2 preset changes applied live");
    const char* codec = rig.supervisor.CurrentParams().codec == VideoCodec::AV1 ? "av1" : "h264";
    // The 3 s buffer still holds p4's last frames: the save spans the step.
    std::this_thread::sleep_for(1500ms);
    REQUIRE(rig.Save(QpcNow()) == SaveOutcome::kSaved);
    CheckCleanVideo(rig.SavedPath(), 320, 180, codec);

    // p3 keeps up: two more windows and Auto holds it, nothing reported.
    std::this_thread::sleep_for(13s);
    CHECK(rig.supervisor.RunningPreset() == 3);
    CHECK_FALSE(rig.supervisor.PresetOverloaded());
    CHECK_FALSE(PresetSlowCondition(status()));
    CHECK(rig.supervisor.RebuildCount() == rebuilds);
}

// H.264 past 4096 wide, or a tiny window: the GPU encoder is opened again at the size scaled into
// its range, not swapped for x264.
TEST_CASE("gpu: a size the hardware encoder refuses is scaled into its range, not sent to the CPU" *
          doctest::test_suite("gpu")) {
    std::atomic<int> refused{0};
    std::atomic<int> fallbacks{0};
    PipelineRig rig(L"size-refit");
    rig.supervisor.SetEncoderFactory([&](EncoderBackend b) -> std::unique_ptr<IVideoEncoder> {
        if (b == EncoderBackend::X264) return CreateVideoEncoder(b);
        return std::make_unique<SizeLimitedEncoder>(refused);
    });
    rig.supervisor.SetEncoderFallbackCallback([&](const std::string&) { ++fallbacks; });
    rig.Start();
    if (rig.supervisor.CurrentEncodeAdapter().backend == EncoderBackend::X264 && refused.load() == 0) {
        MESSAGE("no hardware encoder picked on this PC: skipped");
        return;
    }
    CHECK(refused.load() == 1);
    CHECK(fallbacks.load() == 0);
    CHECK(rig.supervisor.CurrentEncodeAdapter().backend != EncoderBackend::X264);
    std::this_thread::sleep_for(3500ms);
    REQUIRE(rig.Save(QpcNow()) == SaveOutcome::kSaved);
    CheckCleanH264(rig.SavedPath(), 256, 144);  // 320x180 scaled until its long side fits
}

// A preset derived for AV1 on NVIDIA, which won't open: x264 records H.264 at H.264's share, and a
// Custom bitrate stays the user's number.
TEST_CASE("gpu: a fallback that changes the codec opens at that codec's preset bitrate" * doctest::test_suite("gpu")) {
    EncoderOptions opts;
    opts.codec = VideoCodec::AV1;
    uint32_t expect = 0;
    SUBCASE("preset") {
        opts.preset_bitrate_codec = VideoCodec::AV1;
        expect = BitrateForOpenedCodec(kBitrateKbps, VideoCodec::AV1, VideoCodec::H264);
        CHECK(expect > kBitrateKbps);
    }
    SUBCASE("custom") { expect = kBitrateKbps; }
    std::atomic<uint32_t> x264_kbps{0};  // before the rig: its watchdog reads it through the factory
    PipelineRig rig(L"fallback-bitrate", opts);
    rig.supervisor.SetEncoderFactory([&](EncoderBackend b) -> std::unique_ptr<IVideoEncoder> {
        if (b == EncoderBackend::X264) return std::make_unique<BitrateSpyEncoder>(CreateVideoEncoder(b), x264_kbps);
        return std::make_unique<UnopenableEncoder>();
    });
    rig.Start();
    CHECK(rig.supervisor.CurrentEncodeAdapter().backend == EncoderBackend::X264);
    CHECK(x264_kbps.load() == expect);
}

// A driver at NVENC API 11.x with AV1 asked for: the preset was sized for the H.264 it records, and
// the 11.1 copy opens at that bitrate, not AV1's smaller share.
TEST_CASE("gpu: NVENC through API 11.1 opens at H.264's preset bitrate when AV1 is asked for" *
          doctest::test_suite("gpu")) {
    NvencApiCapForTest cap(kNvencApi11_1);
    EncoderOptions     opts;
    opts.adapter              = "nvidia";
    opts.codec                = VideoCodec::AV1;
    opts.preset_bitrate_codec = VideoCodec::H264;  // RecordedCodec: the probe lists no AV1 there
    std::atomic<uint32_t> nvenc_kbps{0};
    PipelineRig rig(L"nvenc-api11-bitrate", opts);
    rig.supervisor.SetEncoderFactory([&](EncoderBackend b) -> std::unique_ptr<IVideoEncoder> {
        if (b == EncoderBackend::Nvenc) return std::make_unique<BitrateSpyEncoder>(CreateVideoEncoder(b), nvenc_kbps);
        return CreateVideoEncoder(b);
    });
    rig.Start();
    REQUIRE(rig.supervisor.CurrentEncodeAdapter().backend == EncoderBackend::Nvenc);
    CHECK(rig.supervisor.CurrentParams().codec == VideoCodec::H264);
    CHECK(nvenc_kbps.load() == kBitrateKbps);
}

// Mid driver install: NVIDIA is listed but can't encode. Stays on a working AMD, not x264.
TEST_CASE("gpu: a return to a GPU that can't encode yet goes back to the adapter that worked" *
          doctest::test_suite("gpu")) {
    SetAmfAdapterCaps(AllAmdH264Caps());
    const auto adapters = EnumerateAdapters(nullptr);
    const auto amd = PickEncodeAdapter(adapters, "amd", EncoderProbeCapsSnapshot());
    const auto nvidia = PickEncodeAdapter(adapters, "nvidia", {});
    if (!amd || amd->backend != EncoderBackend::Amf || !nvidia || nvidia->backend != EncoderBackend::Nvenc) {
        MESSAGE("needs both an AMD and an NVIDIA GPU: skipped");
        return;
    }
    EncoderOptions opts;
    opts.adapter = "auto";
    // Declared before the rig: its destructor joins the watchdog that calls the lambdas reading them.
    std::atomic<bool> nvidia_listed{false}, nvenc_refuses{true};
    std::atomic<int> fallbacks{0};
    PipelineRig rig(L"adapter-return-refused", opts);
    rig.supervisor.SetAdapterResolver(
        [&](const LUID*, const LUID*) -> std::optional<EncodeAdapter> { return nvidia_listed.load() ? *nvidia : *amd; }, 200ms);
    rig.supervisor.SetEncoderFactory([&](EncoderBackend b) -> std::unique_ptr<IVideoEncoder> {
        if (b == EncoderBackend::Nvenc && nvenc_refuses.load()) return std::make_unique<UnopenableEncoder>();
        return CreateVideoEncoder(b);
    });
    rig.supervisor.SetEncoderFallbackCallback([&](const std::string&) { ++fallbacks; });
    rig.Start();
    REQUIRE(WaitFor([&] { return rig.scene->opens.load() == 1; }, 5000ms));

    nvidia_listed.store(true);
    // The try on NVIDIA, then straight back on AMD, with no backoff through a recording gap.
    REQUIRE(WaitFor([&] { return rig.scene->opens.load() == 3; }, 5000ms));
    std::this_thread::sleep_for(2000ms);
    CHECK(rig.supervisor.CurrentEncodeAdapter().backend == EncoderBackend::Amf);
    CHECK(rig.scene->opens.load() == 3);  // the next try waits: each one cuts the ring
    CHECK(fallbacks.load() == 0);
    CHECK(rig.Save(QpcNow()) == SaveOutcome::kSaved);

    // Once it can encode, a later check moves there.
    nvenc_refuses.store(false);
    CHECK(WaitFor([&] { return rig.supervisor.CurrentEncodeAdapter().backend == EncoderBackend::Nvenc; }, 8000ms));
    CHECK(fallbacks.load() == 0);
}

// Auto's pick (the display's GPU, AMD here) won't open its encoder: it records on the other GPU's
// hardware encoder, not x264, and a later rebuild goes straight there instead of retrying it.
TEST_CASE("gpu: auto records on the other GPU when the display GPU's encoder won't open" *
          doctest::test_suite("gpu")) {
    SetAmfAdapterCaps(AllAmdH264Caps());
    const auto adapters = EnumerateAdapters(nullptr);
    const auto amd = PickEncodeAdapter(adapters, "amd", EncoderProbeCapsSnapshot());
    const auto nvidia = PickEncodeAdapter(adapters, "nvidia", {});
    if (!amd || amd->backend != EncoderBackend::Amf || !nvidia || nvidia->backend != EncoderBackend::Nvenc) {
        MESSAGE("needs both an AMD and an NVIDIA GPU: skipped");
        return;
    }
    EncoderOptions opts;
    opts.adapter = "auto";
    // Declared before the rig: its destructor joins the watchdog that calls the lambdas reading them.
    std::atomic<int> fallbacks{0}, amf_tries{0};
    PipelineRig rig(L"adapter-other-gpu", opts);
    // No return check during the test: it would try AMD again on purpose.
    rig.supervisor.SetAdapterResolver(
        [&](const LUID* exclude, const LUID*) -> std::optional<EncodeAdapter> {
            return exclude && SameLuid(*exclude, amd->luid) ? *nvidia : *amd;
        },
        600000ms);
    rig.supervisor.SetEncoderFactory([&](EncoderBackend b) -> std::unique_ptr<IVideoEncoder> {
        if (b == EncoderBackend::Amf) {
            ++amf_tries;
            return std::make_unique<UnopenableEncoder>();
        }
        return CreateVideoEncoder(b);
    });
    rig.supervisor.SetEncoderFallbackCallback([&](const std::string&) { ++fallbacks; });
    rig.Start();
    REQUIRE(WaitFor([&] { return rig.supervisor.CurrentEncodeAdapter().backend == EncoderBackend::Nvenc; }, 5000ms));
    CHECK(SameLuid(rig.supervisor.CurrentEncodeAdapter().luid, nvidia->luid));
    CHECK(amf_tries.load() == 1);
    CHECK(fallbacks.load() == 0);
    std::this_thread::sleep_for(2000ms);
    CHECK(rig.Save(QpcNow()) == SaveOutcome::kSaved);

    PipelineSupervisor::SupervisorReconfigParams req;
    req.tier         = ApplyTier::Rebuild;
    req.fps          = kFps;
    req.bitrate_kbps = kBitrateKbps;
    req.keyframe_sec = kKeyframeSec;
    req.encoder_opts = opts;
    const int opens = rig.scene->opens.load();  // the AMD try and the NVIDIA one
    REQUIRE(rig.supervisor.RequestReconfigure(req));
    CHECK(rig.scene->opens.load() == opens + 1);
    CHECK(rig.supervisor.CurrentEncodeAdapter().backend == EncoderBackend::Nvenc);
    CHECK(amf_tries.load() == 1);
    CHECK(fallbacks.load() == 0);
}

// Auto on the NVIDIA GPU, whose driver is below every NVENC API: AMD records, and the return check
// never tears it down to try NVENC again (the driver won't change until an update and a restart).
TEST_CASE("gpu: auto never returns to an NVIDIA GPU whose driver is too old" * doctest::test_suite("gpu")) {
    SetAmfAdapterCaps(AllAmdH264Caps());
    const auto adapters = EnumerateAdapters(nullptr);
    const auto amd = PickEncodeAdapter(adapters, "amd", EncoderProbeCapsSnapshot());
    const auto nvidia = PickEncodeAdapter(adapters, "nvidia", {});
    if (!amd || amd->backend != EncoderBackend::Amf || !nvidia || nvidia->backend != EncoderBackend::Nvenc) {
        MESSAGE("needs both an AMD and an NVIDIA GPU: skipped");
        return;
    }
    EncoderOptions opts;
    opts.adapter = "auto";
    // Declared before the rig: its destructor joins the watchdog that calls the lambdas reading them.
    std::atomic<int> fallbacks{0}, nvenc_tries{0};
    PipelineRig rig(L"adapter-driver-too-old", opts);
    rig.supervisor.SetAdapterResolver(
        [&](const LUID* exclude, const LUID*) -> std::optional<EncodeAdapter> {
            return exclude && SameLuid(*exclude, nvidia->luid) ? *amd : *nvidia;
        },
        200ms);
    rig.supervisor.SetEncoderFactory([&](EncoderBackend b) -> std::unique_ptr<IVideoEncoder> {
        if (b == EncoderBackend::Nvenc) {
            ++nvenc_tries;
            return std::make_unique<UnopenableEncoder>(IVideoEncoder::kFaultDriverTooOld);
        }
        return CreateVideoEncoder(b);
    });
    rig.supervisor.SetEncoderFallbackCallback([&](const std::string&) { ++fallbacks; });
    rig.Start();
    REQUIRE(WaitFor([&] { return rig.supervisor.CurrentEncodeAdapter().backend == EncoderBackend::Amf; }, 5000ms));
    const int opens = rig.scene->opens.load();
    std::this_thread::sleep_for(2500ms);  // a dozen return checks
    CHECK(rig.scene->opens.load() == opens);
    CHECK(rig.supervisor.CurrentEncodeAdapter().backend == EncoderBackend::Amf);
    CHECK(nvenc_tries.load() == 1);
    CHECK(fallbacks.load() == 0);
    CHECK(rig.Save(QpcNow()) == SaveOutcome::kSaved);
}

TEST_CASE("gpu: capture.resolution through AMF encodes the scaled frame" * doctest::test_suite("gpu")) {
    bool any_amd = false;
    for (const auto& a : EnumerateAdapters(nullptr)) any_amd |= a.vendor_id == kVendorAmd && !a.software;
    if (!any_amd) {
        MESSAGE("no AMD adapter: skipped");
        return;
    }
    SetAmfAdapterCaps(AllAmdH264Caps());
    EncoderOptions opts;
    opts.adapter = "amd";
    PipelineRig rig(L"amf-scaled", opts);
    rig.scene->width.store(2560);
    rig.scene->height.store(1600);
    rig.scene->flash_start_qpc.store(1);
    rig.scene->flash_end_qpc.store(INT64_MAX);
    UseFreshSlotMarker(*rig.scene);
    rig.supervisor.SetCaptureResolution("1080p");
    rig.Start();
    std::this_thread::sleep_for(2500ms);
    CHECK(rig.supervisor.CurrentEncodeAdapter().backend == EncoderBackend::Amf);

    REQUIRE(rig.Save(QpcNow()) == SaveOutcome::kSaved);
    const std::wstring file = rig.SavedPath();
    CheckCleanH264(file, 1728, 1080);
    const VideoBgra video = DecodeVideoBgra(file, 8);
    REQUIRE(video.FrameCount() == 8);
    CheckAllWhite(video);
    CHECK(rig.supervisor.RebuildCount() == 0);
    SetAmfAdapterCaps({});
}

TEST_CASE("gpu: a real frame-pool recreate failure rebuilds once and saves keep working" *
          doctest::test_suite("gpu")) {
    struct State {
        std::atomic<bool> resize{false};
        std::atomic<int> opens{0}, failures{0};
    };
    // Schedule a stable resize without desktop motion. Open, slots, the frame pool, exception
    // handling, teardown and rebuilt capture are all real; only the resize notification is fake.
    class ResizeCapture : public Capture {
    public:
        explicit ResizeCapture(std::shared_ptr<State> state) : state_(std::move(state)) {
            if (state_->opens.fetch_add(1) == 0) TestFailNextFramePoolRecreate();
        }
        bool SizeChanged() const override { return state_->resize.load(); }
        uint32_t PendingWidth() const override { return 640; }
        uint32_t PendingHeight() const override { return 360; }
        uint32_t PendingRevision() const override { return 1; }
        bool Recreate(uint32_t w, uint32_t h) override {
            const bool ok = Capture::Recreate(w, h);
            if (!ok) state_->failures.fetch_add(1);
            state_->resize.store(false);
            return ok;
        }
    private:
        std::shared_ptr<State> state_;
    };
    auto state = std::make_shared<State>();
    PipelineRig rig(L"frame-pool-failure");
    rig.supervisor.SetCaptureFactory([state] { return std::make_unique<ResizeCapture>(state); });
    rig.Start();
    REQUIRE(WaitFor([&] { return rig.supervisor.CurrentTicksSubmitted() >= kFps; }, 10000ms));
    const auto before = rig.supervisor.CurrentParams();
    state->resize.store(true);
    REQUIRE(WaitFor([&] { return rig.supervisor.RebuildCount() == 1; }, 10000ms));
    CHECK(state->failures.load() == 1);
    CHECK(state->opens.load() == 2);
    CHECK(rig.supervisor.ResolutionChangeCount() == 0);
    CHECK(rig.ring.BarrierCount() == 1);
    REQUIRE(WaitFor([&] { return rig.supervisor.CurrentTicksSubmitted() >= 2 * kFps; }, 10000ms));
    REQUIRE(rig.Save(QpcNow()) == SaveOutcome::kSaved);
    CheckCleanH264(rig.SavedPath(), before.width, before.height);
    const auto frames = ProbeVideoFrames(rig.SavedPath());
    CHECK(frames.first_is_key);
    CHECK(frames.count >= kFps);
    CHECK(frames.count <= 5 * kFps / 2);  // the save cannot reach across the rebuild barrier
    CHECK(rig.supervisor.RebuildCount() == 1);
}

namespace {
// x264 inside, faulting after a few frames and leaving its session leaked on Close, as AmfEncoder does
// when a frame never comes back from a hung GPU.
class LeakingEncoder : public IVideoEncoder {
public:
    // With `hold_close`, Close blocks while it is true (a driver stuck on a hung GPU) and leaks nothing.
    explicit LeakingEncoder(bool hangs, const std::atomic<bool>* hold_close = nullptr)
        : inner_(CreateVideoEncoder(EncoderBackend::X264)), hangs_(hangs), hold_close_(hold_close) {}
    bool Open(ID3D11Device* d, uint32_t w, uint32_t h, uint32_t fps, uint32_t kbps, uint32_t key, const EncoderOptions& o) override {
        return opened_ = inner_->Open(d, w, h, fps, kbps, key, o);
    }
    bool TryOpen(ID3D11Device* d, uint32_t w, uint32_t h, uint32_t fps, uint32_t kbps, uint32_t key, const EncoderOptions& o) override {
        return opened_ = inner_->TryOpen(d, w, h, fps, kbps, key, o);
    }
    VideoCodec                  Codec() const override { return inner_->Codec(); }
    VideoCodec                  CodecFor(VideoCodec) const override { return VideoCodec::H264; }
    const std::vector<uint8_t>& SequenceParams() const override { return inner_->SequenceParams(); }
    bool RegisterSlot(ID3D11Texture2D* t, uint32_t w, uint32_t h) override { return inner_->RegisterSlot(t, w, h); }
    AccessUnit EncodeSlot(uint32_t a, uint32_t b, uint32_t c, uint64_t d) override {
        if (hangs_ && ++frames_ > 10) {
            faulted_ = true;
            return AccessUnit{.ok = false};
        }
        return inner_->EncodeSlot(a, b, c, d);
    }
    void               UnlockLast() override { inner_->UnlockLast(); }
    bool               Faulted() const override { return faulted_ || inner_->Faulted(); }
    const std::string& FaultReason() const override { return reason_; }
    std::string        FaultCode() const override {
        return hold_close_ ? "QueryOutput returned no frame within the timeout" : "injected hang";
    }
    void               Close() override {
        while (hold_close_ && hangs_ && opened_ && hold_close_->load()) Sleep(10);
        if (opened_ && !hold_close_) NoteEncoderLeaked();
        opened_ = false;
        inner_->Close();
    }

private:
    std::unique_ptr<IVideoEncoder> inner_;
    bool                           hangs_;
    bool                           opened_ = false;
    uint32_t                       frames_ = 0;
    std::atomic<bool>              faulted_{false};
    std::string                    reason_ = "injected: no frame within the timeout";
    const std::atomic<bool>*       hold_close_;
};

class RefusingEncoder final : public LeakingEncoder {
public:
    RefusingEncoder() : LeakingEncoder(false) {}
    bool Open(ID3D11Device*, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, const EncoderOptions&) override { return false; }
    bool TryOpen(ID3D11Device*, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, const EncoderOptions&) override { return false; }
};
}  // namespace

// The outage is there from the fault, so also while closing the hung encoder blocks, and lasts over
// rebuilds that fail until one succeeds or recording is switched off.
TEST_CASE("gpu: an outage runs from the fault, before the encoder closes, until recording is back" *
          doctest::test_suite("gpu")) {
    bool disarm = false;
    SUBCASE("a rebuild succeeds") {}
    SUBCASE("recording is switched off") { disarm = true; }

    // Declared before the rig: its destructor joins the watchdog that calls the lambdas reading them.
    std::atomic<bool>     hold{true}, refuse{true};
    std::atomic<uint32_t> made{0}, refused{0}, changes{0};
    PipelineRig rig(L"outage");
    rig.supervisor.SetOutageCallback([&] { ++changes; });
    rig.supervisor.SetEncoderFactory([&](EncoderBackend) -> std::unique_ptr<IVideoEncoder> {
        if (made > 0 && refuse) {
            ++refused;
            return std::make_unique<RefusingEncoder>();
        }
        return std::make_unique<LeakingEncoder>(++made == 1, &hold);
    });
    CHECK_FALSE(rig.supervisor.CurrentOutage());
    rig.Start();
    const bool began = WaitFor([&] { return rig.supervisor.CurrentOutage().has_value(); }, 10000ms);
    Sleep(300);
    const auto closing = rig.supervisor.CurrentOutage();
    CHECK(made.load() == 1);
    CHECK(refused.load() == 0);  // still closing the first one
    CHECK_FALSE(rig.supervisor.ShownOutage());  // too short to tell anyone
    CHECK(changes.load() == 1);
    hold = false;  // before any REQUIRE: the rig's destructor waits for Close
    REQUIRE(began);
    REQUIRE(closing);
    CHECK(closing->gpu);

    REQUIRE(WaitFor([&] { return refused.load() > 0; }, 10000ms));
    const auto failing = rig.supervisor.CurrentOutage();
    REQUIRE(failing);
    CHECK(failing->since == closing->since);  // one outage, not one per attempt
    CHECK(changes.load() == 1);
    if (disarm) {
        rig.supervisor.SetArmed(false);
        CHECK_FALSE(rig.supervisor.CurrentOutage());  // at once, whatever the watchdog is doing
        refuse = false;
    } else {
        refuse = false;
        REQUIRE(WaitFor([&] { return !rig.supervisor.CurrentOutage(); }, 20000ms));
        CHECK(made.load() == 2);
    }
    CHECK(WaitFor([&] { return changes.load() == 2; }, 20000ms));
    rig.supervisor.Stop();
    CHECK_FALSE(rig.supervisor.CurrentOutage());
}

// An encoder can fail before its device says it's gone (NVENC's fault names no GPU), so a removal that
// comes while that encoder closes still makes the GPU the outage's cause.
TEST_CASE("gpu: a device removed while the faulted encoder closes makes the GPU the outage's cause" *
          doctest::test_suite("gpu")) {
    bool removed = true;
    SUBCASE("the device is removed") {}
    SUBCASE("only the capture item closes") { removed = false; }

    class UnnamedFaultEncoder final : public LeakingEncoder {
    public:
        using LeakingEncoder::LeakingEncoder;
        std::string FaultCode() const override { return "nvEncEncodePicture:20"; }
    };
    // Declared before the rig: its destructor joins the watchdog that calls the lambdas reading them.
    std::atomic<bool>              hold{true};
    std::atomic<uint32_t>          made{0}, refused{0};
    std::atomic<SyntheticCapture*> first{nullptr};
    PipelineRig rig(L"late-removal");
    rig.supervisor.SetCaptureFactory([&, s = rig.scene] {
        auto              capture = std::make_unique<SyntheticCapture>(s);
        SyntheticCapture* none    = nullptr;
        first.compare_exchange_strong(none, capture.get());
        return capture;
    });
    rig.supervisor.SetEncoderFactory([&](EncoderBackend) -> std::unique_ptr<IVideoEncoder> {
        if (++made == 1) return std::make_unique<UnnamedFaultEncoder>(true, &hold);
        ++refused;
        return std::make_unique<RefusingEncoder>();
    });
    rig.Start();
    const bool began = WaitFor([&] { return rig.supervisor.CurrentOutage().has_value(); }, 10000ms);
    Sleep(300);  // past the fault's own look at the device, into Close
    const auto closing = rig.supervisor.CurrentOutage();
    if (began) {  // the capture closes after the encoder, so it is still there
        if (removed) first.load()->TestInjectDeviceRemoved();
        else first.load()->TestInjectItemClosed();
    }
    hold = false;  // before any REQUIRE: the rig's destructor waits for Close
    REQUIRE(began);
    REQUIRE(closing);
    CHECK_FALSE(closing->gpu);

    REQUIRE(WaitFor([&] { return refused.load() > 0; }, 10000ms));
    const auto failing = rig.supervisor.CurrentOutage();
    REQUIRE(failing);
    CHECK(failing->since == closing->since);
    CHECK(failing->gpu == removed);
}

// A leak closes the hang gate: no encoder opens on that GPU until the test encode passes, and a
// failed one waits for the next on the schedule (5 s after the first failure). At
// kLeakedEncodersBeforeRestart leaks the restart is asked for only after a pass; never on Stop.
TEST_CASE("gpu: after a leak, nothing opens until a test encode passes; the restart waits for it" *
          doctest::test_suite("gpu")) {
    bool           restarts = false, same_encoder = true;
    EncoderOptions opts;
    SUBCASE("the restart starts, on Auto") { restarts = opts.preset_auto = true; }
    SUBCASE("the restart starts, on Auto with another encoder's preset") {
        restarts = opts.preset_auto = true;
        same_encoder = false;
    }
    SUBCASE("the restart can't start, on a picked preset") {}

    // The process-wide count (other tests may have leaked): one more leak reaches the threshold.
    while (EncodersLeaked() + 1 < PipelineSupervisor::kLeakedEncodersBeforeRestart) NoteEncoderLeaked();
    const uint32_t need = EncodersLeaked() + 1;
    // Declared before the rig: its destructor joins the watchdog that calls the lambdas reading them.
    std::atomic<uint32_t> made{0}, probes{0}, made_at_probe2{0}, calls{0}, probes_at_call{0}, leaked_arg{0};
    std::atomic<int>      strikes_arg{-1};
    std::string           preset_arg;  // written before `calls` counts it
    std::mutex            req_mutex;
    EncoderHealthRequest  probed;
    PipelineRig rig(L"encoder-leak-gate", opts);
    const auto picked = PickEncodeAdapter(EnumerateAdapters(nullptr), "auto", EncoderProbeCapsSnapshot());
    const std::string encoder = picked ? BackendName(picked->backend) : "";
    rig.supervisor.InheritAutoPreset("3 " + (same_encoder ? encoder : "other"));  // as after an earlier leak restart
    rig.supervisor.SetEncoderFactory([&](EncoderBackend) -> std::unique_ptr<IVideoEncoder> {
        return std::make_unique<LeakingEncoder>(++made == 1);  // the first one hangs
    });
    rig.supervisor.SetHealthProbe([&](const EncoderHealthRequest& req, WakeEvent*) {
        {
            std::lock_guard<std::mutex> lock(req_mutex);
            probed = req;
        }
        EncoderHealthResult r;
        if (++probes == 2) made_at_probe2 = made.load();
        r.verdict = probes.load() == 1 ? HealthVerdict::kHung : HealthVerdict::kPassed;
        return r;
    });
    rig.supervisor.SetEncoderLeakCallback([&](uint32_t leaked, int strikes, const std::string& auto_preset) {
        if (calls.load() == 0) preset_arg = auto_preset;
        if (calls++ == 0) leaked_arg = leaked, strikes_arg = strikes, probes_at_call = probes.load();
        return restarts;
    });
    rig.Start();
    const EncodeAdapter adapter = rig.supervisor.CurrentEncodeAdapter();
    if (adapter.backend == EncoderBackend::X264) {
        MESSAGE("no hardware encode adapter (x264 never leaks): skipped");
        return;
    }
    REQUIRE(WaitFor([&] { return probes.load() == 1; }, 10000ms));
    CHECK(rig.supervisor.HangGated());
    REQUIRE(WaitFor([&] { return probes.load() == 2; }, 10000ms));
    CHECK(made_at_probe2.load() == 1);  // nothing opened while the gate was closed
    {
        std::lock_guard<std::mutex> lock(req_mutex);
        CHECK(probed.backend == adapter.backend);
        CHECK(SameLuid(probed.luid, adapter.luid));
        CHECK(probed.width > 0);
        CHECK(probed.fps > 0);
    }
    REQUIRE(WaitFor([&] { return calls.load() > 0; }, 5000ms));
    CHECK(probes_at_call.load() == 2);  // after the pass, not at the leak
    CHECK(leaked_arg.load() == need);
    CHECK(strikes_arg.load() == 1);  // one failed probe: the successor continues from there
    CHECK(preset_arg == (!opts.preset_auto ? "" : (same_encoder ? "3 " : "4 ") + encoder));
    CHECK_FALSE(rig.supervisor.HangGated());
    if (restarts) {
        std::this_thread::sleep_for(1500ms);
        CHECK(made.load() == 1);  // the engine is exiting: no rebuild
    } else {
        REQUIRE(WaitFor([&] { return made.load() == 2 && !rig.supervisor.Rebuilding(); }, 10000ms));
        CHECK(rig.supervisor.CurrentEncodeAdapter().backend == adapter.backend);  // probes never reach x264
        std::this_thread::sleep_for(500ms);  // the healthy generation records
    }
    rig.supervisor.Stop();
    CHECK(calls.load() == 1);  // Stop's teardown (which leaks the healthy one) never asks
}

// The AMD driver was replaced under a running engine: this process still holds the old runtime, so
// the engine restarts instead of failing AMF opens and falling back to x264.
TEST_CASE("gpu: a replaced AMD runtime restarts the engine before AMF opens again" * doctest::test_suite("gpu")) {
    bool restarts = false;
    SUBCASE("the restart starts") { restarts = true; }
    SUBCASE("the restart can't start") {}

    auto gpu = PickEncodeAdapter(EnumerateAdapters(nullptr), "auto", EncoderProbeCapsSnapshot());
    if (!gpu || gpu->backend == EncoderBackend::X264) {
        MESSAGE("no hardware encode adapter: skipped");
        return;
    }
    gpu->backend = EncoderBackend::Amf;  // the encoder is a stand-in, so any GPU will do
    // Declared before the rig: its destructor joins the watchdog that calls the lambdas reading them.
    std::atomic<bool>     replaced{false};
    std::atomic<uint32_t> made{0}, calls{0}, fallbacks{0};
    PipelineRig rig(L"amf-runtime-replaced");
    rig.supervisor.SetAdapterResolver([&](const LUID*, const LUID*) -> std::optional<EncodeAdapter> { return *gpu; }, 500ms);
    rig.supervisor.SetEncoderFactory([&](EncoderBackend) -> std::unique_ptr<IVideoEncoder> {
        ++made;
        return std::make_unique<LeakingEncoder>(false);
    });
    rig.supervisor.SetEncoderFallbackCallback([&](const std::string&) { ++fallbacks; });
    // Losing the device leaks the stand-in encoder, as a real one does: the test encode passes first.
    rig.supervisor.SetHealthProbe([](const EncoderHealthRequest&, WakeEvent*) {
        EncoderHealthResult r;
        r.verdict = HealthVerdict::kPassed;
        return r;
    });
    rig.supervisor.SetRuntimeReplacedCheck([&] { return replaced.load(); });
    rig.supervisor.SetRuntimeReplacedCallback([&](int) {
        ++calls;
        return restarts;
    });
    rig.Start();
    REQUIRE(made.load() == 1);
    CHECK(calls.load() == 0);

    replaced = true;
    rig.supervisor.TestInjectDeviceRemoved();
    REQUIRE(WaitFor([&] { return calls.load() > 0; }, 10000ms));
    if (restarts) {
        std::this_thread::sleep_for(2500ms);
        CHECK(made.load() == 1);  // the engine is exiting: no rebuild
        CHECK_FALSE(rig.supervisor.CurrentOutage());
    } else {
        CHECK(WaitFor([&] { return made.load() == 2 && !rig.supervisor.Rebuilding(); }, 10000ms));
        CHECK(rig.supervisor.CurrentEncodeAdapter().backend == EncoderBackend::Amf);
    }
    rig.supervisor.Stop();
    CHECK(calls.load() == 1);
    CHECK(fallbacks.load() == 0);
}

// That restart costs the buffer, so a return to the AMD GPU asks for it only from the CPU.
TEST_CASE("gpu: a replaced AMD runtime doesn't restart an engine another GPU records for" * doctest::test_suite("gpu")) {
    EncoderBackend from = EncoderBackend::Nvenc;
    SUBCASE("another GPU records") {}
    SUBCASE("the CPU records") { from = EncoderBackend::X264; }

    auto gpu = PickEncodeAdapter(EnumerateAdapters(nullptr), "auto", EncoderProbeCapsSnapshot());
    if (!gpu || gpu->backend == EncoderBackend::X264) {
        MESSAGE("no hardware encode adapter: skipped");
        return;
    }
    std::atomic<bool>     amd_back{false};
    std::atomic<uint32_t> made{0}, calls{0};
    PipelineRig rig(L"amf-runtime-replaced-return");
    rig.supervisor.SetAdapterResolver(
        [&](const LUID*, const LUID*) -> std::optional<EncodeAdapter> {
            EncodeAdapter a = *gpu;
            a.backend       = amd_back.load() ? EncoderBackend::Amf : from;
            return a;
        },
        200ms);
    rig.supervisor.SetEncoderFactory([&](EncoderBackend) -> std::unique_ptr<IVideoEncoder> {
        ++made;
        return CreateVideoEncoder(EncoderBackend::X264);  // stands in for each
    });
    rig.supervisor.SetRuntimeReplacedCheck([] { return true; });
    rig.supervisor.SetRuntimeReplacedCallback([&](int) { return ++calls, true; });
    rig.Start();
    amd_back = true;
    if (from == EncoderBackend::X264) {
        CHECK(WaitFor([&] { return calls.load() == 1; }, 8000ms));
    } else {
        std::this_thread::sleep_for(2000ms);  // several return checks
        CHECK(calls.load() == 0);
        CHECK(rig.supervisor.CurrentEncodeAdapter().backend == from);
    }
    CHECK(made.load() == 1);
    rig.supervisor.Stop();
}

// A hung GPU can leave the system while its driver resets, so the build resolves to the CPU. The gate
// holds that build: a GPU that returns records again without x264 in between, one that stays away
// falls back after kMissingWait. Back later still, it is tested while the CPU goes on recording.
TEST_CASE("gpu: a GPU that disappears after a leak is waited for before the CPU takes over" *
          doctest::test_suite("gpu")) {
    bool returns = false;
    SUBCASE("it comes back") { returns = true; }
    SUBCASE("it comes back after the CPU took over") {}

    const auto adapters = EnumerateAdapters(nullptr);
    const auto gpu = PickEncodeAdapter(adapters, "auto", EncoderProbeCapsSnapshot());
    const auto cpu = PickEncodeAdapter(adapters, "cpu", {});
    if (!gpu || gpu->backend == EncoderBackend::X264 || !cpu) {
        MESSAGE("no hardware encode adapter: skipped");
        return;
    }
    // Declared before the rig: its destructor joins the watchdog that calls the lambdas reading them.
    std::atomic<bool>     gone{false}, probe_ends{false};
    std::atomic<uint32_t> hw_made{0}, cpu_made{0}, probes{0};
    PipelineRig rig(L"encoder-leak-gone");
    rig.supervisor.SetAdapterResolver(
        [&](const LUID*, const LUID*) -> std::optional<EncodeAdapter> { return gone.load() ? *cpu : *gpu; }, 500ms);
    rig.supervisor.SetEncoderFactory([&](EncoderBackend backend) -> std::unique_ptr<IVideoEncoder> {
        if (backend == EncoderBackend::X264) {
            ++cpu_made;
            return CreateVideoEncoder(backend);
        }
        const bool first = ++hw_made == 1;
        if (first) gone = true;  // by the time it has hung
        return std::make_unique<LeakingEncoder>(first);
    });
    rig.supervisor.SetHealthProbe([&](const EncoderHealthRequest&, WakeEvent* stop) {
        EncoderHealthResult r;
        r.verdict = HealthVerdict::kPassed;
        if (++probes == 1 && !returns) {  // hangs until the test lets it end
            r.verdict = HealthVerdict::kHung;
            while (!probe_ends.load())
                if (stop->Wait(20)) {
                    r.verdict = HealthVerdict::kStopped;
                    break;
                }
        }
        return r;
    });
    rig.Start();
    REQUIRE(WaitFor([&] { return rig.supervisor.HangGated(); }, 10000ms));
    Sleep(3000);  // several polls of a system without the GPU
    CHECK(cpu_made.load() == 0);
    CHECK(probes.load() == 0);
    if (returns) {
        gone = false;
        REQUIRE(WaitFor([&] { return hw_made.load() == 2 && !rig.supervisor.Rebuilding(); }, 15000ms));
        CHECK(probes.load() == 1);
        CHECK(cpu_made.load() == 0);
        CHECK(rig.supervisor.CurrentEncodeAdapter().backend == gpu->backend);
    } else {
        REQUIRE(WaitFor([&] { return cpu_made.load() == 1 && !rig.supervisor.Rebuilding(); }, 40000ms));
        CHECK(probes.load() == 0);
        CHECK(hw_made.load() == 1);
        CHECK(rig.supervisor.CurrentEncodeAdapter().backend == EncoderBackend::X264);
        CHECK(rig.supervisor.HangGated());
        gone = false;
        REQUIRE(WaitFor([&] { return probes.load() == 1; }, 10000ms));
        Sleep(1000);
        CHECK(cpu_made.load() == 1);  // never torn down for the test
        // The recording is still looked after while the test hangs.
        rig.supervisor.TestForceContentSize(1024, 576);
        CHECK(WaitFor([&] { return cpu_made.load() == 2 && !rig.supervisor.Rebuilding(); }, 5000ms));
        CHECK(probes.load() == 1);
        probe_ends = true;
        Sleep(1500);  // it failed: several rechecks pass before the next one is due
        CHECK_FALSE(rig.supervisor.Rebuilding());
        CHECK(hw_made.load() == 1);
        CHECK(cpu_made.load() == 2);
        // A rebuild for another reason, the GPU listed but untested: the CPU goes on.
        PipelineSupervisor::SupervisorReconfigParams req;
        req.tier         = ApplyTier::Rebuild;
        req.fps          = kFps;
        req.bitrate_kbps = kBitrateKbps;
        req.keyframe_sec = kKeyframeSec;
        REQUIRE(rig.supervisor.RequestReconfigure(req));
        REQUIRE(WaitFor([&] { return cpu_made.load() == 3 && !rig.supervisor.Rebuilding(); }, 2500ms));
        CHECK(probes.load() == 1);
        CHECK(hw_made.load() == 1);
        REQUIRE(WaitFor([&] { return hw_made.load() == 2 && !rig.supervisor.Rebuilding(); }, 15000ms));
        CHECK(probes.load() == 2);
        CHECK(cpu_made.load() == 3);
        CHECK(rig.supervisor.CurrentEncodeAdapter().backend == gpu->backend);
    }
    CHECK_FALSE(rig.supervisor.HangGated());
}

// Test encodes that keep losing the GPU reset it under the game: two, then the CPU records for good.
TEST_CASE("gpu: test encodes that lose the GPU stop, and the CPU records instead" * doctest::test_suite("gpu")) {
    std::atomic<uint32_t> hw_made{0}, cpu_made{0}, probes{0}, fallbacks{0}, restarts{0};
    const auto adapters = EnumerateAdapters(nullptr);
    const auto gpu = PickEncodeAdapter(adapters, "auto", EncoderProbeCapsSnapshot());
    if (!gpu || gpu->backend == EncoderBackend::X264) {
        MESSAGE("no hardware encode adapter: skipped");
        return;
    }
    // Last: its destructor joins the watchdog that calls the lambdas reading the above.
    PipelineRig rig(L"encoder-tests-lose-gpu");
    rig.supervisor.SetAdapterResolver([&](const LUID*, const LUID*) -> std::optional<EncodeAdapter> { return *gpu; }, 200ms);
    rig.supervisor.SetEncoderFactory([&](EncoderBackend backend) -> std::unique_ptr<IVideoEncoder> {
        if (backend == EncoderBackend::X264) {
            ++cpu_made;
            return CreateVideoEncoder(backend);
        }
        return std::make_unique<LeakingEncoder>(++hw_made == 1);
    });
    rig.supervisor.SetHealthProbe([&](const EncoderHealthRequest&, WakeEvent*) {
        ++probes;
        EncoderHealthResult r;
        r.verdict = HealthVerdict::kDeviceLost;
        return r;
    });
    rig.supervisor.SetEncoderLeakCallback([&](uint32_t, int, const std::string&) { return ++restarts, false; });
    rig.supervisor.SetEncoderFallbackCallback([&](const std::string&) { ++fallbacks; });
    rig.Start();
    const auto on_cpu = [&](uint32_t made) {
        return WaitFor([&] { return cpu_made.load() == made && !rig.supervisor.Rebuilding(); }, 15000ms);
    };
    const auto check = [&] {
        CHECK(probes.load() == 2);
        CHECK(hw_made.load() == 1);
        CHECK(fallbacks.load() == 1);
        CHECK(restarts.load() == 0);
        CHECK_FALSE(rig.supervisor.CpuFallbackCode().empty());
        CHECK(rig.supervisor.CurrentEncodeAdapter().backend == EncoderBackend::X264);
        CHECK(SameLuid(rig.supervisor.CurrentEncodeAdapter().luid, gpu->luid));  // capture stays where the display is
    };
    REQUIRE(on_cpu(1));
    std::this_thread::sleep_for(1500ms);  // several adapter rechecks
    CHECK(cpu_made.load() == 1);
    CHECK_FALSE(rig.supervisor.CurrentOutage());
    check();

    PipelineSupervisor::SupervisorReconfigParams req;
    req.tier         = ApplyTier::Rebuild;
    req.fps          = kFps;
    req.bitrate_kbps = kBitrateKbps;
    req.keyframe_sec = kKeyframeSec;
    REQUIRE(rig.supervisor.RequestReconfigure(req));
    REQUIRE(on_cpu(2));
    check();

    rig.supervisor.SetArmed(false);
    std::this_thread::sleep_for(1000ms);
    rig.supervisor.SetArmed(true);
    REQUIRE(on_cpu(3));
    check();
    rig.supervisor.Stop();
}

// The other GPU was away when the gate gave up: it takes over from the CPU once it is there. When its
// encoder hangs too, the CPU is what is left, whichever GPU is picked.
TEST_CASE("gpu: another GPU takes over from the CPU after tests kept losing the first" * doctest::test_suite("gpu")) {
    const auto caps     = EncoderProbeCapsSnapshot();
    const auto adapters = EnumerateAdapters(nullptr);
    const auto gpu      = PickEncodeAdapter(adapters, "auto", caps);
    std::vector<AdapterFacts> rest;
    for (const AdapterFacts& a : adapters)
        if (gpu && !SameLuid(a.luid, gpu->luid)) rest.push_back(a);
    const auto second = PickEncodeAdapter(rest, "auto", caps);
    if (!gpu || !second || gpu->backend == EncoderBackend::X264 || second->backend == EncoderBackend::X264) {
        MESSAGE("needs two GPUs with an encoder: skipped");
        return;
    }
    std::atomic<bool>     second_here{false}, pick_second{false};
    std::atomic<uint32_t> hw_made{0}, cpu_made{0}, probes{0};
    PipelineRig rig(L"encoder-second-gpu-after-giving-up");
    rig.supervisor.SetAdapterResolver(
        [&](const LUID*, const LUID* skip) -> std::optional<EncodeAdapter> {
            const bool first_skipped = skip && SameLuid(*skip, gpu->luid);
            if (pick_second || (first_skipped && second_here)) return *second;
            EncodeAdapter a = *gpu;
            if (first_skipped) a.backend = EncoderBackend::X264;
            return a;
        },
        200ms);
    rig.supervisor.SetEncoderFactory([&](EncoderBackend backend) -> std::unique_ptr<IVideoEncoder> {
        if (backend == EncoderBackend::X264) {
            ++cpu_made;
            return CreateVideoEncoder(backend);
        }
        return std::make_unique<LeakingEncoder>(++hw_made == 1);
    });
    rig.supervisor.SetHealthProbe([&](const EncoderHealthRequest&, WakeEvent*) {
        ++probes;
        EncoderHealthResult r;
        r.verdict = HealthVerdict::kDeviceLost;
        return r;
    });
    rig.Start();
    REQUIRE(WaitFor([&] { return cpu_made.load() == 1 && !rig.supervisor.Rebuilding(); }, 15000ms));
    second_here = true;
    REQUIRE(WaitFor([&] { return hw_made.load() == 2 && !rig.supervisor.Rebuilding(); }, 15000ms));
    CHECK(SameLuid(rig.supervisor.CurrentEncodeAdapter().luid, second->luid));
    CHECK(rig.supervisor.CurrentEncodeAdapter().backend == second->backend);

    pick_second = true;
    PipelineSupervisor::SupervisorReconfigParams req;
    req.tier         = ApplyTier::Rebuild;
    req.fps          = kFps;
    req.bitrate_kbps = kBitrateKbps;
    req.keyframe_sec = kKeyframeSec;
    REQUIRE(rig.supervisor.RequestReconfigure(req));  // the stand-in leaks when closed, like a hang
    REQUIRE(WaitFor([&] { return cpu_made.load() == 2 && !rig.supervisor.Rebuilding(); }, 15000ms));
    std::this_thread::sleep_for(1500ms);  // several adapter rechecks
    CHECK(hw_made.load() == 2);
    CHECK(cpu_made.load() == 2);
    CHECK(probes.load() == 2);
    rig.supervisor.Stop();
}

// A driver reset can bring the hung GPU back as another adapter. `second` stands in for it: a real
// one, so capture opens there.
TEST_CASE("gpu: a hung GPU back as a new adapter is tested there, or not waited for when it can't encode" *
          doctest::test_suite("gpu")) {
    bool encodes = true, late = false;
    SUBCASE("it can encode") {}
    SUBCASE("it can encode, and came back just after the pick") { late = true; }
    SUBCASE("its encoder probe failed: the CPU records at once") { encodes = false; }

    const auto adapters = EnumerateAdapters(nullptr);
    const auto gpu = PickEncodeAdapter(adapters, "auto", EncoderProbeCapsSnapshot());
    const auto cpu = PickEncodeAdapter(adapters, "cpu", {});
    if (!gpu || gpu->backend == EncoderBackend::X264 || !cpu) {
        MESSAGE("no hardware encode adapter: skipped");
        return;
    }
    const auto facts  = std::find_if(adapters.begin(), adapters.end(), [&](const AdapterFacts& a) { return SameLuid(a.luid, gpu->luid); });
    const auto second = std::find_if(adapters.begin(), adapters.end(), [&](const AdapterFacts& a) { return !a.software && !SameLuid(a.luid, gpu->luid); });
    if (second == adapters.end()) {
        MESSAGE("one GPU only: skipped");
        return;
    }
    AdapterFacts back = *facts;
    back.luid         = second->luid;
    EncodeAdapter picked_back = *gpu;
    picked_back.luid          = second->luid;

    // Declared before the rig: its destructor joins the watchdog that calls the lambdas reading them.
    enum { kHere, kGone, kBack };
    std::atomic<int>      state{kHere};
    std::atomic<uint32_t> hw_made{0}, cpu_made{0}, probes{0}, probes_there{0};
    std::atomic<bool>     stale_pick{late};
    struct HangsAndLeaves final : LeakingEncoder {
        explicit HangsAndLeaves(std::atomic<int>& s) : LeakingEncoder(true), state(s) {}
        AccessUnit EncodeSlot(uint32_t a, uint32_t b, uint32_t c, uint64_t d) override {
            AccessUnit au = LeakingEncoder::EncodeSlot(a, b, c, d);
            if (Faulted()) state = kGone;
            return au;
        }
        std::atomic<int>& state;
    };
    PipelineRig rig(L"encoder-leak-new-luid");
    rig.supervisor.SetAdapterLister([&] {
        return state == kHere ? std::vector{*facts} : state == kBack ? std::vector{back} : std::vector<AdapterFacts>{};
    });
    rig.supervisor.SetAdapterResolver(
        [&](const LUID*, const LUID*) -> std::optional<EncodeAdapter> {
            if (state == kHere) return *gpu;
            return state == kBack && encodes && !stale_pick.exchange(false) ? picked_back : *cpu;
        },
        500ms);
    rig.supervisor.SetEncoderFactory([&](EncoderBackend backend) -> std::unique_ptr<IVideoEncoder> {
        if (backend == EncoderBackend::X264) {
            ++cpu_made;
            return CreateVideoEncoder(backend);
        }
        if (++hw_made == 1) return std::make_unique<HangsAndLeaves>(state);
        return std::make_unique<LeakingEncoder>(false);
    });
    rig.supervisor.SetHealthProbe([&](const EncoderHealthRequest& req, WakeEvent*) {
        ++probes;
        if (SameLuid(req.luid, second->luid)) ++probes_there;
        EncoderHealthResult r;
        r.verdict = HealthVerdict::kPassed;
        return r;
    });
    rig.Start();
    REQUIRE(WaitFor([&] { return rig.supervisor.HangGated(); }, 10000ms));
    Sleep(1500);
    CHECK(hw_made.load() + cpu_made.load() == 1);  // waited for
    state = kBack;
    if (encodes) {
        REQUIRE(WaitFor([&] { return hw_made.load() == 2 && !rig.supervisor.Rebuilding(); }, 10000ms));
        CHECK(probes.load() == 1);
        CHECK(probes_there.load() == 1);
        CHECK(cpu_made.load() == 0);
        CHECK(SameLuid(rig.supervisor.CurrentEncodeAdapter().luid, second->luid));
        CHECK_FALSE(rig.supervisor.HangGated());
    } else {
        CHECK(WaitFor([&] { return cpu_made.load() == 1 && !rig.supervisor.Rebuilding(); }, 5000ms));
        CHECK(probes.load() == 0);
        CHECK(rig.supervisor.HangGated());  // the GPU still needs its test
    }
}

// The CPU records after a hang when a game starts on the gated GPU. The move there waits for the test
// encode, over several rechecks, and is still logged as the game's.
TEST_CASE("gpu: a move for the game that waited on a test encode is logged as the game's" *
          doctest::test_suite("gpu")) {
    const auto adapters = EnumerateAdapters(nullptr);
    const auto gpu = PickEncodeAdapter(adapters, "auto", EncoderProbeCapsSnapshot());
    const auto cpu = PickEncodeAdapter(adapters, "cpu", {});
    if (!gpu || gpu->backend == EncoderBackend::X264 || !cpu) {
        MESSAGE("no hardware encode adapter: skipped");
        return;
    }
    const std::wstring log_path = Log::Init();
    REQUIRE_FALSE(log_path.empty());
    // Declared before the rig: its destructor joins the watchdog that calls the lambdas reading them.
    std::atomic<bool>     gone{false}, probe_ends{false};
    std::atomic<uint32_t> hw_made{0}, cpu_made{0}, probes{0};
    PipelineRig rig(L"game-gated");
    rig.supervisor.SetAdapterResolver(
        [&](const LUID*, const LUID* game) -> std::optional<EncodeAdapter> { return gone.load() && !game ? *cpu : *gpu; },
        500ms);
    rig.supervisor.SetEncoderFactory([&](EncoderBackend backend) -> std::unique_ptr<IVideoEncoder> {
        if (backend == EncoderBackend::X264) {
            ++cpu_made;
            return CreateVideoEncoder(backend);
        }
        const bool first = ++hw_made == 1;
        if (first) gone = true;  // by the time it has hung
        return std::make_unique<LeakingEncoder>(first);
    });
    rig.supervisor.SetHealthProbe([&](const EncoderHealthRequest&, WakeEvent* stop) {
        ++probes;
        EncoderHealthResult r;
        r.verdict = HealthVerdict::kPassed;
        while (!probe_ends.load())
            if (stop->Wait(20)) {
                r.verdict = HealthVerdict::kStopped;
                break;
            }
        return r;
    });
    rig.Start();
    REQUIRE(WaitFor([&] { return cpu_made.load() == 1 && !rig.supervisor.Rebuilding(); }, 40000ms));

    std::ifstream log(log_path, std::ios::binary | std::ios::ate);
    REQUIRE(log);
    rig.supervisor.SetGameGpu(gpu->luid);
    REQUIRE(WaitFor([&] { return probes.load() == 1; }, 5000ms));
    Sleep(1500);  // several rechecks, none of them the game's change
    CHECK(hw_made.load() == 1);
    probe_ends = true;
    REQUIRE(WaitFor([&] { return hw_made.load() == 2 && !rig.supervisor.Rebuilding(); }, 10000ms));
    const std::string logged((std::istreambuf_iterator<char>(log)), std::istreambuf_iterator<char>());
    CHECK(logged.find("the game renders on another GPU") != std::string::npos);
    CHECK(logged.find("the GPU encode.adapter wants is back") == std::string::npos);
}

// Another GPU records (a game ran there) when the pick goes back to the one whose encoder hung. A
// rebuild for another reason keeps recording where it was; the hung GPU is still tested meanwhile.
// Not on a second GPU that hangs as well: reopening it would only leak again.
TEST_CASE("gpu: a rebuild on another GPU stays there while the hung one is untested" * doctest::test_suite("gpu")) {
    bool other_hangs = false;
    SUBCASE("the other GPU works") {}
    SUBCASE("the other GPU hangs too") { other_hangs = true; }

    const auto adapters = EnumerateAdapters(nullptr);
    const auto hung = PickEncodeAdapter(adapters, "auto", EncoderProbeCapsSnapshot());
    std::optional<EncodeAdapter> other;
    if (hung && hung->backend != EncoderBackend::X264)
        for (const AdapterFacts& a : adapters) {
            if (a.software || SameLuid(a.luid, hung->luid)) continue;
            const EncoderBackend b = a.vendor_id == kVendorNvidia  ? EncoderBackend::Nvenc
                                     : a.vendor_id == kVendorIntel ? EncoderBackend::Qsv
                                                                   : EncoderBackend::Amf;
            if (b != hung->backend) other = EncodeAdapter{b, a.luid, a.description};
        }
    if (!other) {
        MESSAGE("needs two GPUs of different makes: skipped");
        return;
    }
    // Declared before the rig: its destructor joins the watchdog that calls the lambdas reading them.
    std::atomic<bool>     on_other{false}, probe_ends{false};
    std::atomic<uint32_t> hung_made{0}, other_made{0}, probes{0};
    PipelineRig rig(L"hung-other-gpu");
    rig.supervisor.SetAdapterResolver(
        [&](const LUID*, const LUID*) -> std::optional<EncodeAdapter> { return on_other.load() ? *other : *hung; },
        500ms);
    rig.supervisor.SetEncoderFactory([&](EncoderBackend backend) -> std::unique_ptr<IVideoEncoder> {
        if (backend == other->backend) {
            ++other_made;
            on_other = false;  // the pick goes back once this one records
            if (other_hangs) return std::make_unique<LeakingEncoder>(true);
            return CreateVideoEncoder(EncoderBackend::X264);  // closes without a leak
        }
        const bool first = ++hung_made == 1;
        if (first) on_other = true;  // by the time it has hung
        return std::make_unique<LeakingEncoder>(first);
    });
    rig.supervisor.SetHealthProbe([&](const EncoderHealthRequest&, WakeEvent* stop) {
        ++probes;
        EncoderHealthResult r;
        r.verdict = HealthVerdict::kPassed;
        while (!probe_ends.load())
            if (stop->Wait(20)) {
                r.verdict = HealthVerdict::kStopped;
                break;
            }
        return r;
    });
    rig.Start();
    REQUIRE(WaitFor([&] { return other_made.load() == 1; }, 15000ms));
    CHECK(rig.supervisor.HangGated());
    if (other_hangs) {
        Sleep(4000);  // it hangs within a second; then several polls
        CHECK(rig.supervisor.Rebuilding());
        CHECK(other_made.load() == 1);
    } else {
        REQUIRE(WaitFor([&] { return probes.load() == 1 && !rig.supervisor.Rebuilding(); }, 10000ms));
        PipelineSupervisor::SupervisorReconfigParams req;
        req.tier         = ApplyTier::Rebuild;
        req.fps          = kFps;
        req.bitrate_kbps = kBitrateKbps;
        req.keyframe_sec = kKeyframeSec;
        const bool asked = rig.supervisor.RequestReconfigure(req);
        const bool stayed =
            asked && WaitFor([&] { return other_made.load() == 2 && !rig.supervisor.Rebuilding(); }, 5000ms);
        CHECK(asked);
        CHECK(stayed);
        CHECK(SameLuid(rig.supervisor.CurrentEncodeAdapter().luid, other->luid));
    }
    CHECK(hung_made.load() == 1);
    probe_ends = true;
    REQUIRE(WaitFor([&] { return hung_made.load() == 2 && !rig.supervisor.Rebuilding(); }, 15000ms));
    CHECK(SameLuid(rig.supervisor.CurrentEncodeAdapter().luid, hung->luid));
    CHECK_FALSE(rig.supervisor.HangGated());
}

}  // namespace ombra::test
