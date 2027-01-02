// Live reconfigure paths that don't need the GPU: a disarmed supervisor re-Inits its rings on a
// Realloc without building a pipeline generation.

#include <doctest/doctest.h>

#include "support/h264_fixture.h"
#include "support/media_probe.h"
#include "support/test_env.h"

#include "ombra/audio_tracks.h"
#include "ombra/clip.h"
#include "ombra/config.h"
#include "ombra/controller.h"
#include "ombra/json.h"
#include "ombra/paths.h"
#include "ombra/reconfig.h"
#include "ombra/recording.h"
#include "ombra/ring.h"
#include "ombra/save.h"
#include "ombra/supervisor.h"
#include "ombra/util.h"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

namespace ombra::test {

static void Nap() { std::this_thread::sleep_for(std::chrono::milliseconds(2)); }

TEST_CASE("capture: a frame back at the capture size withdraws a pending resize") {
    using Step = PendingResize::Step;
    PendingResize r;
    CHECK(r.OnFrame(1920, 1080, 1920, 1080) == Step::None);
    CHECK_FALSE(r.Changed());
    // No size yet (a window's degenerate frame) says nothing, in either direction.
    CHECK(r.OnFrame(0, 0, 1920, 1080) == Step::None);

    CHECK(r.OnFrame(2560, 1440, 1920, 1080) == Step::Started);
    CHECK(r.OnFrame(1280, 720, 1920, 1080) == Step::None);  // still moving: reported once, newest size
    CHECK(r.Changed());
    CHECK(r.Width() == 1280);
    CHECK(r.Height() == 720);
    CHECK(r.OnFrame(0, 0, 1920, 1080) == Step::None);
    CHECK(r.Changed());

    CHECK(r.OnFrame(1920, 1080, 1920, 1080) == Step::Reverted);
    CHECK_FALSE(r.Changed());

    const uint32_t revision = r.Revision();
    CHECK(r.OnFrame(2560, 1440, 1920, 1080) == Step::Started);
    CHECK(r.Revision() == revision + 1);  // the same size as before, but a new change
    CHECK(r.OnFrame(1280, 720, 1920, 1080) == Step::None);
    CHECK(r.Revision() == revision + 1);
    r.Clear();
    CHECK_FALSE(r.Changed());
}

TEST_CASE("controller: the worker brings a supervisor back in step with its decision") {
    // The switch off and on between two passes leaves ArmState unchanged with the immediate disarm
    // still standing; here the same disagreement is set up directly. No game, so the answer is off.
    constexpr size_t kMb = 1024 * 1024;
    Ring video;
    video.Init(1 * kMb, 64 * 1024);
    PipelineSupervisor sup(60, 10000, 2, &video);
    sup.SetArmed(true);
    BufferController controller("game", "monitor", "", {&sup});
    controller.Start();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (sup.Armed() && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    CHECK_FALSE(sup.Armed());
    controller.Stop();
}

TEST_CASE("reconfig: a live buffer.seconds change resizes the audio hub's track rings") {
    // Audio used to be resized by the supervisor, one PcmRing per source; now it's the hub's job
    // and ApplyLiveConfig's to ask for it. A missed resize leaves audio evicting early on a longer
    // buffer, so a long save's audio starts late with no error.
    constexpr size_t kMb = 1024 * 1024;
    Ring video;
    video.Init(1 * kMb, 64 * 1024);
    PipelineSupervisor sup(60, 10000, 2, &video);
    sup.SetArmed(false);  // no generation to build: nothing touches the GPU
    BufferController controller(&sup);

    AudioTrackHub hub(QpcNow(), QpcFrequency(), 192, AudioTrackHub::SizeFor(10.0, 192, 0));
    hub.SetSources({{"Desktop", "desktop"}}, false);

    Config cfg{};
    cfg.buffer_seconds = 10.0;
    SaveContext save_ctx;
    save_ctx.ring  = &video;
    save_ctx.audio = &hub;

    JsonValue patch = JsonValue::MakeObject();
    patch.Set("buffer.seconds", JsonValue::MakeNum(120));
    const LiveApplyResult res = ApplyLiveConfig(cfg, patch, sup, controller, save_ctx, video);
    REQUIRE(res.ok);
    CHECK(res.tier == ApplyTier::Realloc);
    CHECK(hub.TrackRingCapacity() == AudioTrackHub::SizeFor(120.0, 192, 0).ring_capacity);
}

TEST_CASE("reconfig: a live change reaches every monitor's pipeline, or none") {
    constexpr size_t kMb = 1024 * 1024;
    Ring ring_a, ring_b;
    ring_a.Init(1 * kMb, 64 * 1024);
    ring_b.Init(1 * kMb, 64 * 1024);
    PipelineSupervisor sup_a(60, 10000, 2, &ring_a), sup_b(60, 10000, 2, &ring_b);
    sup_a.SetArmed(false);
    sup_b.SetArmed(false);
    BufferController controller(&sup_a);

    Config cfg{};
    cfg.buffer_seconds = 10.0;
    SaveContext ctx_a, ctx_b;
    ctx_a.ring = &ring_a;
    ctx_b.ring = &ring_b;
    const std::vector<LivePipeline> both = {{sup_a, ctx_a, ring_a, ""}, {sup_b, ctx_b, ring_b, " - DISPLAY2"}};

    // Free tier: one split the next two-monitor save between the old folder and the new one.
    JsonValue folder = JsonValue::MakeObject();
    folder.Set("output.root", JsonValue::MakeStr("D:\\Clips"));
    REQUIRE(ApplyLiveConfig(cfg, folder, both, controller).ok);
    CHECK(ctx_a.output_root == "D:\\Clips");
    CHECK(ctx_b.output_root == "D:\\Clips");

    // Realloc tier: both rings, the save windows and each one's own file.
    const std::wstring base = TestOutputPath(L"reconfig\\ring.dat");
    const std::wstring second = TestOutputPath(L"reconfig\\ring - DISPLAY2.dat");
    JsonValue disk = JsonValue::MakeObject();
    disk.Set("buffer.seconds", JsonValue::MakeNum(30));
    disk.Set("buffer.storage", JsonValue::MakeStr("file"));
    disk.Set("buffer.file_path", JsonValue::MakeStr(NarrowUtf8(base)));
    const LiveApplyResult res = ApplyLiveConfig(cfg, disk, both, controller);
    REQUIRE(res.ok);
    CHECK(res.tier == ApplyTier::Realloc);
    CHECK(ring_a.Capacity() == ring_b.Capacity());
    CHECK(ring_b.Capacity() != 1 * kMb);
    CHECK(ctx_a.buffer_seconds == 30.0);
    CHECK(ctx_b.buffer_seconds == 30.0);
    CHECK_FALSE(ctx_a.save_in_flight.load());  // the save slots it held are free again
    CHECK_FALSE(ctx_b.save_in_flight.load());
    CHECK(std::filesystem::exists(base));
    CHECK(std::filesystem::exists(second));
    ring_a.Init(1 * kMb, 64 * 1024);  // lets go of the files
    ring_b.Init(1 * kMb, 64 * 1024);

    // A save on the second monitor refuses the whole change, the first keeps its ring.
    ctx_b.save_in_flight.store(true);
    JsonValue longer = JsonValue::MakeObject();
    longer.Set("buffer.seconds", JsonValue::MakeNum(60));
    CHECK_FALSE(ApplyLiveConfig(cfg, longer, both, controller).ok);
    CHECK(ring_a.Capacity() == 1 * kMb);
    CHECK(cfg.buffer_seconds == 30.0);
    CHECK_FALSE(ctx_a.save_in_flight.load());  // the refused change gave back what it had claimed
    CHECK(ctx_b.save_in_flight.load());        // and left the running save's alone
}

TEST_CASE("reconfig: a config.json that can't be written is reported, and the change still applies") {
    constexpr size_t kMb = 1024 * 1024;
    Ring video;
    video.Init(1 * kMb, 64 * 1024);
    PipelineSupervisor sup(60, 10000, 2, &video);
    sup.SetArmed(false);
    BufferController controller(&sup);
    Config cfg{};
    SaveContext save_ctx;
    save_ctx.ring = &video;

    // A folder where the atomic write puts its temp file.
    const std::wstring blocker = JoinPath(Instance().config_dir, L"config.json.tmp");
    std::filesystem::create_directory(blocker);
    JsonValue patch = JsonValue::MakeObject();
    patch.Set("output.root", JsonValue::MakeStr("D:\\Clips"));
    const LiveApplyResult res = ApplyLiveConfig(cfg, patch, sup, controller, save_ctx, video);
    std::filesystem::remove(blocker);

    CHECK(res.ok);
    CHECK(res.error.find("config.json") != std::string::npos);
    CHECK(save_ctx.output_root == "D:\\Clips");
}

TEST_CASE("reconfig: a disk buffer it can't create is refused, and nothing changes") {
    constexpr size_t kMb = 1024 * 1024;
    Ring video;
    video.Init(1 * kMb, 64 * 1024);
    PipelineSupervisor sup(60, 10000, 2, &video);
    sup.SetArmed(false);
    BufferController controller(&sup);

    Config cfg{};
    cfg.buffer_seconds = 10.0;
    SaveContext save_ctx;
    save_ctx.ring = &video;

    // Its folder is a file.
    const std::wstring blocker = TestOutputPath(L"reconfig\\not a folder");
    std::ofstream(std::filesystem::path(blocker)) << "x";
    REQUIRE(std::filesystem::is_regular_file(blocker));
    JsonValue patch = JsonValue::MakeObject();
    patch.Set("buffer.storage", JsonValue::MakeStr("file"));
    patch.Set("buffer.file_path", JsonValue::MakeStr(NarrowUtf8(JoinPath(blocker, L"ring.dat"))));
    const LiveApplyResult res = ApplyLiveConfig(cfg, patch, sup, controller, save_ctx, video);
    CHECK_FALSE(res.ok);
    CHECK(res.error.find("disk") != std::string::npos);
    CHECK(cfg.buffer_storage != "file");
    CHECK(video.Capacity() == 1 * kMb);
}

TEST_CASE("reconfig: set_config commits the bitrate a preset-only patch derives") {
    // Only preview_config used to derive it, so a Save of the preset alone (the UI's own bitrate
    // sync still in flight) committed the new preset with the old bitrate.
    constexpr size_t kMb = 1024 * 1024;
    Ring video;
    video.Init(1 * kMb, 64 * 1024);
    PipelineSupervisor sup(60, 10000, 2, &video);
    sup.SetArmed(false);
    BufferController controller(&sup);

    Config cfg{};
    cfg.capture_framerate     = 60;
    cfg.encode_quality_preset = "medium";
    cfg.encode_bitrate_kbps   = QualityPresetToBitrate("medium", 1920, 1080, 60, VideoCodec::AV1);
    SaveContext save_ctx;
    save_ctx.ring = &video;

    JsonValue patch = JsonValue::MakeObject();
    patch.Set("encode.quality_preset", JsonValue::MakeStr("high"));
    // A disarmed supervisor reports 0x0, so ApplyLiveConfig derives at its 1920x1080 fallback.
    const LiveApplyResult res = ApplyLiveConfig(cfg, patch, sup, controller, save_ctx, video);
    REQUIRE(res.ok);
    CHECK(cfg.encode_quality_preset == "high");
    CHECK(cfg.encode_bitrate_kbps == QualityPresetToBitrate("high", 1920, 1080, 60, VideoCodec::AV1));

    JsonValue bitrate_only = JsonValue::MakeObject();
    bitrate_only.Set("encode.bitrate_kbps", JsonValue::MakeNum(12345));
    REQUIRE(ApplyLiveConfig(cfg, bitrate_only, sup, controller, save_ctx, video).ok);
    CHECK(cfg.encode_bitrate_kbps == 12345);
    CHECK(cfg.encode_quality_preset == "custom");

    // The UI's framerate sync stages {framerate, derived bitrate}: the engine must read that
    // bitrate back as the same preset, not flip it to custom.
    cfg.encode_quality_preset = "high";
    cfg.encode_bitrate_kbps   = QualityPresetToBitrate("high", 1920, 1080, 60, VideoCodec::AV1);
    JsonValue fps_sync = JsonValue::MakeObject();
    fps_sync.Set("capture.framerate", JsonValue::MakeNum(120));
    fps_sync.Set("encode.bitrate_kbps", JsonValue::MakeNum(QualityPresetToBitrate("high", 1920, 1080, 120, VideoCodec::AV1)));
    REQUIRE(ApplyLiveConfig(cfg, fps_sync, sup, controller, save_ctx, video).ok);
    CHECK(cfg.encode_quality_preset == "high");
    CHECK(cfg.encode_bitrate_kbps == QualityPresetToBitrate("high", 1920, 1080, 120, VideoCodec::AV1));
}

namespace {

// A disarmed pipeline whose ring holds real footage, for a clip or a recording to read while the
// buffer is asked to change size.
struct FedPipeline {
    explicit FedPipeline(const wchar_t* name) {
        const H264Fixture& fx = StandardFixture();
        ring.Init(32u << 20, 8u << 20);
        auto params          = std::make_shared<SegmentParams>();
        params->codec_header = fx.sps_pps;
        params->width        = fx.width;
        params->height       = fx.height;
        ring.SetBaseSegmentParams(params);
        ctx.ring           = &ring;
        ctx.fps            = fx.fps;
        ctx.buffer_seconds = 10.0;
        ctx.out_path       = TestOutputPath(std::wstring(L"reconfig\\") + name + L".mp4");
        std::filesystem::remove(ctx.out_path);
        sup.SetArmed(false);  // no generation to build: nothing touches the GPU
        cfg.buffer_seconds = 10.0;
        longer.Set("buffer.seconds", JsonValue::MakeNum(30));
    }

    int64_t At(double seconds) const { return origin + static_cast<int64_t>(seconds * static_cast<double>(QpcFrequency())); }
    void    FeedTo(double seconds) {
        const H264Fixture& fx = StandardFixture();
        for (const uint64_t until = static_cast<uint64_t>(seconds * fx.fps + 0.5); fed < until; ++fed) {
            const auto& au = fx.aus[fed % fx.aus.size()];
            ring.Append(au.annexb.data(), au.annexb.size(), origin + static_cast<int64_t>(fed) * QpcFrequency() / fx.fps, fed,
                        au.idr);
        }
        now = seconds;
    }
    LiveApplyResult MakeLonger() { return ApplyLiveConfig(cfg, longer, sup, controller, ctx, ring); }

    const int64_t      origin = QpcFrequency() * 1000;
    uint64_t           fed    = 0;
    double             now    = 0;
    Ring               ring;
    SaveContext        ctx;
    PipelineSupervisor sup{60, 10000, 2, &ring};
    BufferController   controller{&sup};
    Config             cfg{};
    JsonValue          longer = JsonValue::MakeObject();
};

}  // namespace

TEST_CASE("clip: an open clip refuses a buffer reallocation, and one blocked by it can't open") {
    FedPipeline p(L"clip-realloc");
    AudioTrackHub hub(p.At(0), QpcFrequency(), 192, AudioTrackHub::SizeFor(10.0, 192, 0));
    hub.SetSources({{"Game", "game"}}, false);
    p.ctx.audio = &hub;
    p.FeedTo(3.0);
    ClipRequest req;
    req.event_qpc      = p.At(3.0);
    req.before_seconds = 2.0;
    req.after_seconds  = 2.0;
    auto clip = ClipSession::Open(&p.ctx, req, nullptr, nullptr);
    REQUIRE(clip);

    const size_t capacity = p.ring.Capacity();
    CHECK_FALSE(p.MakeLonger().ok);
    CHECK(p.ring.Capacity() == capacity);
    CHECK(hub.TrackRingCapacity() == AudioTrackHub::SizeFor(10.0, 192, 0).ring_capacity);
    CHECK_FALSE(p.ctx.save_in_flight.load());  // the refusal let go of the save slot

    const auto r = clip->Run([&] { return p.At(p.now); }, [&] { p.FeedTo(p.now + 0.1); });
    CHECK(r.outcome == SaveOutcome::kSaved);
    clip.reset();
    CHECK(p.MakeLonger().ok);
    CHECK(p.ring.Capacity() != capacity);

    {
        std::lock_guard<std::mutex> lock(p.ctx.clip_mutex);
        p.ctx.clips_blocked = true;  // a reallocation between its check and the rebuild
    }
    SaveOutcome why = SaveOutcome::kSaved;
    CHECK_FALSE(ClipSession::Open(&p.ctx, req, nullptr, &why));
    CHECK(why == SaveOutcome::kBusy);
    CHECK_FALSE(ClipsOpen(&p.ctx));
}

TEST_CASE("clip: a buffer reallocation ends a hold that is past its end, and no other") {
    FedPipeline p(L"clip-realloc-held");
    p.FeedTo(3.0);
    ClipRequest req;
    req.event_qpc      = p.At(3.0);
    req.before_seconds = 1.0;
    req.after_seconds  = 1.0;
    req.hold           = true;
    auto clip = ClipSession::Open(&p.ctx, req, nullptr, nullptr);
    REQUIRE(clip);
    // Fed from this thread, which also applies the settings; the clip's own only waits.
    ClipSession::Result result;
    std::thread writer([&] {
        result = clip->Run([&] { return p.At(3.0); }, Nap);  // a still clock: no stall
        clip->Close();
    });
    const auto before    = std::chrono::steady_clock::now();
    const bool inside_ok = p.MakeLonger().ok;
    const auto inside    = std::chrono::steady_clock::now() - before;
    p.FeedTo(6.0);
    for (int i = 0; i < 500 && !clip->PastEnd(); ++i) Nap();
    const bool past = clip->PastEnd(), open = ClipsOpen(&p.ctx);
    const bool past_ok = p.MakeLonger().ok;
    clip->Stop();
    writer.join();
    CHECK_FALSE(inside_ok);
    CHECK(inside < std::chrono::milliseconds(kHoldEndWaitMs));  // refused at once
    CHECK((past && open));              // that refusal left it held
    CHECK(past_ok);
    CHECK(result.outcome == SaveOutcome::kSaved);
    CHECK(result.end == ClipEnd::kReached);
    CHECK(ProbeVideoFrames(result.path).count == 120);  // 2 s .. 4 s
    CHECK(DecodeErrors(result.path).empty());
}

TEST_CASE("recording: a buffer reallocation is refused until it stops, and one in progress refuses it") {
    FedPipeline p(L"recording-realloc");
    p.FeedTo(3.0);
    RecordRequest req;
    req.start_qpc      = p.At(3.0);
    req.before_seconds = 1.0;
    auto rec = RecordingSession::Open(&p.ctx, req, nullptr, nullptr);
    REQUIRE(rec);

    const size_t          capacity = p.ring.Capacity();
    const LiveApplyResult refused  = p.MakeLonger();
    CHECK_FALSE(refused.ok);
    CHECK(refused.error == "stop the recording first");
    CHECK(p.ring.Capacity() == capacity);
    CHECK_FALSE(p.ctx.save_in_flight.load());

    const auto r = rec->Run([&] { return p.At(p.now); },
                            [&] {
                                if (p.now >= 5.0) rec->StopAt(p.At(p.now));
                                p.FeedTo(p.now + 0.1);
                            },
                            [](bool) {}, [](bool) {});
    CHECK(r.outcome == SaveOutcome::kSaved);
    rec.reset();
    CHECK(p.MakeLonger().ok);

    {
        std::lock_guard<std::mutex> lock(p.ctx.clip_mutex);
        p.ctx.clips_blocked = true;
    }
    SaveOutcome why = SaveOutcome::kSaved;
    CHECK_FALSE(RecordingSession::Open(&p.ctx, req, nullptr, &why));
    CHECK(why == SaveOutcome::kBusy);
    CHECK(p.ctx.open_recordings.empty());
}

namespace {
// A One window target whose program is closed: every open reports "not found" (false, no fault
// reason), the routine case PipelineSupervisor polls for. Creates no device, so nothing touches the GPU.
class ClosedWindowCapture final : public ICaptureSource {
public:
    explicit ClosedWindowCapture(bool minimized = false) : minimized_(minimized) {}
    bool Open(bool, const CaptureTarget&, const AdapterId&) override { return false; }
    bool TryOpen(bool, const CaptureTarget&, const AdapterId&) override { return false; }
    const std::string& FaultReason() const override { return reason_; }
    bool DeclinedMinimized() const override { return minimized_; }
    void StartCapture() override {}
    void Close() override {}
    void SetCursorCaptureEnabled(bool) override {}
    GpuDevice* Device() const override { return nullptr; }
    GpuTexture* SlotTexture(uint32_t) const override { return nullptr; }
    uint32_t Width() const override { return 0; }
    uint32_t Height() const override { return 0; }
    SlotClaim ClaimSlotForEncoding() override { return {kNoSlot, 0}; }
    void ReleaseEncodingSlot() override {}
    bool HasFrame() const override { return false; }
    bool SizeChanged() const override { return false; }
    uint32_t PendingWidth() const override { return 0; }
    uint32_t PendingHeight() const override { return 0; }
    uint32_t PendingRevision() const override { return 0; }
    bool IsTargetMinimized() const override { return false; }
    bool Recreate(uint32_t, uint32_t) override { return false; }
    bool IsHealthy() const override { return true; }
    const char* HealthIssue() const override { return ""; }
    void ReadSlotRegionBGRA(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, std::vector<uint8_t>&, uint32_t&) override {}
    void ReleaseReadbackStaging() override {}
    void TestInjectItemClosed() override {}
    void TestInjectDeviceRemoved() override {}
    void TestForceContentSize(uint32_t, uint32_t) override {}

private:
    std::string reason_;
    bool        minimized_;
};

// A monitor no display shows yet (sign-in right after boot): every open waits for a display. Once
// `lit`, opens fail as a real fault, which is enough to see the supervisor try again. Counts which
// open the supervisor used: Open() is the one that die()s in Capture.
class DarkDisplayCapture final : public ICaptureSource {
public:
    struct Counts {
        std::atomic<int>  try_opens{0}, fatal_opens{0};
        std::atomic<bool> lit{false};
    };
    explicit DarkDisplayCapture(Counts& counts) : counts_(counts) {}
    bool Open(bool, const CaptureTarget&, const AdapterId&) override {
        ++counts_.fatal_opens;
        return Answer();
    }
    bool TryOpen(bool, const CaptureTarget&, const AdapterId&) override {
        ++counts_.try_opens;
        return Answer();
    }
    const std::string& FaultReason() const override { return reason_; }
    bool WaitingForDisplay() const override { return waiting_; }
    void StartCapture() override {}
    void Close() override {}
    void SetCursorCaptureEnabled(bool) override {}
    GpuDevice* Device() const override { return nullptr; }
    GpuTexture* SlotTexture(uint32_t) const override { return nullptr; }
    uint32_t Width() const override { return 0; }
    uint32_t Height() const override { return 0; }
    SlotClaim ClaimSlotForEncoding() override { return {kNoSlot, 0}; }
    void ReleaseEncodingSlot() override {}
    bool HasFrame() const override { return false; }
    bool SizeChanged() const override { return false; }
    uint32_t PendingWidth() const override { return 0; }
    uint32_t PendingHeight() const override { return 0; }
    uint32_t PendingRevision() const override { return 0; }
    bool IsTargetMinimized() const override { return false; }
    bool Recreate(uint32_t, uint32_t) override { return false; }
    bool IsHealthy() const override { return true; }
    const char* HealthIssue() const override { return ""; }
    void ReadSlotRegionBGRA(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, std::vector<uint8_t>&, uint32_t&) override {}
    void ReleaseReadbackStaging() override {}
    void TestInjectItemClosed() override {}
    void TestInjectDeviceRemoved() override {}
    void TestForceContentSize(uint32_t, uint32_t) override {}

private:
    bool Answer() {
        waiting_ = !counts_.lit.load();
        reason_  = waiting_ ? "CreateForMonitor  hr=0x80070057" : "test fault";
        return false;
    }
    Counts&     counts_;
    std::string reason_;
    bool        waiting_ = false;
};

template <typename Pred>
bool WaitFor(Pred pred, std::chrono::milliseconds limit) {
    const auto until = std::chrono::steady_clock::now() + limit;
    while (std::chrono::steady_clock::now() < until) {
        if (pred()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return pred();
}

// A build resolves its GPU before it opens the capture, and a system without one never gets there.
// The captures above open nothing on it.
void UseMadeUpGpu(PipelineSupervisor& sup) {
    sup.SetAdapterResolver([](const AdapterId*, const AdapterId*) { return std::optional<EncodeAdapter>(EncodeAdapter{}); },
                           std::chrono::hours(1));
}
}  // namespace

TEST_CASE("supervisor: a disarm ends the wait for a closed One window program, so the ring is released") {
    // BufferController disarms when the program stays closed. The supervisor's retry loop used to
    // check only shutdown and reconfigure, so it kept polling for the window while disarmed: the
    // ring was never released and the shared audio hub never slept.
    Ring video;
    video.Init(1024 * 1024, 64 * 1024);
    video.SetMaxAge(QpcFrequency() / 10);
    CaptureTarget target;
    target.mode         = CaptureTarget::Mode::Window;
    target.window.match = L"ombra-test-no-such-program.exe";
    PipelineSupervisor sup(60, 10000, 2, &video, EncoderOptions{}, false, target);
    UseMadeUpGpu(sup);
    sup.SetCaptureFactory([] { return std::make_unique<ClosedWindowCapture>(); });
    std::atomic<bool> released{false};
    sup.SetRingReleaseCallbacks([&] { released = true; }, [] {});

    sup.Start([](const IVideoEncoder::AccessUnit&, const Tick&) {}, /*initial_armed=*/true);
    REQUIRE(WaitFor([&] { return sup.Rebuilding(); }, std::chrono::seconds(3)));  // waiting for the window
    CHECK_FALSE(released.load());

    sup.SetArmed(false);
    CHECK(WaitFor([&] { return released.load(); }, std::chrono::seconds(4)));
    CHECK_FALSE(sup.Rebuilding());
    sup.Stop();
}

TEST_CASE("reconfig: a buffer change applies while the recorded program is closed") {
    constexpr size_t kMb = 1024 * 1024;
    Ring video;
    video.Init(1 * kMb, 64 * 1024);
    CaptureTarget target;
    target.mode         = CaptureTarget::Mode::Window;
    target.window.match = L"ombra-test-no-such-program.exe";
    PipelineSupervisor sup(60, 10000, 2, &video, EncoderOptions{}, false, target);
    UseMadeUpGpu(sup);
    sup.SetCaptureFactory([] { return std::make_unique<ClosedWindowCapture>(); });
    sup.Start([](const IVideoEncoder::AccessUnit&, const Tick&) {}, /*initial_armed=*/true);
    const bool waiting = WaitFor([&] { return sup.Rebuilding(); }, std::chrono::seconds(3));

    BufferController controller(&sup);
    Config cfg{};
    cfg.buffer_seconds = 10.0;
    SaveContext save_ctx;
    save_ctx.ring = &video;
    JsonValue longer = JsonValue::MakeObject();
    longer.Set("buffer.seconds", JsonValue::MakeNum(30));
    const LiveApplyResult res = ApplyLiveConfig(cfg, longer, sup, controller, save_ctx, video);
    // And it goes on waiting for the program.
    const bool waits_on = WaitFor([&] { return sup.Rebuilding(); }, std::chrono::seconds(3));
    sup.Stop();
    CHECK(waiting);
    CHECK(res.ok);
    CHECK(res.error == "");
    CHECK(cfg.buffer_seconds == 30.0);
    CHECK(save_ctx.buffer_seconds == 30.0);
    CHECK(video.Capacity() != 1 * kMb);
    CHECK(waits_on);
}

TEST_CASE("supervisor: a monitor no display shows yet is waited for, at startup too") {
    // An engine started at sign-in before any display was lit: CreateForMonitor refused the primary
    // monitor with E_INVALIDARG, and the startup build's fatal Open() exited the engine for the day.
    Ring video;
    video.Init(1024 * 1024, 64 * 1024);
    PipelineSupervisor sup(60, 10000, 2, &video, EncoderOptions{}, false, CaptureTarget{});
    DarkDisplayCapture::Counts counts;
    UseMadeUpGpu(sup);
    sup.SetCaptureFactory([&] { return std::make_unique<DarkDisplayCapture>(counts); });
    std::atomic<int> probes{0};
    sup.SetDisplayProbe([&] {
        ++probes;
        return counts.lit.load();
    });
    std::atomic<int> encoders{0};
    sup.SetEncoderFactory([&](EncoderBackend) -> std::unique_ptr<IVideoEncoder> {
        ++encoders;
        return nullptr;
    });

    sup.Start([](const IVideoEncoder::AccessUnit&, const Tick&) {}, /*initial_armed=*/true);
    CHECK(counts.fatal_opens.load() == 0);
    REQUIRE(WaitFor([&] { return sup.Rebuilding() && probes.load() > 0; }, std::chrono::seconds(4)));
    // While dark, each second costs the probe only: no capture open, no encoder.
    const int opens_while_dark = counts.try_opens.load();
    std::this_thread::sleep_for(std::chrono::milliseconds(2200));
    CHECK(probes.load() >= 2);
    CHECK(counts.try_opens.load() == opens_while_dark);
    CHECK(encoders.load() == 0);

    counts.lit = true;
    CHECK(WaitFor([&] { return counts.try_opens.load() > opens_while_dark; }, std::chrono::seconds(3)));
    CHECK(counts.fatal_opens.load() == 0);
    sup.Stop();
}

TEST_CASE("supervisor: a display going dark pauses an outage and keeps its cause") {
    // A GPU that hangs often takes its display with it. The wait for the display used to end the
    // outage, so one that went on afterwards started over without its cause.
    using namespace std::chrono_literals;
    Ring video;
    video.Init(1024 * 1024, 64 * 1024);
    DarkDisplayCapture::Counts counts;
    std::atomic<int> changes{0};
    PipelineSupervisor sup(60, 10000, 2, &video, EncoderOptions{}, false, CaptureTarget{});
    UseMadeUpGpu(sup);
    sup.SetCaptureFactory([&] { return std::make_unique<DarkDisplayCapture>(counts); });
    sup.SetDisplayProbe([&] { return counts.lit.load(); });
    sup.SetEncoderFactory([](EncoderBackend) -> std::unique_ptr<IVideoEncoder> { return nullptr; });
    sup.SetOutageCallback([&] { ++changes; });

    sup.Start([](const IVideoEncoder::AccessUnit&, const Tick&) {}, /*initial_armed=*/true);
    REQUIRE(WaitFor([&] { return sup.WaitingForTarget(); }, 4s));
    CHECK_FALSE(sup.CurrentOutage());  // a dark display alone is no outage
    CHECK(changes.load() == 0);

    counts.lit = true;  // from here every build fails
    REQUIRE(WaitFor([&] { return sup.CurrentOutage().has_value(); }, 5s));
    CHECK(changes.load() == 1);
    const RecordingOutage began{std::chrono::steady_clock::now() - 100s, true};
    sup.TestSetOutage(began);

    counts.lit = false;
    REQUIRE(WaitFor([&] { return sup.WaitingForTarget(); }, 12s));
    std::this_thread::sleep_for(2s);
    const auto dark = sup.CurrentOutage();
    CHECK(changes.load() == 2);

    counts.lit = true;
    REQUIRE(WaitFor([&] { return !sup.WaitingForTarget(); }, 5s));
    const auto after = sup.CurrentOutage();
    CHECK(WaitFor([&] { return changes.load() == 3; }, 2s));  // whoever tells the user looks again
    REQUIRE(dark);
    REQUIRE(after);
    CHECK(after->gpu);
    CHECK(after->since - began.since >= 2s);  // the dark time isn't counted
    CHECK(after->since - began.since < 10s);
    sup.Stop();
    CHECK_FALSE(sup.CurrentOutage());
}

TEST_CASE("supervisor: a disarmed start with no display lit waits for the display once armed") {
    // "The game" boots disarmed: the first build fails, Start tears down an empty generation, and
    // the first arm has to wait for the display the same way.
    Ring video;
    video.Init(1024 * 1024, 64 * 1024);
    PipelineSupervisor sup(60, 10000, 2, &video, EncoderOptions{}, false, CaptureTarget{});
    DarkDisplayCapture::Counts counts;
    UseMadeUpGpu(sup);
    sup.SetCaptureFactory([&] { return std::make_unique<DarkDisplayCapture>(counts); });
    std::atomic<int> probes{0};
    sup.SetDisplayProbe([&] {
        ++probes;
        return counts.lit.load();
    });
    sup.SetEncoderFactory([](EncoderBackend) -> std::unique_ptr<IVideoEncoder> { return nullptr; });

    sup.Start([](const IVideoEncoder::AccessUnit&, const Tick&) {}, /*initial_armed=*/false);
    CHECK(counts.fatal_opens.load() == 0);
    CHECK(counts.try_opens.load() == 1);
    std::this_thread::sleep_for(std::chrono::milliseconds(1200));
    CHECK(counts.try_opens.load() == 1);  // disarmed: nothing is opened
    CHECK(probes.load() == 0);

    sup.SetArmed(true);
    REQUIRE(WaitFor([&] { return probes.load() > 0; }, std::chrono::seconds(4)));
    const int opens_while_dark = counts.try_opens.load();
    std::this_thread::sleep_for(std::chrono::milliseconds(1200));
    CHECK(counts.try_opens.load() == opens_while_dark);

    counts.lit = true;
    CHECK(WaitFor([&] { return counts.try_opens.load() > opens_while_dark; }, std::chrono::seconds(3)));
    CHECK(counts.fatal_opens.load() == 0);
    sup.Stop();
}

TEST_CASE("supervisor: a minimized One window target is waited for, not encoded at its title-bar size") {
    // Picking a minimized game opened WGC at 160x28: AMF refused that size and the build fell back to
    // x264 for the rest of the session.
    Ring video;
    video.Init(1024 * 1024, 64 * 1024);
    CaptureTarget target;
    target.mode         = CaptureTarget::Mode::Window;
    target.window.match = L"ombra-test-no-such-program.exe";
    PipelineSupervisor sup(60, 10000, 2, &video, EncoderOptions{}, false, target);
    UseMadeUpGpu(sup);
    sup.SetCaptureFactory([] { return std::make_unique<ClosedWindowCapture>(/*minimized=*/true); });
    std::atomic<int> encoders{0};
    sup.SetEncoderFactory([&](EncoderBackend) -> std::unique_ptr<IVideoEncoder> {
        ++encoders;
        return nullptr;
    });
    std::atomic<bool> fell_back{false};
    sup.SetEncoderFallbackCallback([&](const std::string&) { fell_back = true; });

    sup.Start([](const IVideoEncoder::AccessUnit&, const Tick&) {}, /*initial_armed=*/true);
    REQUIRE(WaitFor([&] { return sup.Rebuilding(); }, std::chrono::seconds(3)));
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));  // at least one 1 s poll
    CHECK(sup.Rebuilding());
    CHECK(encoders.load() == 0);
    CHECK_FALSE(fell_back.load());
    sup.Stop();
}

}  // namespace ombra::test
