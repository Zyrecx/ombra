// The pipeline cases both systems run (support/pipeline_rig.h): on Windows with the encoder this PC
// records with, in the "gpu" suite (`ombra-tests --gpu`); on Linux with x264 on a software GPU, always.

#include <doctest/doctest.h>

#include "support/pipeline_rig.h"

#include "ombra/config.h"
#include "ombra/controller.h"
#include "ombra/engine_pipe.h"
#include "ombra/files.h"
#include "ombra/json.h"
#include "ombra/reconfig.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <future>
#include <mutex>
#include <string>
#include <thread>

namespace ombra::test {

// The capture's update interval follows the output framerate: set on the first build and again
// on the fresh source a live capture.framerate change builds.
TEST_CASE("gpu: the capture source is told the output framerate on every build" * doctest::test_suite("gpu")) {
    PipelineRig rig(L"capture-output-fps");
    rig.Start();
    CHECK(rig.scene->output_fps.load() == kFps);

    PipelineSupervisor::SupervisorReconfigParams req;
    req.tier         = ApplyTier::Rebuild;
    req.fps          = 30;
    req.bitrate_kbps = kBitrateKbps;
    req.keyframe_sec = kKeyframeSec;
    REQUIRE(rig.supervisor.RequestReconfigure(req));
    CHECK(rig.scene->output_fps.load() == 30u);
}

TEST_CASE("gpu: a synthetic source through the real pipeline saves a clean constant-rate clip" *
          doctest::test_suite("gpu")) {
    PipelineRig rig(L"basic");
    rig.Start();
    std::this_thread::sleep_for(3500ms);

    REQUIRE(rig.Save(QpcNow()) == SaveOutcome::kSaved);
    const std::wstring file = rig.SavedPath();
    CheckCleanH264(file, 320, 180);

    // 3 s window, IDR every second: the clip starts on the IDR at or before its start.
    const VideoFrames frames = ProbeVideoFrames(file);
    MESSAGE("frames " << frames.count << ", pts " << frames.first_pts_s << ".." << frames.last_pts_s);
    CHECK(frames.first_is_key);
    CHECK(frames.count >= 3 * kFps - 2);
    CHECK(frames.count <= 4 * kFps + 1);
    CHECK(frames.last_pts_s - frames.first_pts_s ==
          doctest::Approx(double(frames.count - 1) / kFps).epsilon(0.01));
    CHECK(rig.scene->opens.load() == 1);
}

// encode.adapter=cpu end to end: x264 on the adapter that drives a display, through the same ring
// and save path as the hardware encoders.
TEST_CASE("gpu: encode.adapter=cpu records through x264 and saves a clean constant-rate clip" *
          doctest::test_suite("gpu")) {
    EncoderOptions opts;
    opts.adapter = "cpu";
    opts.codec   = VideoCodec::AV1;  // the default config: the CPU records H.264 instead
    PipelineRig rig(L"x264-basic", opts);
    rig.Start();
    std::this_thread::sleep_for(3500ms);
    CHECK(rig.supervisor.CurrentEncodeAdapter().backend == EncoderBackend::X264);
    CHECK(rig.supervisor.CurrentParams().codec == VideoCodec::H264);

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
    CHECK(rig.supervisor.RebuildCount() == 0);  // a held-back frame would fault and rebuild
}

TEST_CASE("gpu: audio placed by QPC lines up with video through the real pacer" *
          doctest::test_suite("gpu")) {
    PipelineRig rig(L"av-sync");
    rig.Start();
    rig.StartAudio();

    const int64_t freq = QpcFrequency();
    const int64_t flash = QpcNow() + freq * 3 / 2;
    rig.scene->flash_end_qpc.store(flash + freq * 3 / 10);
    rig.scene->flash_start_qpc.store(flash);
    std::this_thread::sleep_for(3200ms);
    REQUIRE(rig.scene->first_flash_present_qpc.load() != 0);

    REQUIRE(rig.Save(QpcNow() - freq / 5) == SaveOutcome::kSaved);  // audio runs 100 ms behind
    const std::wstring file = rig.SavedPath();
    CheckCleanH264(file, 320, 180);

    const VideoBgra video = DecodeVideoBgra(file);
    REQUIRE(video.FrameCount() > 0);
    size_t white = video.FrameCount();
    for (size_t i = 0; i < video.FrameCount(); ++i) {
        if (CentreLevel(video, i) > 200.0) {
            white = i;
            break;
        }
    }
    REQUIRE_MESSAGE(white < video.FrameCount(), "no white frame in the saved clip");

    const Pcm  pcm   = DecodeAudio(file, 0);
    const auto onset = FirstFrameAbove(pcm, 0.1);
    REQUIRE_MESSAGE(onset.has_value(), "no tone in the saved clip");

    const double video_s = double(white) / kFps;
    const double audio_s = double(*onset) / kRate;
    MESSAGE("first white frame " << video_s * 1000.0 << " ms, tone onset " << audio_s * 1000.0
                                 << " ms, video - audio " << (video_s - audio_s) * 1000.0 << " ms");
    // The pacer picks a presented frame up on its next tick, so video trails by up to one period.
    CHECK(video_s - audio_s >= -0.010);
    CHECK(video_s - audio_s <= 1.0 / kFps + 0.010);
}

// Two changes back to back: with one, "the newest parameters" and "this segment's parameters" are
// the same answer, so a save muxing a stale SPS/PPS would still pass.
TEST_CASE("gpu: a resolution change reopens the encoder and the next save is at the new size" *
          doctest::test_suite("gpu")) {
    PipelineRig rig(L"resolution");
    rig.Start();
    std::this_thread::sleep_for(1500ms);

    rig.scene->width.store(480);
    rig.scene->height.store(270);
    REQUIRE(WaitFor([&] { return rig.supervisor.ResolutionChangeCount() >= 1; }, 5000ms));
    std::this_thread::sleep_for(1500ms);
    rig.scene->width.store(256);
    rig.scene->height.store(144);
    REQUIRE(WaitFor([&] { return rig.supervisor.ResolutionChangeCount() >= 2; }, 5000ms));
    std::this_thread::sleep_for(2000ms);

    REQUIRE(rig.Save(QpcNow()) == SaveOutcome::kSaved);
    const std::wstring file = rig.SavedPath();
    // The 3 s window reaches back past the second change; Pin() stops at its barrier.
    CheckCleanH264(file, 256, 144);
    const VideoFrames frames = ProbeVideoFrames(file);
    MESSAGE("frames after the second change " << frames.count);
    CHECK(frames.first_is_key);
    CHECK(frames.count >= kFps);
    CHECK(frames.count <= 5 * kFps / 2);
    CHECK(rig.ring.BarrierCount() == 2);
    CHECK(rig.scene->opens.load() == 1);  // a reopen recreates the source in place, not a rebuild
    CHECK(rig.supervisor.RebuildCount() == 0);
}

// A size that comes back inside the debounce must not cost the buffer: a reopen would cut a barrier
// and a save can't reach past one. Then the same size again settles from zero and does reopen.
TEST_CASE("gpu: a resolution change that reverses inside the debounce keeps the buffer" *
          doctest::test_suite("gpu")) {
    PipelineRig rig(L"resolution-reverted");
    rig.Start();
    std::this_thread::sleep_for(1000ms);
    const size_t barriers = rig.ring.BarrierCount();

    rig.scene->width.store(480);
    rig.scene->height.store(270);
    std::this_thread::sleep_for(100ms);  // kResizeSettleDelay is 400 ms
    rig.scene->width.store(320);
    rig.scene->height.store(180);
    std::this_thread::sleep_for(1500ms);
    CHECK(rig.supervisor.ResolutionChangeCount() == 0);
    CHECK(rig.ring.BarrierCount() == barriers);

    rig.scene->width.store(480);
    rig.scene->height.store(270);
    CHECK(WaitFor([&] { return rig.supervisor.ResolutionChangeCount() == 1; }, 5000ms));
}

// A size that flaps faster than the watchdog polls: most polls see the same pending size, but it
// never held still, so nothing has settled.
TEST_CASE("gpu: a resolution that flaps between watchdog polls never settles" *
          doctest::test_suite("gpu")) {
    PipelineRig rig(L"resolution-flap");
    rig.Start();
    std::this_thread::sleep_for(1000ms);
    const size_t barriers = rig.ring.BarrierCount();

    const auto until = std::chrono::steady_clock::now() + 4000ms;
    while (std::chrono::steady_clock::now() < until) {
        rig.scene->width.store(480);
        rig.scene->height.store(270);
        std::this_thread::sleep_for(130ms);
        rig.scene->width.store(320);
        rig.scene->height.store(180);
        std::this_thread::sleep_for(50ms);
    }
    std::this_thread::sleep_for(600ms);
    CHECK(rig.supervisor.ResolutionChangeCount() == 0);
    CHECK(rig.ring.BarrierCount() == barriers);
}

// The cursor setting changing while a build has the source open but hasn't published it: the
// reconfigure finds no capture to apply to, so the build has to pick the value up.
TEST_CASE("gpu: a cursor change during a pipeline build reaches the new capture" *
          doctest::test_suite("gpu")) {
    PipelineRig rig(L"cursor-during-build");
    rig.scene->on_opened = [&rig] {
        PipelineSupervisor::SupervisorReconfigParams req{};
        req.tier           = ApplyTier::Free;
        req.capture_cursor = false;
        rig.supervisor.RequestReconfigure(req);
    };
    rig.Start();
    CHECK(rig.scene->opens.load() >= 1);
    CHECK_FALSE(rig.scene->cursor.load());
}

// capture.resolution end to end: FrameScaler between the source and the encoder, through a source
// resize (a new scaler on the reopen) and a live reconfigure. The scene stays white, so a frame the
// encoder read before the scale pass landed, or a draw that missed the edges, decodes dark.
TEST_CASE("gpu: capture.resolution scales the encoded size, keeps the aspect, and follows resizes" *
          doctest::test_suite("gpu")) {
    PipelineRig rig(L"scaled");
    rig.scene->width.store(2560);
    rig.scene->height.store(1600);
    rig.scene->flash_start_qpc.store(1);
    rig.scene->flash_end_qpc.store(INT64_MAX);
    UseFreshSlotMarker(*rig.scene);
    rig.supervisor.SetCaptureResolution("1080p");
    rig.Start();

    auto check_save = [&](uint32_t w, uint32_t h) {
        std::this_thread::sleep_for(2500ms);
        REQUIRE(rig.Save(QpcNow()) == SaveOutcome::kSaved);
        const std::wstring file = rig.SavedPath();
        CheckCleanH264(file, w, h);
        CHECK(rig.supervisor.CurrentParams().width == w);
        CHECK(rig.supervisor.CurrentParams().height == h);
        const VideoBgra video = DecodeVideoBgra(file, 8);
        REQUIRE(video.FrameCount() == 8);
        CheckAllWhite(video);
    };

    check_save(1728, 1080);  // 16:10 at 1080p: no bars, no squash
    CHECK(rig.supervisor.CurrentParams().source_width == 2560);

    rig.scene->width.store(2560);
    rig.scene->height.store(1440);
    REQUIRE(WaitFor([&] { return rig.supervisor.ResolutionChangeCount() >= 1; }, 5000ms));
    check_save(1920, 1080);
    CHECK(rig.supervisor.RebuildCount() == 0);

    PipelineSupervisor::SupervisorReconfigParams req;
    req.tier               = ApplyTier::Rebuild;
    req.fps                = kFps;
    req.bitrate_kbps       = kBitrateKbps;
    req.keyframe_sec       = kKeyframeSec;
    req.capture_resolution = "720p";
    REQUIRE(rig.supervisor.RequestReconfigure(req));
    check_save(1280, 720);

    req.capture_resolution = "native";  // back to no scaler at all
    REQUIRE(rig.supervisor.RequestReconfigure(req));
    check_save(2560, 1440);
}

TEST_CASE("gpu: a save racing a pipeline rebuild still writes a clean clip" * doctest::test_suite("gpu")) {
    PipelineRig rig(L"save-vs-rebuild");
    rig.Start();
    std::this_thread::sleep_for(2500ms);

    PipelineSupervisor::SupervisorReconfigParams req;
    req.tier         = ApplyTier::Rebuild;
    req.fps          = kFps;
    req.bitrate_kbps = kBitrateKbps;
    req.keyframe_sec = kKeyframeSec;

    const int64_t t_end = QpcNow();
    auto          save  = std::async(std::launch::async, [&] { return rig.Save(t_end); });
    const bool    rebuilt = rig.supervisor.RequestReconfigure(req);
    const SaveOutcome outcome = save.get();

    CHECK(rebuilt);
    REQUIRE(outcome == SaveOutcome::kSaved);
    CheckCleanH264(rig.SavedPath(), 320, 180);
    CHECK(ProbeVideoFrames(rig.SavedPath()).first_is_key);
    CHECK(rig.scene->opens.load() == 2);

    // The rebuilt generation records and saves normally.
    std::this_thread::sleep_for(2000ms);
    rig.ctx.out_path = TestOutputPath(L"pipeline\\save-vs-rebuild-after.mp4");
    REQUIRE(rig.Save(QpcNow()) == SaveOutcome::kSaved);
    CheckCleanH264(rig.SavedPath(), 320, 180);
}

TEST_CASE("gpu: a device fault rebuilds the pipeline and a save runs on over it" * doctest::test_suite("gpu")) {
    PipelineRig rig(L"fault");
    rig.ctx.buffer_seconds = 20.0;
    rig.scene->window_id   = 1;
    bool same_window       = true;
    SUBCASE("the same window comes back") {}
    SUBCASE("the window went with the GPU: only the new source's side") { same_window = false; }
    rig.Start();
    std::this_thread::sleep_for(1500ms);

    if (!same_window) rig.scene->window_id = 0;
    rig.supervisor.TestInjectDeviceRemoved();
    REQUIRE(WaitFor([&] { return rig.supervisor.RebuildCount() >= 1; }, 10000ms));
    CHECK(rig.supervisor.FaultCount() == 1);
    std::this_thread::sleep_for(2000ms);

    const ReplaySaveResult r = rig.SaveFiles(QpcNow());
    REQUIRE(r.outcome == SaveOutcome::kSaved);
    REQUIRE(r.paths.size() == 1);
    CheckCleanH264(r.path, 320, 180);
    const VideoFrames frames = ProbeVideoFrames(r.path);
    CHECK(frames.first_is_key);
    // 1.5 s before the fault, 2 s after it, and the break between.
    CHECK((r.seconds > 3.0) == same_window);
    CHECK(frames.last_pts_s - frames.first_pts_s == doctest::Approx(r.seconds).epsilon(0.02));
    CHECK(rig.scene->opens.load() == 2);
    CHECK(rig.ring.BarrierCount() == 1);
}

// The capture item closing (window gone, display detached) takes the same rebuild path as a device
// fault, and each rebuild drops exactly one barrier. A save reaches back over the fault only.
TEST_CASE("gpu: a closed capture item rebuilds, then a device fault rebuilds again" *
          doctest::test_suite("gpu")) {
    PipelineRig rig(L"item-closed");
    rig.ctx.buffer_seconds = 20.0;
    rig.Start();
    std::this_thread::sleep_for(1500ms);

    rig.supervisor.TestInjectItemClosed();
    REQUIRE(WaitFor([&] { return rig.supervisor.RebuildCount() >= 1; }, 10000ms));
    CHECK(rig.ring.BarrierCount() == 1);
    CHECK(rig.supervisor.FaultCount() == 0);  // a closed item is expected, not a fault
    const uint64_t ticks = rig.supervisor.CurrentTicksSubmitted();
    std::this_thread::sleep_for(1500ms);
    CHECK(rig.supervisor.CurrentTicksSubmitted() > ticks);

    rig.supervisor.TestInjectDeviceRemoved();
    REQUIRE(WaitFor([&] { return rig.supervisor.RebuildCount() >= 2; }, 10000ms));
    CHECK(rig.ring.BarrierCount() == 2);
    CHECK(rig.supervisor.FaultCount() == 1);
    std::this_thread::sleep_for(2000ms);

    const ReplaySaveResult r = rig.SaveFiles(QpcNow());
    REQUIRE(r.outcome == SaveOutcome::kSaved);
    REQUIRE(r.paths.size() == 1);
    CheckCleanH264(r.path, 320, 180);
    CHECK(r.seconds > 3.0);
    CHECK(rig.scene->opens.load() == 3);
}

// Pins PipelineSupervisor::BuildGeneration's contract that a capture-open failure during a rebuild
// (fatal_open=false) retries on the capped backoff instead of taking the process down, now that
// Capture has a TryOpen() counterpart to Encoder::TryOpen (capture.h/.cpp). SyntheticCapture never
// died even before this fix -- what this proves is the supervisor's plumbing (BuildGeneration
// calling TryOpen, reading FaultReason(), and RebuildWithBackoff retrying on a real fault, not just
// the routine "target not found" case it already handled). The real Capture::Open() die() paths
// (no NVIDIA adapter, a failing D3D11CreateDevice) stay unverified here by construction -- a
// synthetic source can't reproduce them without a real adapter loss.

TEST_CASE("gpu: a capture-open fault during rebuild backs off and retries instead of dying" *
          doctest::test_suite("gpu")) {
    PipelineRig rig(L"capture-open-fault");
    rig.Start();
    std::this_thread::sleep_for(1500ms);

    rig.scene->fail_next_opens.store(2);
    rig.supervisor.TestInjectDeviceRemoved();
    REQUIRE(WaitFor([&] { return rig.scene->fail_next_opens.load() == 0; }, 10000ms));
    REQUIRE(WaitFor([&] { return rig.supervisor.RebuildCount() >= 1; }, 15000ms));
    std::this_thread::sleep_for(2000ms);

    REQUIRE(rig.Save(QpcNow()) == SaveOutcome::kSaved);
    CheckCleanH264(rig.SavedPath(), 320, 180);
    // opens only counts successful Open()s (SyntheticScene's fetch_add sits past the injected
    // early-return) -- the initial open plus the rebuild's third, finally-successful attempt.
    CHECK(rig.scene->opens.load() == 2);
}

// Game mode between games: a disarm that lasts a whole buffer length frees the ring (and the gate
// main.cpp builds suspends the audio hub); re-arming records into fresh memory and saves cleanly.
// The released ring has no barriers left, so this also checks the re-arm barrier carries the new
// segment's SPS/PPS.
TEST_CASE("gpu: a ring released after a long disarm records and saves cleanly after re-arm" *
          doctest::test_suite("gpu")) {
    PipelineRig rig(L"release_rearm");
    rig.ring.SetMaxAge(RingMaxAgeQpc(rig.ctx.buffer_seconds));  // 3 s + 2 s, as the engine sets it
    std::atomic<int> released{0};
    rig.supervisor.SetRingReleaseCallbacks(
        [&] {
            released.fetch_add(1);
            rig.audio.SetSuspended(true);
        },
        [&] { rig.audio.SetSuspended(false); });
    rig.Start();
    std::this_thread::sleep_for(2000ms);
    CHECK(rig.ring.CommittedBytes() > 0);

    rig.supervisor.SetArmed(false);
    // Wait on the callback, not RingReleased(): the ring reads released before the watchdog has
    // run the callback (supervisor.cpp, ReleaseIfIdle then on_ring_released_).
    REQUIRE(WaitFor([&] { return released.load() == 1; }, 10000ms));
    CHECK(rig.supervisor.RingReleased());
    CHECK(rig.ring.CommittedBytes() == 0);
    CHECK(rig.audio.Suspended());
    CHECK(WaitFor([&] { return rig.audio.LiveBytes() == 0; }, 1000ms));

    rig.supervisor.SetArmed(true);
    CHECK_FALSE(rig.audio.Suspended());
    std::this_thread::sleep_for(3500ms);
    CHECK_FALSE(rig.ring.Released());

    REQUIRE(rig.Save(QpcNow()) == SaveOutcome::kSaved);
    const std::wstring file = rig.SavedPath();
    CheckCleanH264(file, 320, 180);
    const VideoFrames frames = ProbeVideoFrames(file);
    MESSAGE("after re-arm: frames " << frames.count);
    CHECK(frames.first_is_key);
    CHECK(frames.count >= 2 * kFps - 2);
    CHECK(released.load() == 1);  // not released again while armed
}

// The pipe's save_now against real footage: the handler's own save_in_flight claim, the path it
// reports, and the SaveContext fields get_status reads afterwards. The other request types are
// covered headless (engine_pipe_tests.cpp).
TEST_CASE("gpu: save_now through the pipe handler saves the footage and reports its path" *
          doctest::test_suite("gpu")) {
    PipelineRig rig(L"pipe-save-now");
    BufferController controller(&rig.supervisor);
    rig.ctx.controller = &controller;
    rig.Start();
    std::this_thread::sleep_for(3500ms);

    Config    cfg{};
    JsonValue req = JsonValue::MakeObject();
    req.Set("type", JsonValue::MakeStr("save_now"));
    JsonValue resp;
    {
        StdoutSilencer quiet;
        resp = HandlePipeRequest(req, cfg, rig.supervisor, controller, rig.ctx);
    }
    const JsonValue* saved = resp.Find("saved");
    const JsonValue* path  = resp.Find("path");
    REQUIRE(saved);
    REQUIRE(saved->b);
    REQUIRE(path);
    REQUIRE(path->type == JsonValue::Type::String);
    const std::wstring file = rig.SavedPath();
    CHECK(path->str == NarrowUtf8(file));
    CHECK_FALSE(rig.ctx.save_in_flight.load());
    {
        std::lock_guard<std::mutex> lock(rig.ctx.last_save_mutex);
        CHECK(rig.ctx.last_save_qpc > 0);
    }
    CheckCleanH264(file, 320, 180);
}

// Each apply tier against a running pipeline, with a save after every change that moves footage:
// Free changes nothing in flight, Rebuild cuts a segment the save spans cleanly, Realloc is refused
// while a save holds a pin and drops the buffer otherwise, and buffer.storage switches the ring to a
// file and back (a Realloc once re-Inited a file-backed ring as RAM).
TEST_CASE("gpu: each live-apply tier on a running pipeline leaves saves working" *
          doctest::test_suite("gpu")) {
    PipelineRig rig(L"apply-tiers");
    BufferController controller(&rig.supervisor);
    rig.ctx.controller = &controller;
    rig.Start();
    std::this_thread::sleep_for(3000ms);

    Config cfg{};
    cfg.capture_framerate   = kFps;
    cfg.encode_bitrate_kbps = kBitrateKbps;
    cfg.encode_keyframe_sec = kKeyframeSec;
    cfg.buffer_seconds      = 3.0;
    auto apply = [&](JsonValue patch) {
        return ApplyLiveConfig(cfg, patch, rig.supervisor, controller, rig.ctx, rig.ring);
    };
    // The rig opens H.264; the first Rebuild-tier apply reopens with cfg's encode.video_codec
    // (AV1 by default), so the saves after it also cover a live codec switch.
    auto save_now = [&] {
        REQUIRE(rig.Save(QpcNow()) == SaveOutcome::kSaved);
        const bool av1 = rig.supervisor.CurrentParams().codec == VideoCodec::AV1;
        CheckCleanVideo(rig.SavedPath(), 320, 180, av1 ? "av1" : "h264");
    };

    {
        const uint64_t rebuilds = rig.supervisor.RebuildCount();
        JsonValue      patch    = JsonValue::MakeObject();
        patch.Set("output.filename", JsonValue::MakeStr("tiers_free_{game}.mp4"));
        const LiveApplyResult res = apply(std::move(patch));
        CHECK(res.ok);
        CHECK(res.tier == ApplyTier::Free);
        CHECK_FALSE(res.buffer_dropped);
        CHECK(rig.supervisor.RebuildCount() == rebuilds);
        CHECK(rig.ctx.output_filename == "tiers_free_{game}.mp4");
    }
    {
        const uint64_t rebuilds = rig.supervisor.RebuildCount();
        JsonValue      patch    = JsonValue::MakeObject();
        patch.Set("encode.preset", JsonValue::MakeStr("p3"));
        const LiveApplyResult res = apply(std::move(patch));
        CHECK(res.ok);
        CHECK(res.tier == ApplyTier::Free);
        CHECK_FALSE(res.buffer_dropped);
        CHECK(rig.supervisor.RebuildCount() == rebuilds);
        // The running encoder takes it between two ticks, or (one that can't change it live) is
        // reopened at it: either way it runs p3 within a few watchdog polls.
        const auto deadline = std::chrono::steady_clock::now() + 2s;
        while (rig.supervisor.RunningPreset() != 3 && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(20ms);
        CHECK(rig.supervisor.RunningPreset() == 3);
        CHECK(rig.supervisor.RebuildCount() == rebuilds);
        std::this_thread::sleep_for(1000ms);
        save_now();
    }
    {
        const uint64_t rebuilds = rig.supervisor.RebuildCount();
        JsonValue      patch    = JsonValue::MakeObject();
        patch.Set("encode.keyframe_sec", JsonValue::MakeNum(2.0));
        const LiveApplyResult res = apply(std::move(patch));
        CHECK(res.ok);
        CHECK(res.tier == ApplyTier::Rebuild);
        CHECK_FALSE(res.buffer_dropped);
        CHECK(rig.supervisor.RebuildCount() > rebuilds);
        std::this_thread::sleep_for(2000ms);
        save_now();
    }
    JsonValue longer = JsonValue::MakeObject();
    longer.Set("buffer.seconds", JsonValue::MakeNum(5.0));
    {
        std::this_thread::sleep_for(2500ms);
        RingPin pin = rig.ring.Pin(0, QpcNow());
        REQUIRE_FALSE(pin.empty());
        const LiveApplyResult res = apply(longer);
        CHECK_FALSE(res.ok);
        CHECK_FALSE(res.error.empty());
        pin.Unpin();
    }
    {
        const size_t          capacity = rig.ring.Capacity();
        const LiveApplyResult res      = apply(longer);
        CHECK(res.ok);
        CHECK(res.tier == ApplyTier::Realloc);
        CHECK(res.buffer_dropped);
        CHECK(rig.ring.Capacity() != capacity);
        std::this_thread::sleep_for(2500ms);
        save_now();
    }
    const std::wstring ring_file = TestOutputPath(L"pipeline\\apply-tiers-ring.dat");
    {
        RemoveFile(ring_file);
        JsonValue patch = JsonValue::MakeObject();
        patch.Set("buffer.storage", JsonValue::MakeStr("file"));
        patch.Set("buffer.file_path", JsonValue::MakeStr(NarrowUtf8(ring_file)));
        const LiveApplyResult res = apply(std::move(patch));
        CHECK(res.ok);
        CHECK(cfg.buffer_storage == "file");
        CHECK(LookAtFile(ring_file).has_value());
        std::this_thread::sleep_for(2500ms);
        save_now();
    }
    {
        JsonValue patch = JsonValue::MakeObject();
        patch.Set("buffer.storage", JsonValue::MakeStr("ram"));
        const LiveApplyResult res = apply(std::move(patch));
        CHECK(res.ok);
        CHECK(cfg.buffer_storage == "ram");
        std::this_thread::sleep_for(2500ms);
        save_now();
    }
}

}  // namespace ombra::test
