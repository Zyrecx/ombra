// HandlePipeRequest (engine_pipe.h) against an unstarted, disarmed supervisor: every request the
// engine answers that doesn't need footage, with no GPU and no named pipe. A save against real
// footage is the gpu suite's ("gpu: save_now through the pipe handler ...").
//
// tray and autotune_ctx stay null throughout: a null Tray is what keeps a capture.monitors change
// from self-restarting (EngineSelfRestart would relaunch this test binary), and a null
// AutotuneContext refuses engine.autotune instead of spawning capturebench.

#include <doctest/doctest.h>

#include "ombra/addon_catalog.h"
#include "ombra/addon_host.h"
#include "ombra/config.h"
#include "ombra/child_process.h"
#include "ombra/clip.h"
#include "ombra/conditions.h"
#include "ombra/controller.h"
#include "ombra/displays_down.h"
#include "ombra/engine_loop.h"
#include "ombra/engine_pipe.h"
#include "ombra/engine_pipe_system.h"
#include "ombra/files.h"
#include "ombra/games.h"
#include "ombra/json.h"
#include "ombra/paths.h"
#include "ombra/pipe_caller.h"
#include "ombra/ring.h"
#include "ombra/save.h"
#include "ombra/supervisor.h"
#include "ombra/util.h"
#include "support/test_env.h"

#ifdef _WIN32
#include "ombra/pipe.h"
#else
#include <unistd.h>
#endif

#include <algorithm>
#include <cerrno>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <thread>
#include <vector>

namespace ombra::test {

namespace {

class HandlerRig {
public:
    HandlerRig() : supervisor(60, 10000, 2, &ring), controller(&supervisor) {
        ring.Init(1u << 20, 64u << 10);
        supervisor.SetArmed(false);
        save_ctx.ring       = &ring;
        save_ctx.supervisor = &supervisor;
        save_ctx.controller = &controller;
        save_ctx.markers    = &markers;
        api.clips           = &app_clips;
    }

    JsonValue Request(const std::string& type, JsonValue fields = JsonValue::MakeObject()) {
        fields.Set("type", JsonValue::MakeStr(type));
        return HandlePipeRequest(fields, cfg, supervisor, controller, save_ctx, StartupGpuSummary{},
                                 nullptr, nullptr, nullptr, nullptr, &raw_store, nullptr, nullptr, {},
                                 PipeSurface::kInternal, &api);
    }

    JsonValue ApiRequest(const std::string& type, JsonValue fields = JsonValue::MakeObject(),
                         const PipeCaller* caller = nullptr) {
        fields.Set("type", JsonValue::MakeStr(type));
        return HandlePipeRequest(fields, cfg, supervisor, controller, save_ctx, StartupGpuSummary{},
                                 nullptr, nullptr, nullptr, nullptr, &raw_store, nullptr, nullptr, {},
                                 PipeSurface::kApi, &api, caller);
    }

    JsonValue SetConfig(JsonValue patch) {
        JsonValue req = JsonValue::MakeObject();
        req.Set("config", std::move(patch));
        return Request("set_config", std::move(req));
    }

    Config             cfg{};
    RawConfigMap       raw_store;
    Ring               ring;
    PipelineSupervisor supervisor;
    BufferController   controller;
    MarkerTimeline     markers;
    SaveContext        save_ctx;
    AppClips           app_clips;
    PipeApi            api;
};

bool IsBool(const JsonValue* v, bool want) {
    return v && v->type == JsonValue::Type::Bool && v->b == want;
}

bool IsThere(const std::wstring& path) { return LookAtFile(path).has_value(); }

// For a host whose add-ons never start.
bool ServeNothing(WakeEvent::NativeHandle pipe, PipeCaller) {
#ifdef _WIN32
    CloseHandle(pipe);
#else
    close(pipe);
#endif
    return false;
}

}  // namespace

TEST_CASE("ScreenshotPathsFor: the fallback keeps the name and the game folder") {
    const auto folder_of = [](const std::wstring& p) { return p.substr(0, p.find_last_of(kPathSeparator)); };
    const auto name_of = [](const std::wstring& p) { return p.substr(p.find_last_of(kPathSeparator) + 1); };

    const std::wstring clips = L"Z:clips", fallback = L"C:fallback";
    const auto with_game = ScreenshotPathsFor(clips, fallback, L"League", true, 0);
    CHECK(folder_of(with_game.path) == JoinPath(clips, L"League"));
    CHECK(folder_of(with_game.fallback) == JoinPath(fallback, L"League"));
    CHECK(name_of(with_game.path) == name_of(with_game.fallback));
    CHECK(name_of(with_game.path).ends_with(L".png"));

    const auto no_folders = ScreenshotPathsFor(clips, fallback, L"League", false, 0);
    CHECK(folder_of(no_folders.path) == clips);
    CHECK(folder_of(no_folders.fallback) == fallback);

    CHECK(ScreenshotPathsFor(clips, L"", L"League", true, 0).fallback.empty());
}

TEST_CASE("ScreenshotPathIn: a taken name gets the shot's number before its extension") {
    const std::wstring dir = TestOutputPath(L"shot-names.d");
    std::filesystem::create_directories(dir);
    CHECK(ScreenshotPathIn(dir, L"free.png", 7) == JoinPath(dir, L"free.png"));
    std::ofstream(std::filesystem::path(JoinPath(dir, L"a.b.png"))) << "x";
    CHECK(ScreenshotPathIn(dir, L"a.b.png", 7) == JoinPath(dir, L"a.b_007.png"));
    std::filesystem::remove_all(dir);
}

namespace {

// One job through the real worker; returns the toasts it asked for.
std::vector<std::wstring> ScreenshotToasts(const std::wstring& path, const std::wstring& fallback,
                                           std::vector<uint8_t> bgra, const std::wstring& name = {},
                                           const std::vector<std::wstring>& last_resorts = {},
                                           LastResort* went_to = nullptr) {
    std::vector<std::wstring> toasts;
    ScreenshotContext ctx;
    ctx.notify = [&](const wchar_t* event, const LastResort& last_resort) {
        toasts.emplace_back(event);
        if (went_to) *went_to = last_resort;
    };
    ctx.last_resorts = [&](uint64_t) { return last_resorts; };
    ctx.job_paths = {path, fallback, name, 0};
    ctx.job_width = ctx.job_height = 2;
    ctx.job_row_pitch = 8;
    ctx.job_bgra = std::move(bgra);
    ctx.job_ready = true;
    ctx.running = false;  // the worker finishes the job, then leaves
    ScreenshotWorkerLoop(&ctx);
    return toasts;
}

}  // namespace

TEST_CASE("screenshot worker: a success, a failure and a fallback each tell the user (the callee gates them)") {
    const std::vector<uint8_t> pixels(16, 0x80);
    const std::wstring blocker = TestOutputPath(L"shot_blocker");
    std::ofstream(std::filesystem::path(blocker)) << "a file, not a folder";
    const std::wstring dead = JoinPath(JoinPath(blocker, L"clips"), L"a.png");
    const std::wstring good = TestOutputPath(L"shot_good.png");
    const std::wstring other = TestOutputPath(L"shot_fallback.png");
    RemoveFile(good);
    RemoveFile(other);

    CHECK(ScreenshotToasts(good, other, pixels) == std::vector<std::wstring>{L"shot_saved"});
    CHECK(IsThere(good));

    CHECK(ScreenshotToasts(dead, other, pixels) == std::vector<std::wstring>{L"shot_elsewhere"});
    CHECK(IsThere(other));

    // Both refuse it: the first drive that takes it, in the same game folder.
    const std::wstring last = TestOutputPath(L"shot_last_resort");
    LastResort went_to;
    CHECK(ScreenshotToasts(dead, dead, pixels, JoinPath(L"League", L"a.png"), {blocker, last}, &went_to) ==
          std::vector<std::wstring>{L"shot_elsewhere"});
    CHECK(went_to.folder == last);
    CHECK(IsThere(JoinPath(JoinPath(last, L"League"), L"a.png")));
    // An explicit path (no name) goes nowhere else.
    CHECK(ScreenshotToasts(dead, L"", pixels, L"", {last}) == std::vector<std::wstring>{L"shot_failed"});

    CHECK(ScreenshotToasts(dead, L"", pixels) == std::vector<std::wstring>{L"shot_failed"});
    // The GPU refused the readback (the pacer passes it on empty): no file, and the user hears.
    const std::wstring unwritten = TestOutputPath(L"shot_unwritten.png");
    RemoveFile(unwritten);
    CHECK(ScreenshotToasts(unwritten, other, {}) == std::vector<std::wstring>{L"shot_failed"});
    CHECK_FALSE(IsThere(unwritten));
}

TEST_CASE("engine pipe: an invalid nested raw key is rejected without dropping the buffer") {
    HandlerRig rig;
    JsonValue group = JsonValue::MakeObject();
    group.Set("monitors", JsonValue::MakeBool(false));
    JsonValue patch = JsonValue::MakeObject();
    patch.Set("capture", std::move(group));
    const JsonValue resp = rig.SetConfig(std::move(patch));

    CHECK(IsBool(resp.Find("ok"), false));
    CHECK_FALSE(IsBool(resp.Find("buffer_dropped"), true));
    const JsonValue* accepted = resp.Find("accepted");
    if (accepted)
        for (const JsonValue& key : accepted->arr) CHECK(key.str != "capture.monitors");
}

TEST_CASE("engine pipe: autotune ack clears a result, never a run") {
    HandlerRig rig;
    AutotuneContext ctx;
    const auto ack = [&] {
        JsonValue patch = JsonValue::MakeObject();
        patch.Set("engine.autotune", JsonValue::MakeStr("ack"));
        JsonValue req = JsonValue::MakeObject();
        req.Set("type", JsonValue::MakeStr("set_config"));
        req.Set("config", std::move(patch));
        return HandlePipeRequest(req, rig.cfg, rig.supervisor, rig.controller, rig.save_ctx, StartupGpuSummary{},
                                 nullptr, nullptr, &ctx, nullptr, &rig.raw_store);
    };
    ctx.state = AutotuneContext::State::Running;
    CHECK(IsBool(ack().Find("ok"), false));
    CHECK(ctx.state.load() == AutotuneContext::State::Running);
    ctx.state = AutotuneContext::State::Done;
    CHECK(IsBool(ack().Find("ok"), true));
    CHECK(ctx.state.load() == AutotuneContext::State::Idle);
    ctx.state = AutotuneContext::State::Failed;
    CHECK(IsBool(ack().Find("ok"), true));
    CHECK(ctx.state.load() == AutotuneContext::State::Idle);
}

TEST_CASE("engine pipe: get_schema lists every setting") {
    HandlerRig rig;
    const JsonValue  resp     = rig.Request("get_schema");
    const JsonValue* settings = resp.Find("settings");
    REQUIRE(settings);
    REQUIRE(settings->type == JsonValue::Type::Array);
    CHECK(settings->arr.size() == AllSettings().size());
}

TEST_CASE("engine pipe: get_config reports the live Config") {
    HandlerRig rig;
    rig.cfg.buffer_seconds = 42;
    const JsonValue  resp   = rig.Request("get_config");
    const JsonValue* config = resp.Find("config");
    REQUIRE(config);
    const JsonValue* bs = config->Find("buffer.seconds");
    REQUIRE(bs);
    REQUIRE(bs->type == JsonValue::Type::Number);
    CHECK(bs->num == 42);
}

// set_armed is the Instant Replay switch: it sets the controller's user switch, and the controller
// (not the handler) decides on its next poll whether the pipeline records.
TEST_CASE("engine pipe: set_armed flips the Instant Replay switch and get_status reports it") {
    HandlerRig rig;
    const bool before = rig.controller.UserEnabled();
    CHECK(IsBool(rig.Request("get_status").Find("enabled"), before));

    JsonValue req = JsonValue::MakeObject();
    req.Set("armed", JsonValue::MakeBool(!before));
    CHECK(IsBool(rig.Request("set_armed", std::move(req)).Find("ok"), true));
    CHECK(rig.controller.UserEnabled() == !before);
    CHECK(IsBool(rig.Request("get_status").Find("enabled"), !before));
    CHECK(IsBool(rig.Request("get_status").Find("armed"), rig.supervisor.Armed()));

    CHECK(IsBool(rig.Request("set_armed").Find("ok"), false));  // no "armed" field
}

TEST_CASE("engine pipe: unticking the fullscreen flag needs a program, and one never ticked is fine") {
    HandlerRig rig;
    CHECK(IsBool(rig.Request("untick_fullscreen_flag").Find("ok"), false));
    JsonValue fields = JsonValue::MakeObject();
    fields.Set("exe", JsonValue::MakeStr("C:\\Ombra tests\\no such game.exe"));  // nothing to change
    CHECK(IsBool(rig.Request("untick_fullscreen_flag", std::move(fields)).Find("ok"), true));
    const JsonValue status = rig.Request("get_status");
    const JsonValue* exclusive = status.Find("exclusive_fullscreen");
    CHECK((exclusive && exclusive->type == JsonValue::Type::Null));
}

TEST_CASE("engine pipe: get_status lists no conditions while nothing records") {
    HandlerRig rig;
    const JsonValue status = rig.Request("get_status");
    const JsonValue* conditions = status.Find("conditions");
    REQUIRE((conditions && conditions->type == JsonValue::Type::Array));
    CHECK(conditions->arr.empty());
}

TEST_CASE("engine pipe: recording that is down is a condition once it has lasted, while armed") {
    using Clock = std::chrono::steady_clock;
    HandlerRig rig;
    const auto kinds = [&] {
        std::vector<JsonValue> found;
        const JsonValue status = rig.Request("get_status");
        for (const JsonValue& c : status.Find("conditions")->arr)
            if (const JsonValue* kind = c.Find("kind"); kind && kind->str == "recording_down") found.push_back(c);
        return found;
    };
    rig.supervisor.TestSetOutage(RecordingOutage{Clock::now() - std::chrono::seconds(180), true});
    CHECK(kinds().empty());  // disarmed: nothing should be recording
    rig.supervisor.SetArmed(true);
    auto found = kinds();
    REQUIRE(found.size() == 1);
    CHECK(found[0].Find("severity")->str == "danger");
    CHECK(found[0].Find("cause")->str == "gpu");
    CHECK(found[0].Find("seconds")->num >= 180);
    CHECK(found[0].Find("seconds")->num < 200);
    rig.supervisor.TestSetOutage(RecordingOutage{Clock::now() - std::chrono::seconds(30), false});
    found = kinds();
    REQUIRE(found.size() == 1);
    CHECK(found[0].Find("cause")->str == "other");
    rig.supervisor.TestSetOutage(RecordingOutage{Clock::now(), true});  // most are over in seconds
    CHECK(kinds().empty());
    rig.supervisor.TestSetOutage(std::nullopt);
    CHECK(kinds().empty());
}

TEST_CASE("conditions: only known fault codes blame the GPU") {
    for (const char* code : {"GPU removed", "QueryOutput returned no frame within the timeout", "SyncOperation:-21",
                             "EncodeFrameAsync:2", "SyncOperation:1"}) {
        CAPTURE(code);
        CHECK(FaultIsGpu(code));
    }
    for (const char* code : {"", "SubmitInput:5", "SyncOperation:-210", "SyncOperation:-2", "EncodeFrameAsync:1"}) {
        CAPTURE(code);
        CHECK_FALSE(FaultIsGpu(code));
    }
}

TEST_CASE("conditions: an outage pops up over a game only, once, and at most once an hour") {
    using namespace std::chrono_literals;
    const auto t0 = std::chrono::steady_clock::time_point{} + 100h;
    OutageNotices notices;
    bool game = false;
    const auto tick = [&](const RecordingOutage& o, std::chrono::steady_clock::time_point now) {
        return notices.Tick(JudgeDisplays({{1, true, false, o}}, now), now, [&] { return game; });
    };
    const RecordingOutage first{t0, true};
    auto step = tick(first, t0 + 9s);
    CHECK_FALSE(step.note);
    CHECK_FALSE(step.popup);
    step = tick(first, t0 + 10s);  // on the desktop: listed, no popup
    CHECK(step.note);
    CHECK_FALSE(step.popup);
    game = true;  // a game started in the middle of it
    step = tick(first, t0 + 60s);
    CHECK_FALSE(step.note);
    CHECK(step.popup);
    CHECK_FALSE(tick(first, t0 + 61s).popup);
    CHECK_FALSE(tick(first, t0 + 3h).popup);  // once per outage, however long

    const RecordingOutage second{t0 + 30min, true};
    CHECK_FALSE(tick(second, t0 + 30min).note);  // the engine asks when one begins, which ends the last
    step = tick(second, t0 + 31min);  // within the hour: silent, still listed
    CHECK(step.note);
    CHECK_FALSE(step.popup);
    const RecordingOutage third{t0 + 2h, false};
    CHECK_FALSE(tick(third, t0 + 2h).note);
    step = tick(third, t0 + 2h + 10s);
    CHECK(step.note);
    CHECK(step.popup);
}

TEST_CASE("conditions: which displays are down, leaving out one that waits for a picture") {
    using namespace std::chrono_literals;
    const auto now = std::chrono::steady_clock::time_point{} + 100h;
    const DisplayState fine{1, true, false, std::nullopt}, waiting{3, false, true, std::nullopt};
    const DisplayState down{2, false, false, RecordingOutage{now - 60s, false}};
    const DisplayState main_down{1, true, false, RecordingOutage{now - 20s, true}};
    const DisplayState fresh{3, false, false, RecordingOutage{now - 2s, false}};

    CHECK_FALSE(JudgeDisplays({}, now).displays.Any());
    CHECK_FALSE(JudgeDisplays({fine, waiting}, now).displays.Any());

    RecordingDown r = JudgeDisplays({fine, down}, now);
    CHECK(r.displays == DisplaysDown{1, 2, 2, false});
    CHECK(r.displays.Partial());
    CHECK_FALSE(r.gpu);
    CHECK(r.Seconds(now) == doctest::Approx(60));

    r = JudgeDisplays({fine, main_down}, now);
    CHECK(r.displays.primary);
    CHECK(r.gpu);

    r = JudgeDisplays({main_down, down}, now);  // no footage at all only since the later one
    CHECK(r.displays == DisplaysDown{2, 2, 0, false});
    CHECK(r.displays.All());
    CHECK(r.gpu);
    CHECK(r.Seconds(now) == doctest::Approx(20));

    CHECK(JudgeDisplays({down, waiting}, now).displays.All());  // nothing else records
    CHECK(JudgeDisplays({main_down, down, {3, false, false, std::nullopt}}, now).displays == DisplaysDown{2, 3, 0, false});

    r = JudgeDisplays({fine, fresh}, now);
    CHECK_FALSE(r.displays.Any());
    CHECK(r.settling);
}

TEST_CASE("conditions: an outage of some displays is told once, and again when the last one goes") {
    using namespace std::chrono_literals;
    const auto t0 = std::chrono::steady_clock::time_point{} + 100h;
    const RecordingOutage first{t0, true}, second{t0 + 4s, true}, late{t0 + 5min, true};
    OutageNotices notices;
    const auto tick = [&](std::optional<RecordingOutage> a, std::optional<RecordingOutage> b,
                          std::chrono::steady_clock::time_point now) {
        return notices.Tick(JudgeDisplays({{1, true, false, a}, {2, false, false, b}}, now), now, [] { return true; });
    };
    SUBCASE("a hang that takes both, seconds apart, is one notice") {
        CHECK_FALSE(tick(first, second, t0 + 11s).note);  // the second is still too short to call
        const auto step = tick(first, second, t0 + 14s);
        CHECK(step.note);
        CHECK(step.popup);
        CHECK_FALSE(tick(first, second, t0 + 20s).note);
        CHECK_FALSE(tick(std::nullopt, second, t0 + 60s).note);  // one is back: no news
        CHECK_FALSE(tick(std::nullopt, second, t0 + 61s).popup);
    }
    SUBCASE("the other one going down later is a second note, within the popup's hour") {
        CHECK(tick(first, std::nullopt, t0 + 10s).popup);
        CHECK_FALSE(tick(first, std::nullopt, t0 + 2min).note);
        CHECK_FALSE(tick(first, late, t0 + 5min + 9s).note);
        const auto step = tick(first, late, t0 + 5min + 10s);
        CHECK(step.note);
        CHECK_FALSE(step.popup);
    }
}

TEST_CASE("conditions: an outage whose display goes dark for a while is told once") {
    using namespace std::chrono_literals;
    const auto t0 = std::chrono::steady_clock::time_point{} + 100h;
    OutageNotices notices;
    const auto tick = [&](bool waiting, std::optional<RecordingOutage> o, std::chrono::steady_clock::time_point now) {
        return notices.Tick(JudgeDisplays({{1, true, waiting, o}}, now), now, [] { return true; });
    };
    CHECK(tick(false, RecordingOutage{t0, true}, t0 + 10s).note);
    CHECK_FALSE(tick(true, RecordingOutage{t0, true}, t0 + 20s).note);
    const RecordingOutage resumed{t0 + 2h, true};  // the wait moved its start
    CHECK_FALSE(tick(false, resumed, t0 + 2h + 20s).note);
    CHECK_FALSE(tick(false, resumed, t0 + 2h + 21s).popup);
    CHECK_FALSE(tick(false, std::nullopt, t0 + 3h).note);  // over
    CHECK(tick(false, RecordingOutage{t0 + 4h, true}, t0 + 4h + 10s).note);
}

TEST_CASE("conditions: a dark display's paused outage doesn't hide another display's new one") {
    using namespace std::chrono_literals;
    const auto t0 = std::chrono::steady_clock::time_point{} + 100h;
    const RecordingOutage first{t0, true}, again{t0 + 2h, true};
    OutageNotices notices;
    const auto tick = [&](bool a_dark, std::optional<RecordingOutage> b, std::chrono::steady_clock::time_point now) {
        return notices.Tick(JudgeDisplays({{1, true, a_dark, first}, {2, false, false, b}}, now), now, [] { return true; });
    };
    CHECK(tick(false, first, t0 + 10s).note);  // both down
    CHECK_FALSE(tick(true, std::nullopt, t0 + 1min).note);  // one goes dark, the other recovers
    SUBCASE("the recovered one fails again") {
        const auto step = tick(true, again, t0 + 2h + 10s);
        CHECK(step.note);
        CHECK(step.popup);
    }
    SUBCASE("the dark one comes back, still failing") {
        CHECK_FALSE(tick(false, std::nullopt, t0 + 2min).note);
    }
}

TEST_CASE("conditions: frames are judged only when a clip would stutter, and say whose fault") {
    using K = FrameCondition::Kind;
    // Smooth: a game sending nearly every frame, nothing dropped.
    CHECK(JudgeFrames({120, 7200, 300, 0}, 60, true).kind == K::None);
    // Ombra dropped 1.6%: a warning; 5.6%: danger. Dropped counts against the ticks, not frames stored.
    FrameCondition c = JudgeFrames({120, 7086, 40, 114}, 60, true);
    CHECK(c.kind == K::FramesDropped);
    CHECK(c.severity == ConditionSeverity::Warning);
    CHECK(c.dropped_pct == doctest::Approx(1.583).epsilon(0.01));
    CHECK(c.seconds == 120);
    CHECK(JudgeFrames({120, 6800, 40, 400}, 60, true).severity == ConditionSeverity::Danger);
    // Ombra's own drops count whatever the source.
    CHECK(JudgeFrames({120, 6800, 40, 400}, 60, false).kind == K::FramesDropped);
    // The game sent 47 of 60: the game's doing; a display or window repeats when still, so nothing.
    c = JudgeFrames({120, 7200, 1560, 0}, 60, true);
    CHECK(c.kind == K::SourceFps);
    CHECK(c.severity == ConditionSeverity::Warning);
    CHECK(c.sent_fps == doctest::Approx(47));
    CHECK(c.fps == 60);
    CHECK(c.dropped_pct == 0);
    CHECK(JudgeFrames({120, 7200, 1560, 0}, 60, false).kind == K::None);
    CHECK(JudgeFrames({120, 7200, 1560, 0}, 0, true).kind == K::None);
    // Drops win over a slow game: one condition per stutter. Too little footage says nothing.
    CHECK(JudgeFrames({120, 6800, 3000, 400}, 60, true).kind == K::FramesDropped);
    CHECK(JudgeFrames({5, 300, 0, 100}, 60, true).kind == K::None);
    CHECK(JudgeFrames({120, 0, 0, 0}, 60, true).kind == K::None);
}

TEST_CASE("conditions: a slow explicit preset replaces the frame condition it causes") {
    using K = FrameCondition::Kind;
    // Its drops' severity carries over; one entry, not two.
    const FrameCounts dropping{120, 6800, 40, 400};
    FrameCondition c = WithSlowPreset(JudgeFrames(dropping, 60, true), dropping, 7);
    CHECK(c.kind == K::PresetSlow);
    CHECK(c.preset == 7);
    CHECK(c.severity == ConditionSeverity::Danger);
    CHECK(c.dropped_pct == doctest::Approx(5.556).epsilon(0.01));
    CHECK(c.seconds == 120);
    // No drops yet: still there, as a warning.
    const FrameCounts clean{120, 7200, 300, 0};
    c = WithSlowPreset(JudgeFrames(clean, 60, true), clean, 5);
    CHECK(c.kind == K::PresetSlow);
    CHECK(c.severity == ConditionSeverity::Warning);
    CHECK(c.dropped_pct == 0);
    // A slow game's condition gives way to it too.
    const FrameCounts slow_game{120, 7200, 1560, 0};
    CHECK(WithSlowPreset(JudgeFrames(slow_game, 60, true), slow_game, 6).kind == K::PresetSlow);
}

TEST_CASE("engine pipe api: status answers, internal commands don't exist there") {
    HandlerRig rig;
    const JsonValue status = rig.ApiRequest("status");
    CHECK(IsBool(status.Find("replay"), rig.controller.UserEnabled()));
    CHECK(IsBool(status.Find("buffering"), rig.supervisor.Armed()));
    const JsonValue* game = status.Find("game");
    CHECK((game && game->type == JsonValue::Type::Null));
    CHECK(status.Find("buffer_seconds"));
    CHECK_FALSE(status.Find("rss_ws_mb"));

    for (const char* internal :
         {"get_status", "set_config", "shutdown", "update_install", "untick_fullscreen_flag", "check_folder"}) {
        const JsonValue resp = rig.ApiRequest(internal);
        CHECK(IsBool(resp.Find("ok"), false));
        const JsonValue* error = resp.Find("error");
        CHECK((error && error->type == JsonValue::Type::String && error->str == "unknown_type"));
    }
    // ...and the API's names don't exist on the internal surface.
    CHECK(IsBool(rig.Request("status").Find("ok"), false));
}

namespace {

std::string ErrorOf(const JsonValue& resp) {
    const JsonValue* ok = resp.Find("ok");
    const JsonValue* error = resp.Find("error");
    if (!ok || ok->type != JsonValue::Type::Bool || ok->b) return "";
    return error && error->type == JsonValue::Type::String ? error->str : "?";
}

}  // namespace

TEST_CASE("engine pipe api: clip answers only Ombra's command line until consent exists") {
    HandlerRig rig;
    CHECK(ErrorOf(rig.ApiRequest("clip")) == "not_allowed");  // no caller
    PipeCaller app;
    app.app = "Command line";  // the name alone grants nothing
    CHECK(ErrorOf(rig.ApiRequest("clip", JsonValue::MakeObject(), &app)) == "not_allowed");
#ifdef _WIN32
    // The verdict comes from the image: this process (the tests) passes, another program doesn't.
    CHECK(IsCommandLineClient(GetCurrentProcessId(), L""));
    CHECK_FALSE(IsCommandLineClient(0, L"C:\\Windows\\System32\\notepad.exe"));
#endif
}

// A real start waits up to kRecordStartSeconds for footage the rig never makes, so the pipe is
// exercised around a recording started straight through the registry (recording_tests cover the files).
TEST_CASE("engine pipe api: record_start and record_stop: the gate, fields, one per app, the stop's answer") {
    HandlerRig rig;
    rig.save_ctx.out_path    = L"out\\ombra.mp4";
    rig.save_ctx.output_root = NarrowUtf8(TestOutputPath(L"engine-pipe\\record"));
    PipeCaller app;
    app.app = "Command line";  // the name alone grants nothing
    PipeCaller cli = app;
    cli.command_line = true;
    const auto with = [](const char* key, JsonValue value) {
        JsonValue fields = JsonValue::MakeObject();
        fields.Set(key, std::move(value));
        return fields;
    };
    for (const char* type : {"record_start", "record_stop"}) {
        CHECK(ErrorOf(rig.ApiRequest(type)) == "not_allowed");
        CHECK(ErrorOf(rig.ApiRequest(type, JsonValue::MakeObject(), &app)) == "not_allowed");
    }
    CHECK(ErrorOf(rig.ApiRequest("record_start", with("before", JsonValue::MakeNum(-1)), &cli)) == "bad_request");
    CHECK(ErrorOf(rig.ApiRequest("record_start", with("title", JsonValue::MakeNum(1)), &cli)) == "bad_request");
    for (double bad : {0.0, 1.5, -2.0})
        CHECK(ErrorOf(rig.ApiRequest("record_stop", with("recording", JsonValue::MakeNum(bad)), &cli)) == "bad_request");
    CHECK(ErrorOf(rig.ApiRequest("record_stop", with("recording", JsonValue::MakeStr("1")), &cli)) == "bad_request");
    CHECK(ErrorOf(rig.ApiRequest("record_stop", JsonValue::MakeObject(), &cli)) == "not_allowed");  // no registry

    Recordings recordings;
    rig.api.recordings = &recordings;
    // Its thread reads the rig: stopped and waited for even when a REQUIRE ends the test early.
    struct Finish {
        Recordings& r;
        SaveContext& ctx;
        ~Finish() { r.Close(); StopClipsAndWait(&ctx); }
    } finish{recordings, rig.save_ctx};
    CHECK(ErrorOf(rig.ApiRequest("record_stop", JsonValue::MakeObject(), &cli)) == "not_recording");
    const auto listed = [&](const PipeCaller* caller) {
        const JsonValue  status = rig.ApiRequest("status", JsonValue::MakeObject(), caller);
        const JsonValue* list   = status.Find("recordings");
        REQUIRE((list && list->type == JsonValue::Type::Array));
        return list->arr;
    };
    CHECK(listed(&cli).empty());

    RecordRequest req;
    req.start_qpc = QpcNow();
    const auto running = recordings.Start("command line", {&rig.save_ctx}, req, {});
    REQUIRE(running.group);
    // Another app's view stays empty; the command line sees its own.
    CHECK(listed(&app).empty());
    const std::vector<JsonValue> mine = listed(&cli);
    REQUIRE(mine.size() == 1);
    const JsonValue* id = mine[0].Find("recording");
    CHECK((id && id->type == JsonValue::Type::Number && id->num == static_cast<double>(running.id)));
    CHECK(mine[0].Find("seconds"));

    // A second start is refused with the running one's id.
    const JsonValue again = rig.ApiRequest("record_start", JsonValue::MakeObject(), &cli);
    CHECK(ErrorOf(again) == "already_recording");
    const JsonValue* again_id = again.Find("recording");
    CHECK((again_id && again_id->num == static_cast<double>(running.id)));

    CHECK(ErrorOf(rig.ApiRequest("record_stop", with("recording", JsonValue::MakeNum(static_cast<double>(running.id + 1))),
                                 &cli)) == "not_recording");
    // Stopped before any footage: nothing written, answered with every field all the same.
    const JsonValue stop = rig.ApiRequest("record_stop", JsonValue::MakeObject(), &cli);
    CHECK(ErrorOf(stop) == "nothing_new");
    const JsonValue* stop_id = stop.Find("recording");
    CHECK((stop_id && stop_id->num == static_cast<double>(running.id)));
    const JsonValue* end = stop.Find("end");
    CHECK((end && end->type == JsonValue::Type::String && end->str == "stopped"));
    const JsonValue* paths = stop.Find("paths");
    CHECK((paths && paths->type == JsonValue::Type::Array && paths->arr.empty()));
    const JsonValue* monitors = stop.Find("monitors");
    CHECK((monitors && monitors->type == JsonValue::Type::Array && monitors->arr.size() == 1));
    CHECK(ErrorOf(rig.ApiRequest("record_stop", JsonValue::MakeObject(), &cli)) == "not_recording");  // forgotten
    CHECK(listed(&cli).empty());

    // Recordings an earlier run left: the command line sees its own, with paths; no other app
    // sees any, nor the user's. A recovered id is never a running one's.
    const auto recovered = [&](const PipeCaller* caller) {
        const JsonValue  status = rig.ApiRequest("status", JsonValue::MakeObject(), caller);
        const JsonValue* list   = status.Find("recovered");
        REQUIRE((list && list->type == JsonValue::Type::Array));
        return list->arr;
    };
    CHECK(recovered(&cli).empty());
    const auto added = recordings.AddRecovered({{L"D:\\left.mp4", 61.234, "Tool", "command line", "r-1", "Main"},
                                                {L"D:\\mine.mp4", 9.0, "", kUserRecordingApp, "r-2", "Main"}});
    REQUIRE(added.size() == 2);
    CHECK(added[0].id > running.id);
    CHECK(recovered(&app).empty());
    const std::vector<JsonValue> left = recovered(&cli);
    REQUIRE(left.size() == 1);
    const JsonValue* left_id = left[0].Find("recording");
    CHECK((left_id && left_id->num == static_cast<double>(added[0].id)));
    const JsonValue* left_seconds = left[0].Find("seconds");
    CHECK((left_seconds && left_seconds->num == doctest::Approx(61.23)));
    const JsonValue* left_paths = left[0].Find("paths");
    REQUIRE((left_paths && left_paths->type == JsonValue::Type::Array && left_paths->arr.size() == 1));
    CHECK(left_paths->arr[0].str == "D:\\left.mp4");
    // Not a recording record_stop knows.
    CHECK(ErrorOf(rig.ApiRequest("record_stop", with("recording", JsonValue::MakeNum(static_cast<double>(added[0].id))),
                                 &cli)) == "not_recording");
}

TEST_CASE("engine pipe api: record_start while recording is down answers with the id and keeps waiting") {
    HandlerRig rig;
    rig.save_ctx.out_path    = L"out\\ombra.mp4";
    rig.save_ctx.output_root = NarrowUtf8(TestOutputPath(L"engine-pipe\\record-down"));
    rig.save_ctx.supervisor  = &rig.supervisor;
    rig.supervisor.SetArmed(true);
    rig.supervisor.TestSetOutage(RecordingOutage{std::chrono::steady_clock::now(), true});
    Recordings recordings;
    rig.api.recordings            = &recordings;
    rig.api.record_answer_seconds = 0.3;
    struct Finish {
        Recordings& r;
        SaveContext& ctx;
        ~Finish() { r.Close(); StopClipsAndWait(&ctx); }
    } finish{recordings, rig.save_ctx};
    PipeCaller cli;
    cli.app          = "Command line";
    cli.command_line = true;
    const JsonValue start = rig.ApiRequest("record_start", JsonValue::MakeObject(), &cli);
    CHECK(ErrorOf(start) == "");
    const JsonValue* id = start.Find("recording");
    REQUIRE((id && id->type == JsonValue::Type::Number));
    // Still its recording: a second start is refused, and stop finds it.
    CHECK(ErrorOf(rig.ApiRequest("record_start", JsonValue::MakeObject(), &cli)) == "already_recording");
    const JsonValue stop = rig.ApiRequest("record_stop", JsonValue::MakeObject(), &cli);
    CHECK(ErrorOf(stop) == "nothing_new");
    const JsonValue* end = stop.Find("end");
    CHECK((end && end->str == "stopped"));
}

// The overlay's side: the user's own recording, every app's in get_status, and the user's Stop on one.
TEST_CASE("engine pipe: my_record_start/stop, get_status's recordings, stop_app_recording") {
    HandlerRig rig;
    rig.save_ctx.out_path    = L"out\\ombra.mp4";
    rig.save_ctx.output_root = NarrowUtf8(TestOutputPath(L"engine-pipe\\my-record"));
    CHECK(IsBool(rig.Request("my_record_start").Find("ok"), false));  // no registry
    Recordings recordings;
    rig.api.recordings = &recordings;
    struct Finish {
        Recordings& r;
        SaveContext& ctx;
        ~Finish() { r.Close(); StopClipsAndWait(&ctx); }
    } finish{recordings, rig.save_ctx};
    int toasts_asked = 0;
    rig.api.user_record_feedback = [&] { ++toasts_asked; return RecordFeedback{}; };

    const auto status = [&] { return rig.Request("get_status"); };
    const JsonValue* none = status().Find("my_recording");
    CHECK((none && none->type == JsonValue::Type::Null));
    CHECK(IsBool(rig.Request("my_record_stop").Find("ok"), false));
    JsonValue bad = JsonValue::MakeObject();
    bad.Set("before", JsonValue::MakeNum(-1));
    CHECK(IsBool(rig.Request("my_record_start", std::move(bad)).Find("ok"), false));

    const JsonValue started = rig.Request("my_record_start");
    REQUIRE(IsBool(started.Find("ok"), true));
    const JsonValue* id = started.Find("recording");
    REQUIRE((id && id->type == JsonValue::Type::Number));
    CHECK(toasts_asked == 1);
    // A second press keeps the one running.
    const JsonValue again = rig.Request("my_record_start");
    CHECK(IsBool(again.Find("ok"), true));
    CHECK(again.Find("recording")->num == id->num);

    RecordRequest req;
    req.start_qpc = QpcNow();
    req.app       = "Tool";
    const auto app = recordings.Start("tool", {&rig.save_ctx}, req, {}, {}, L"C:\\Tools\\tool.exe");
    REQUIRE(app.group);
    {
        const JsonValue s = status();
        const JsonValue* mine = s.Find("my_recording");
        REQUIRE((mine && mine->type == JsonValue::Type::Object));
        CHECK(mine->Find("recording")->num == id->num);
        CHECK(mine->Find("seconds"));
        const JsonValue* left = mine->Find("seconds_left");
        CHECK((left && left->type == JsonValue::Type::Null));  // no disk check yet
        const JsonValue* apps = s.Find("app_recordings");
        REQUIRE((apps && apps->type == JsonValue::Type::Array && apps->arr.size() == 1));  // the user's isn't an app's
        const JsonValue* name = apps->arr[0].Find("app");
        CHECK((name && name->type == JsonValue::Type::String && name->str == "Tool"));
        const JsonValue* exe = apps->arr[0].Find("exe");
        CHECK((exe && exe->type == JsonValue::Type::String && exe->str == "C:\\Tools\\tool.exe"));
    }

    JsonValue stop_mine = JsonValue::MakeObject();
    stop_mine.Set("recording", JsonValue::MakeNum(id->num));
    CHECK(IsBool(rig.Request("stop_app_recording", std::move(stop_mine)).Find("ok"), false));  // not an app's
    CHECK(IsBool(rig.Request("stop_app_recording").Find("ok"), false));
    JsonValue stop_app = JsonValue::MakeObject();
    stop_app.Set("recording", JsonValue::MakeNum(static_cast<double>(app.id)));
    CHECK(IsBool(rig.Request("stop_app_recording", std::move(stop_app)).Find("ok"), true));
    REQUIRE(app.group->Done().wait_for(std::chrono::seconds(10)) == std::future_status::ready);
    CHECK(app.group->Done().get().end == RecordEnd::kUser);

    CHECK(IsBool(rig.Request("my_record_stop").Find("ok"), true));
    CHECK(IsBool(rig.Request("my_record_stop").Find("ok"), false));  // forgotten
    const JsonValue after = status();
    CHECK(after.Find("my_recording")->type == JsonValue::Type::Null);
    CHECK(after.Find("app_recordings")->arr.empty());
}

// The overlay's clip action: the host's answer, word for word; apps can't ask for it.
TEST_CASE("engine pipe: addon_run goes to the add-on host, internal only") {
    HandlerRig rig;
    JsonValue  run = JsonValue::MakeObject();
    run.Set("addon", JsonValue::MakeStr("not-installed"));
    run.Set("action", JsonValue::MakeStr("blur"));
    run.Set("path", JsonValue::MakeStr("C:\\clips\\a.mp4"));
    CHECK(rig.Request("addon_run", run).Find("error")->str == "this engine runs no add-ons");

    AddonHost host(ServeNothing, [] { return std::wstring(); });
    rig.api.addons = &host;
    const JsonValue refused = rig.Request("addon_run", run);
    CHECK(IsBool(refused.Find("ok"), false));
#ifdef _WIN32
    CHECK(refused.Find("error")->str == "that add-on isn't installed");
#else
    CHECK(refused.Find("error")->str == "add-ons can't run on Linux yet");
#endif
    CHECK(rig.Request("addon_run").Find("error")->str == "expected {\"addon\", \"action\", \"path\"} strings");
    CHECK(IsBool(rig.ApiRequest("addon_run", run).Find("ok"), false));

    // Runs and cancelling are the overlay's; an app has no clip of its own to read or write.
    CHECK(rig.Request("addon_runs").Find("runs")->arr.empty());
    CHECK(rig.Request("addon_clip_actions").Find("addons")->arr.empty());
    CHECK(IsBool(rig.ApiRequest("addon_clip_actions").Find("ok"), false));
    CHECK(rig.Request("addon_list").Find("addons")->type == JsonValue::Type::Array);
    CHECK(IsBool(rig.ApiRequest("addon_list").Find("ok"), false));
    const JsonValue panels = rig.Request("addon_panels");
    CHECK(panels.Find("panels")->arr.empty());
    CHECK_FALSE(panels.Find("game"));
    CHECK(IsBool(rig.ApiRequest("addon_panels").Find("ok"), false));
    JsonValue hold = JsonValue::MakeObject();
    CHECK(rig.Request("panels_hold", hold).Find("error")->str == "expected {\"on\":bool}");
    hold.Set("on", JsonValue::MakeBool(true));
    CHECK(IsBool(rig.Request("panels_hold", hold).Find("ok"), false));  // no connection to end it
    CHECK(IsBool(rig.ApiRequest("panels_hold", hold).Find("ok"), false));
    hold.Set("settings", JsonValue::MakeBool(true));
    CHECK(rig.Request("panels_hold", hold).Find("error")->str == "\"settings\" must be an object");
    JsonValue press = JsonValue::MakeObject();
    press.Set("addon", JsonValue::MakeStr("a"));
    press.Set("panel", JsonValue::MakeStr("p"));
    CHECK(rig.Request("panel_press", press).Find("error")->str == "expected {\"addon\":string, \"panel\":string, \"button\":string}");
    press.Set("button", JsonValue::MakeStr("next"));
    CHECK(rig.Request("panel_press", press).Find("error")->str == "no such button to press now");
    CHECK(IsBool(rig.ApiRequest("panel_press", press).Find("ok"), false));
    JsonValue toggle = JsonValue::MakeObject();
    toggle.Set("addon", JsonValue::MakeStr("not-installed"));
    CHECK(rig.Request("addon_set_enabled", toggle).Find("error")->str == "expected {\"addon\":string, \"enabled\":bool}");
    toggle.Set("enabled", JsonValue::MakeBool(true));
    CHECK(rig.Request("addon_set_enabled", toggle).Find("error")->str == "that add-on isn't installed");
    CHECK(IsBool(rig.ApiRequest("addon_set_enabled", toggle).Find("ok"), false));
    JsonValue unlink = JsonValue::MakeObject();
    CHECK(rig.Request("addon_unlink", unlink).Find("error")->str == "expected {\"addon\"}");
    unlink.Set("addon", JsonValue::MakeStr("not-linked"));
    CHECK(rig.Request("addon_unlink", unlink).Find("error")->str == "no add-on is linked with that id");
    CHECK(IsBool(rig.ApiRequest("addon_unlink", unlink).Find("ok"), false));
    JsonValue offer = JsonValue::MakeObject();
    CHECK(rig.Request("addon_install_offer", offer).Find("error")->str ==
          "expected {\"folder\"}, an absolute path, or {\"addon\", \"version\"}");
    offer.Set("addon", JsonValue::MakeStr("stub"));
    offer.Set("version", JsonValue::MakeStr("1.0.0"));
    CHECK(rig.Request("addon_install_offer", offer).Find("error")->str == "this engine has no add-on catalog");
    CHECK(rig.Request("addon_catalog").Find("error")->str == "this engine has no add-on catalog");
    CHECK(IsBool(rig.ApiRequest("addon_catalog").Find("ok"), false));
    for (const char* type : {"addon_link", "addon_list_remove"}) {
        CAPTURE(type);
        CHECK(rig.Request(type).Find("error")->str == "this engine has no add-on catalog");
        CHECK(IsBool(rig.ApiRequest(type).Find("ok"), false));
    }
    CHECK(IsBool(rig.Request("addon_fetch_cancel").Find("ok"), true));
    CHECK(IsBool(rig.ApiRequest("addon_fetch_cancel").Find("ok"), false));
    offer = JsonValue::MakeObject();
    offer.Set("folder", JsonValue::MakeStr("relative\\folder"));
    CHECK(rig.Request("addon_install_offer", offer).Find("error")->str == "that folder can't be found");
    CHECK(IsBool(rig.ApiRequest("addon_install_offer", offer).Find("ok"), false));
    JsonValue token = JsonValue::MakeObject();
    CHECK(rig.Request("addon_install", token).Find("error")->str == "expected {\"token\"}");
    token.Set("token", JsonValue::MakeStr("not-offered"));
    CHECK(rig.Request("addon_install", token).Find("error")->str ==
          "that add-on is no longer waiting to install: pick its folder again");
    CHECK(IsBool(rig.ApiRequest("addon_install", token).Find("ok"), false));
    CHECK(IsBool(rig.Request("addon_install_drop", token).Find("ok"), true));
    CHECK(IsBool(rig.ApiRequest("addon_install_drop", token).Find("ok"), false));
    JsonValue uninstall = JsonValue::MakeObject();
    uninstall.Set("addon", JsonValue::MakeStr("not-installed"));
    CHECK(rig.Request("addon_uninstall", uninstall).Find("error")->str == "that add-on isn't installed");
    CHECK(IsBool(rig.ApiRequest("addon_uninstall", uninstall).Find("ok"), false));
    JsonValue cancel = JsonValue::MakeObject();
    cancel.Set("addon", JsonValue::MakeStr("not-running"));
    CHECK(rig.Request("addon_cancel", cancel).Find("error")->str == "that add-on isn't running");
    CHECK(IsBool(rig.ApiRequest("addon_cancel", cancel).Find("ok"), false));
    for (const char* type : {"clip_read", "clip_write", "clip_write_finish", "progress", "log", "fail", "cs2_data", "numbers", "panel"}) {
        CAPTURE(type);
        CHECK(rig.ApiRequest(type).Find("error")->str == "not_allowed");
    }
}

// An add-on's settings are checked against its manifest and saved per add-on: one add-on's patch
// never touches another's values, and null removes them.
TEST_CASE("engine pipe: set_config stores each add-on's settings on their own") {
    HandlerRig rig;
    const std::filesystem::path dir = std::filesystem::path(AddonsRoot()) / "pipe-settings" / "1.0.0";
    std::filesystem::create_directories(dir);
    std::ofstream(dir / "addon.json", std::ios::binary)
        << R"({"id":"pipe-settings","name":"P","version":"1.0.0","author":"T","api":1,"entry":"p.exe",)"
           R"("triggers":["clip_action","game"],"clip_actions":[{"id":"go","title":"Go"}],"scopes":["clips"],)"
           R"("games":["cs2.exe","League of Legends.exe"],)"
           R"("settings":[{"id":"amount","type":"number","title":"Amount","min":0,"max":1,"default":1}]})";
    const auto set = [&](const char* addons) {
        JsonValue patch = JsonValue::MakeObject();
        patch.Set("addons", ParseJson(addons));
        return rig.SetConfig(std::move(patch));
    };
    const auto stored = [&] { return WriteJsonCompact(rig.raw_store["addons"]); };

    CHECK(IsBool(set(R"({"pipe-settings":{"amount":0.5}})").Find("ok"), false));  // no host
    AddonHost host(ServeNothing, [] { return std::wstring(); });
    const std::filesystem::path shipped = TestOutputPath(L"pipe-bundled-addons");
    std::filesystem::create_directories(shipped / "pipe-bundled");
    std::ofstream(shipped / "pipe-bundled" / "addon.json", std::ios::binary)
        << R"({"id":"pipe-bundled","name":"B","version":"1.0.0","author":"T","api":1,"entry":"b.exe",)"
           R"("triggers":["game"],"games":["*"],"scopes":["panels"]})";
    std::ofstream(shipped / "pipe-bundled" / "b.exe", std::ios::binary) << "x";
    // Settings per game, each with the picture its game has in the Games list, if any.
    std::filesystem::create_directories(shipped / "pipe-games");
    std::ofstream(shipped / "pipe-games" / "addon.json", std::ios::binary)
        << R"({"id":"pipe-games","name":"G","version":"1.0.0","author":"T","api":1,"entry":"g.exe",)"
           R"("triggers":["game"],"games":["a.exe","b.exe","c.exe"],"settings":[)"
           R"({"id":"a","type":"checkbox","title":"A","default":true},{"id":"kill","type":"event","title":"Kill","default":"marker","kind":"kill"},)"
           R"({"id":"b","type":"checkbox","title":"B","default":true},{"id":"c","type":"checkbox","title":"C","default":true}],)"
           R"("game_settings":[{"game":"a.exe","title":"Game A","description":"Help","switch":"a","settings":["kill"]},)"
           R"({"game":"b.exe","title":"Game B","switch":"b"},{"game":"c.exe","title":"Game C","switch":"c"}]})";
    std::ofstream(shipped / "pipe-games" / "g.exe", std::ios::binary) << "x";
    GameLibrary library(LauncherRoots{}, L"");
    GameEntry   by_name, by_exe;
    by_name.name = L"game a";
    by_name.path = L"C:\\Games\\A";
    by_name.icon = L"C:\\Icons\\a.jpg";
    by_exe.name  = L"Something else";
    by_exe.path  = JoinPath(JoinPath(L"C:", L"Games"), L"B.exe");
    library.SetDecisions({by_name, by_exe});
    struct LibraryScope {
        GameLibrary* before;
        explicit LibraryScope(GameLibrary* l) : before(g_games_for_engine.exchange(l)) {}
        ~LibraryScope() { g_games_for_engine.store(before); }
    } library_scope(&library);
    host.SetBundledRoot(shipped.wstring());
    rig.api.addons = &host;
    CHECK(rig.Request("get_status").Find("panels")->type == JsonValue::Type::Null);  // no add-on has any yet
    host.Scan();
    CHECK(IsBool(rig.Request("get_status").Find("panels")->Find("on"), true));
    JsonValue hud = JsonValue::MakeObject();
    hud.Set("ui.panels", JsonValue::MakeBool(false));
    CHECK(IsBool(rig.SetConfig(std::move(hud)).Find("ok"), true));
    CHECK(IsBool(rig.Request("get_status").Find("panels")->Find("on"), false));
    rig.raw_store["addons"] = ParseJson(R"({"kept":{"x":1}})");

    // The Add-ons page draws its settings from addon_list's declarations.
    bool            listed = false, bundled = false, per_game = false;
    const JsonValue list   = rig.Request("addon_list");
    for (const JsonValue& a : list.Find("addons")->arr) {
        if (a.Find("addon")->str == "pipe-bundled") {
            bundled = true;
            CHECK(IsBool(a.Find("bundled"), true));
            CHECK(a.Find("state")->str == "ready");
            CHECK(WriteJsonCompact(*a.Find("games")) == R"(["*"])");
        }
        if (a.Find("addon")->str == "pipe-games") {
            per_game = true;
            CHECK(WriteJsonCompact(*a.Find("games")) == R"(["Game A","Game B","Game C"])");
            CHECK(WriteJsonCompact(a.Find("settings")->arr.at(1)) ==
                  R"({"id":"kill","type":"event","title":"Kill","default":"marker","kind":"kill","important":false})");
            const std::string exe = WriteJsonCompact(JsonValue::MakeStr(NarrowUtf8(by_exe.path)));
            const std::string expected =
                R"([{"game":"a.exe","title":"Game A","description":"Help","switch":"a","settings":["kill"],"icon":"C:\\Icons\\a.jpg"},)"
                R"({"game":"b.exe","title":"Game B","switch":"b","settings":[],"icon":)" + exe +
                R"(},{"game":"c.exe","title":"Game C","switch":"c","settings":[]}])";
            CHECK(WriteJsonCompact(*a.Find("game_settings")) == expected);
        }
        if (a.Find("addon")->str != "pipe-settings") continue;
        listed = true;
        CHECK(a.Find("game_settings") == nullptr);
        CHECK(a.Find("state")->str == "not_allowed");
        CHECK(a.Find("name")->str == "P");
        CHECK(a.Find("access")->str == "confined");
        CHECK(a.Find("bundled") == nullptr);
        CHECK(WriteJsonCompact(*a.Find("scopes")) == R"(["clips"])");
        CHECK(WriteJsonCompact(*a.Find("games")) == R"(["Counter-Strike 2","League of Legends"])");
        CHECK(WriteJsonCompact(*a.Find("clip_actions")) == R"(["Go"])");
        CHECK(WriteJsonCompact(*a.Find("settings")) ==
              R"([{"id":"amount","type":"number","title":"Amount","default":1,"min":0,"max":1,"step":0}])");
    }
    CHECK_MESSAGE(listed, WriteJsonCompact(list));
    CHECK_MESSAGE(bundled, WriteJsonCompact(list));
    CHECK_MESSAGE(per_game, WriteJsonCompact(list));

    CHECK(IsBool(set(R"({"pipe-settings":{"amount":0.5}})").Find("ok"), true));
    CHECK(stored() == R"({"kept":{"x":1},"pipe-settings":{"amount":0.5}})");
    CHECK(IsBool(set(R"({"pipe-settings":{"amount":2}})").Find("ok"), false));     // out of range
    CHECK(IsBool(set(R"({"pipe-settings":{"other":1}})").Find("ok"), false));      // not declared
    CHECK(IsBool(set(R"({"not-installed":{"x":1}})").Find("ok"), false));
    CHECK(stored() == R"({"kept":{"x":1},"pipe-settings":{"amount":0.5}})");
    CHECK(IsBool(set(R"({"pipe-settings":null})").Find("ok"), true));
    CHECK(stored() == R"({"kept":{"x":1}})");
    CHECK(IsBool(set(R"({"kept":null})").Find("ok"), true));  // left by an uninstalled add-on
    CHECK(stored() == "{}");
    std::filesystem::remove_all(dir.parent_path());
}

// "needs_ombra" is what the installed version needs, not what a newer one also waiting does.
TEST_CASE("engine pipe: addon_list says which Ombra an installed add-on needs") {
    HandlerRig rig;
    const std::filesystem::path dir = std::filesystem::path(AddonsRoot()) / "pipe-ahead" / "1.0.0";
    std::filesystem::create_directories(dir);
    AddonHost host(ServeNothing, [] { return std::wstring(); });
    AddonCatalogService catalogs(host);
    rig.api.addons        = &host;
    rig.api.addon_catalog = &catalogs;
    const std::vector<AddonApproval> before = LoadAddonApprovals();
    AddonApproval approval;
    approval.id           = "pipe-ahead";
    approval.entry_sha256 = std::string(64, 'a');
    approval.source       = NarrowUtf8(AddonCatalogSource());
    REQUIRE(SaveAddonApprovals({approval}));
    std::ofstream(std::filesystem::path(AddonCatalogCachePath()), std::ios::binary)
        << R"({"catalog":1,"addons":[{"id":"pipe-ahead","version":"2.0.0","api":1,"type":"addon","min_ombra":"98.0.0",)"
           R"("url":"https://example.com/a.zip","size":10,"sha256":")" << std::string(64, 'a') << R"("}]})";

    const auto listed = [&](const std::string& needs) {
        std::ofstream(dir / "addon.json", std::ios::binary)
            << R"({"id":"pipe-ahead","name":"A","version":"1.0.0","author":"T","entry":"a.exe",)" << needs << "}";
        host.Scan();
        const JsonValue list = rig.Request("addon_list");
        for (const JsonValue& a : list.Find("addons")->arr)
            if (a.Find("addon")->str == "pipe-ahead") return a;
        return JsonValue::MakeObject();
    };
    const auto check = [&](const std::string& needs, const std::string& ombra) {
        CAPTURE(needs);
        const JsonValue a = listed(needs);
        REQUIRE(a.Find("state"));
        CHECK(a.Find("state")->str == "too_new");
        REQUIRE(a.Find("blocked"));
        CHECK(a.Find("blocked")->str == "2.0.0");
        REQUIRE(a.Find("needs_ombra"));
        CHECK(a.Find("needs_ombra")->str == ombra);
    };
    check(R"("api":1,"min_ombra":"99.0.0")", "99.0.0");
    check(R"("api":2000)", "");  // only its API version is too new: no Ombra to name

    CHECK(SaveAddonApprovals(before));
    std::filesystem::remove(AddonCatalogCachePath());
    std::filesystem::remove_all(dir.parent_path());
}

// Turning replay off discards the user's buffer: only Ombra's command line may, and every change
// shows a toast naming who did it (an unchanged switch shows none).
TEST_CASE("engine pipe api: replay switches Instant Replay for the command line only, with a toast") {
    HandlerRig rig;
    std::vector<bool> toasts;
    rig.api.replay_toast = [&](const std::string& app, bool on) {
        CHECK(app == "Script");
        toasts.push_back(on);
    };
    const auto replay = [&](JsonValue value, const PipeCaller* caller) {
        JsonValue fields = JsonValue::MakeObject();
        fields.Set("replay", std::move(value));
        return rig.ApiRequest("replay", std::move(fields), caller);
    };
    const bool before = rig.controller.UserEnabled();
    CHECK(ErrorOf(replay(JsonValue::MakeBool(!before), nullptr)) == "not_allowed");
    PipeCaller app;
    app.app = "Command line";
    CHECK(ErrorOf(replay(JsonValue::MakeBool(!before), &app)) == "not_allowed");
    CHECK(rig.controller.UserEnabled() == before);

    PipeCaller cli;
    cli.app          = "Script";
    cli.command_line = true;
    CHECK(ErrorOf(replay(JsonValue::MakeStr("off"), &cli)) == "bad_request");
    CHECK(ErrorOf(rig.ApiRequest("replay", JsonValue::MakeObject(), &cli)) == "bad_request");
    CHECK(toasts.empty());

    JsonValue off = replay(JsonValue::MakeBool(false), &cli);
    CHECK(ErrorOf(off).empty());
    CHECK(IsBool(off.Find("replay"), false));
    CHECK(IsBool(off.Find("changed"), before));
    CHECK_FALSE(rig.controller.UserEnabled());
    JsonValue again = replay(JsonValue::MakeBool(false), &cli);
    CHECK(IsBool(again.Find("changed"), false));
    JsonValue on = replay(JsonValue::MakeBool(true), &cli);
    CHECK(IsBool(on.Find("changed"), true));
    CHECK(rig.controller.UserEnabled());
    std::vector<bool> expected;
    if (before) expected.push_back(false);
    expected.push_back(true);
    CHECK(toasts == expected);
}

#ifdef _WIN32  // Linux's: engine_pipe_linux_tests.cpp
TEST_CASE("engine loop: once it has ended nothing restarts the engine, and a quit still succeeds") {
    CHECK_FALSE(EngineLoopRunning());
    CHECK_FALSE(QuitEngineLoop());
    bool running = false, quit = false, after = true, quit_after = false;
    std::thread([&] {
        MSG msg;
        PeekMessageW(&msg, nullptr, 0, 0, PM_NOREMOVE);  // makes the thread's queue
        SetEngineLoopThread();
        running = EngineLoopRunning();
        quit    = QuitEngineLoop();
        while (GetMessageW(&msg, nullptr, 0, 0) > 0) {}
        EngineLoopEnded();
        after      = EngineLoopRunning();
        quit_after = QuitEngineLoop();
    }).join();
    CHECK(running);
    CHECK(quit);
    CHECK_FALSE(after);
    CHECK(quit_after);
}
#endif

// The command line's own path (a real WM_QUIT) runs end to end, not here: this process has no
// engine message loop to quit.
TEST_CASE("engine pipe api: exit is refused to apps") {
    HandlerRig rig;
    CHECK(ErrorOf(rig.ApiRequest("exit", JsonValue::MakeObject(), nullptr)) == "not_allowed");
    PipeCaller app;
    app.app = "Command line";
    CHECK(ErrorOf(rig.ApiRequest("exit", JsonValue::MakeObject(), &app)) == "not_allowed");
}

TEST_CASE("engine pipe api: clip checks its fields, Instant Replay and the footage") {
    HandlerRig rig;
    PipeCaller cli;
    cli.app          = "Command line";
    cli.command_line = true;
    const auto clip = [&](JsonValue fields = JsonValue::MakeObject()) {
        return rig.ApiRequest("clip", std::move(fields), &cli);
    };
    const auto with = [](const char* key, JsonValue value) {
        JsonValue fields = JsonValue::MakeObject();
        fields.Set(key, std::move(value));
        return fields;
    };
    CHECK(ErrorOf(clip(with("before", JsonValue::MakeNum(-1)))) == "bad_request");
    CHECK(ErrorOf(clip(with("after", JsonValue::MakeStr("5")))) == "bad_request");
    CHECK(ErrorOf(clip(with("after", JsonValue::MakeNum(std::numeric_limits<double>::infinity())))) == "bad_request");
    CHECK(ErrorOf(clip(with("title", JsonValue::MakeNum(1)))) == "bad_request");
    CHECK(ErrorOf(clip(with("wait", JsonValue::MakeStr("yes")))) == "bad_request");
    CHECK(ErrorOf(clip(with("hold", JsonValue::MakeNum(1)))) == "bad_request");
    JsonValue both = with("hold", JsonValue::MakeBool(true));
    both.Set("wait", JsonValue::MakeBool(true));
    CHECK(ErrorOf(clip(both)) == "bad_request");
    CHECK(ErrorOf(rig.ApiRequest("clip_release")) == "not_allowed");  // no caller
    CHECK(IsBool(rig.ApiRequest("clip_release", JsonValue::MakeObject(), &cli).Find("released"), false));

    JsonValue on = JsonValue::MakeObject();
    on.Set("armed", JsonValue::MakeBool(true));
    REQUIRE(IsBool(rig.Request("set_armed", on).Find("ok"), true));
    // Switched on with an empty ring: refused at once, with the clip's id, even without "wait".
    const JsonValue empty = clip();
    CHECK(ErrorOf(empty) == "nothing_new");
    CHECK(empty.Find("clip"));
    const JsonValue* monitors = empty.Find("monitors");
    CHECK((monitors && monitors->type == JsonValue::Type::Array && monitors->arr.size() == 1));

    JsonValue off = JsonValue::MakeObject();
    off.Set("armed", JsonValue::MakeBool(false));
    REQUIRE(IsBool(rig.Request("set_armed", off).Find("ok"), true));
    CHECK(ErrorOf(clip()) == "replay_off");
}

TEST_CASE("engine pipe api: marker checks its fields, the footage and the per-app cap") {
    HandlerRig rig;
    CHECK(ErrorOf(rig.ApiRequest("marker")) == "not_allowed");  // no caller
    PipeCaller cli;
    cli.app          = "Script";
    cli.command_line = true;
    const auto marker = [&](JsonValue fields = JsonValue::MakeObject()) {
        return rig.ApiRequest("marker", std::move(fields), &cli);
    };
    const auto with = [](const char* key, JsonValue value) {
        JsonValue fields = JsonValue::MakeObject();
        fields.Set(key, std::move(value));
        return fields;
    };
    const auto at = [&](double seconds) { return with("at", JsonValue::MakeNum(seconds)); };
    CHECK(ErrorOf(marker(with("label", JsonValue::MakeNum(1)))) == "bad_request");
    CHECK(ErrorOf(marker(with("label", JsonValue::MakeStr(std::string(65, 'a'))))) == "bad_request");
    CHECK(ErrorOf(marker(with("kind", JsonValue::MakeStr("Kill")))) == "bad_request");
    CHECK(ErrorOf(marker(with("kind", JsonValue::MakeNum(1)))) == "bad_request");
    CHECK(ErrorOf(marker(with("important", JsonValue::MakeStr("yes")))) == "bad_request");
    CHECK(ErrorOf(marker(at(1))) == "bad_request");
    CHECK(ErrorOf(marker(at(-rig.cfg.buffer_seconds - 1))) == "bad_request");
    CHECK(ErrorOf(marker(at(-std::numeric_limits<double>::infinity()))) == "bad_request");

    // Instant Replay off: nothing to mark, whatever the ring holds.
    JsonValue off = JsonValue::MakeObject();
    off.Set("armed", JsonValue::MakeBool(false));
    REQUIRE(IsBool(rig.Request("set_armed", off).Find("ok"), true));
    CHECK(ErrorOf(marker()) == "replay_off");
    JsonValue on = JsonValue::MakeObject();
    on.Set("armed", JsonValue::MakeBool(true));
    REQUIRE(IsBool(rig.Request("set_armed", on).Find("ok"), true));
    CHECK(ErrorOf(marker()) == "replay_off");  // an empty ring

    // A disarmed ring holding a second of footage from 2 s ago covers that second only.
    const int64_t freq = QpcFrequency(), now = QpcNow();
    const uint8_t au[64] = {};
    for (uint64_t i = 0; i < 60; ++i)
        rig.ring.Append(au, sizeof(au), now - 2 * freq + static_cast<int64_t>(i) * freq / 60, i, i % 30 == 0);
    rig.supervisor.SetArmed(false);  // the user switch on, but nothing recording (game mode, no game)
    CHECK(ErrorOf(marker()) == "replay_off");      // now: the ring stopped a second ago
    CHECK(ErrorOf(marker(at(-3))) == "replay_off");  // before its oldest frame
    JsonValue past = at(-1.5);
    past.Set("label", JsonValue::MakeStr("  Ace\n"));
    past.Set("kind", JsonValue::MakeStr("kill"));
    past.Set("important", JsonValue::MakeBool(true));
    const JsonValue placed = marker(std::move(past));
    CHECK(ErrorOf(placed) == "");
    REQUIRE(placed.Find("marker"));
    const std::vector<Marker> held = rig.markers.Between(0, (std::numeric_limits<int64_t>::max)());
    REQUIRE(held.size() == 1);
    CHECK(held[0].id == static_cast<uint64_t>(placed.Find("marker")->num));
    CHECK(held[0].label == "Ace");
    CHECK(held[0].type == MarkerType::kKill);
    CHECK(held[0].owner == "Script");
    CHECK(held[0].important);

    // An add-on's (the transport checked its scope): under its own name and cap.
    PipeCaller addon;
    addon.app          = "Stub";
    addon.addon        = "stub";
    addon.addon_run_id = 1;
    CHECK(ErrorOf(rig.ApiRequest("marker", at(-1.5), &addon)) == "");
    const std::vector<Marker> both = rig.markers.Between(0, (std::numeric_limits<int64_t>::max)());
    REQUIRE(both.size() == 2);
    CHECK(std::any_of(both.begin(), both.end(), [](const Marker& m) { return m.owner == "Stub"; }));
    CHECK(std::none_of(both.begin(), both.end(), [](const Marker& m) { return m.bundled; }));
    addon.addon_bundled = true;
    CHECK(ErrorOf(rig.ApiRequest("marker", at(-1.5), &addon)) == "");
    const std::vector<Marker> with_ours = rig.markers.Between(0, (std::numeric_limits<int64_t>::max)());
    CHECK(std::count_if(with_ours.begin(), with_ours.end(), [](const Marker& m) { return m.bundled; }) == 1);

    // Recording: now is covered, though the newest frame trails it.
    rig.supervisor.SetArmed(true);
    CHECK(ErrorOf(marker()) == "");
    // Every command-line script is one app: its 257th marker in the held footage is refused.
    for (size_t i = 2; i < kMarkersPerApp; ++i) REQUIRE(ErrorOf(marker()) == "");
    CHECK(ErrorOf(marker()) == "too_many_markers");
    rig.supervisor.SetArmed(false);
}

TEST_CASE("engine pipe: set_config accepts a valid key and rejects a bad value and an unknown key") {
    HandlerRig rig;
    JsonValue patch = JsonValue::MakeObject();
    patch.Set("output.filename", JsonValue::MakeStr("pipe_{date}.mp4"));
    patch.Set("capture.mode", JsonValue::MakeStr("not_a_real_mode"));
    patch.Set("totally.unknown.key", JsonValue::MakeNum(1));
    const JsonValue  resp     = rig.SetConfig(std::move(patch));
    const JsonValue* accepted = resp.Find("accepted");
    const JsonValue* rejected = resp.Find("rejected");
    REQUIRE(accepted);
    REQUIRE(rejected);
    REQUIRE(accepted->arr.size() == 1);
    CHECK(accepted->arr[0].str == "output.filename");
    CHECK(rejected->arr.size() == 2);
    CHECK(rig.cfg.output_filename == "pipe_{date}.mp4");
    CHECK(rig.save_ctx.output_filename == "pipe_{date}.mp4");
}

TEST_CASE("engine pipe: save_now while a save is in flight reports busy instead of racing it") {
    HandlerRig rig;
    rig.save_ctx.save_in_flight.store(true);
    const JsonValue resp = rig.Request("save_now");
    rig.save_ctx.save_in_flight.store(false);
    CHECK(IsBool(resp.Find("saved"), false));
    const JsonValue* reason = resp.Find("reason");
    REQUIRE(reason);
    CHECK(reason->str == "busy");
}

TEST_CASE("engine pipe: replay includes every monitor and resolves feedback once") {
    HandlerRig rig;
    std::vector<std::unique_ptr<MonitorPipeline>> pipelines;
    for (int i = 0; i < 2; ++i) {
        auto p = std::make_unique<MonitorPipeline>();
        p->ring.Init(1u << 20, 64u << 10);
        p->save_ctx.ring = &p->ring;
        p->save_ctx.monitor_device = "display" + std::to_string(i);
        pipelines.push_back(std::move(p));
    }
    int started = 0, finished = 0;
    JsonValue req = JsonValue::MakeObject();
    req.Set("type", JsonValue::MakeStr("save_now"));
    const auto response = HandlePipeRequest(req, rig.cfg, rig.supervisor, rig.controller, rig.save_ctx,
        {}, nullptr, nullptr, nullptr, &pipelines, nullptr, nullptr, nullptr,
        [&]() -> SaveFeedback {
            ++started;
            return [&](const ReplaySaveResults& r) { CHECK(r.outcome == SaveOutcome::kNothingNew); ++finished; };
        });
    REQUIRE(response.Find("monitors"));
    REQUIRE(response.Find("monitors")->arr.size() == 2);
    for (int i = 0; i < 2; ++i) {
        const auto& entry = response.Find("monitors")->arr[i];
        CHECK(entry.Find("monitor")->str == "display" + std::to_string(i));
        CHECK(entry.Find("reason")->str == "nothing_new");
    }
    CHECK(started == 1);
    CHECK(finished == 1);
}

TEST_CASE("engine pipe: one display of two being down is a warning that names it, both a danger") {
    HandlerRig rig;
    std::vector<std::unique_ptr<MonitorPipeline>> pipelines;
    for (const char* device : {"\\\\.\\DISPLAY97", "\\\\.\\DISPLAY98"}) {
        auto p = std::make_unique<MonitorPipeline>();
        p->ring.Init(1u << 20, 64u << 10);
        p->supervisor = std::make_unique<PipelineSupervisor>(60, 10000, 2, &p->ring);
        p->supervisor->SetArmed(true);
        p->save_ctx.ring = &p->ring;
        p->save_ctx.supervisor = p->supervisor.get();
        p->save_ctx.monitor_device = device;
        pipelines.push_back(std::move(p));
    }
    const auto condition = [&]() -> std::optional<JsonValue> {
        JsonValue req = JsonValue::MakeObject();
        req.Set("type", JsonValue::MakeStr("get_status"));
        const JsonValue status = HandlePipeRequest(req, rig.cfg, *pipelines[0]->supervisor, rig.controller,
                                                   pipelines[0]->save_ctx, {}, nullptr, nullptr, nullptr, &pipelines);
        for (const JsonValue& c : status.Find("conditions")->arr)
            if (const JsonValue* kind = c.Find("kind"); kind && kind->str == "recording_down") return c;
        return std::nullopt;
    };
    const RecordingOutage outage{std::chrono::steady_clock::now() - std::chrono::seconds(60), true};
    CHECK_FALSE(condition());
    pipelines[1]->supervisor->TestSetOutage(outage);
    auto c = condition();
    REQUIRE(c);
    CHECK(c->Find("severity")->str == "warning");
    CHECK(DisplaysDownFromJson(c->Find("displays")) == DisplaysDown{1, 2, 98, false});

    // The other one only waits for its window or display: nothing records.
    pipelines[0]->supervisor->TestSetWaitingForTarget(true);
    c = condition();
    REQUIRE(c);
    CHECK(c->Find("severity")->str == "danger");
    pipelines[0]->supervisor->TestSetWaitingForTarget(false);

    pipelines[0]->supervisor->TestSetOutage(outage);
    c = condition();
    REQUIRE(c);
    CHECK(c->Find("severity")->str == "danger");
    CHECK_FALSE(c->Find("displays"));
}

TEST_CASE("engine pipe: notify with no tray answers ok") {
    HandlerRig rig;
    JsonValue req = JsonValue::MakeObject();
    req.Set("title", JsonValue::MakeStr("test"));
    req.Set("message", JsonValue::MakeStr("message"));
    CHECK(IsBool(rig.Request("notify", std::move(req)).Find("ok"), true));
}

TEST_CASE("engine pipe: a failed Auto-Tune run cannot reuse an earlier recommendation") {
    bool success = false;
    SUBCASE("failed child ignores stale advice") {}
    SUBCASE("successful child reads its result") { success = true; }
    {
        std::ofstream file{std::filesystem::path(AutotuneResultFilePath())};
        file << R"({"recommended_preset":"p3","reason":"previous result"})";
    }
#ifdef _WIN32
    STARTUPINFOW startup{sizeof(startup)};
    PROCESS_INFORMATION child{};
    wchar_t failed[] = L"cmd.exe /c exit 7";
    wchar_t passed[] = L"cmd.exe /c exit 0";
    REQUIRE(CreateProcessW(nullptr, success ? passed : failed, nullptr, nullptr, FALSE,
                          CREATE_NO_WINDOW, nullptr, nullptr, &startup, &child));
    CloseHandle(child.hThread);
    const auto wait = [&] { return WaitForSuccess(child.hProcess); };
#else  // no Auto-Tune child there yet
    const auto wait = [&] { return success; };
#endif
    AutotuneContext ctx;
    ctx.state = AutotuneContext::State::Running;
    WaitForAutotuneCompletion(&ctx, wait);
    CHECK(ctx.state.load() == (success ? AutotuneContext::State::Done : AutotuneContext::State::Failed));
    CHECK((ctx.last_result.Find("recommended_preset") != nullptr) == success);
    RemoveFile(AutotuneResultFilePath());
}

// The setup's folder test: answered for the folder as output.root holds it, leaving nothing behind.
TEST_CASE("engine pipe: check_folder tests a folder and removes the folders it made") {
    HandlerRig rig;
    const auto check = [&](const std::wstring& root) {
        JsonValue fields = JsonValue::MakeObject();
        fields.Set("root", JsonValue::MakeStr(NarrowUtf8(root)));
        return rig.Request("check_folder", std::move(fields));
    };
    CHECK(ErrorOf(rig.Request("check_folder")) == "expected {\"root\":string}");

    const std::wstring base = TestOutputPath(L"check-folder");
    std::filesystem::remove_all(base);
    const std::wstring existing = JoinPath(base, L"existing");
    std::filesystem::create_directories(existing);
    const JsonValue kept = check(existing + kPathSeparator);
    CHECK(ErrorOf(kept).empty());
    CHECK(IsBool(kept.Find("writable"), true));
    CHECK_FALSE(kept.Find("reason"));
    CHECK(IsThere(existing));
    CHECK(std::filesystem::is_empty(existing));

    // Two levels that weren't there: made for the test, then gone again.
    const JsonValue made = check(JoinPath(JoinPath(base, L"new"), L"clips"));
    CHECK(IsBool(made.Find("writable"), true));
    CHECK_FALSE(IsThere(JoinPath(base, L"new")));
    CHECK(IsThere(base));

    // A file where a folder should be: refused, with the reason and the error.
    const std::wstring file = JoinPath(base, L"file");
    std::ofstream(std::filesystem::path(file)) << "a file, not a folder";
#ifdef _WIN32
    const std::string why = "missing";  // Windows' error is the one for a folder that isn't there
    const int         error = ERROR_PATH_NOT_FOUND;
#else
    const std::string why = "blocked";
    const int         error = ENOTDIR;
#endif
    const JsonValue refused = check(JoinPath(file, L"clips"));
    CHECK(ErrorOf(refused).empty());
    CHECK(IsBool(refused.Find("writable"), false));
    const JsonValue* reason = refused.Find("reason");
    CHECK((reason && reason->type == JsonValue::Type::String && reason->str == why));
    const JsonValue* code = refused.Find("error_code");
    CHECK((code && code->type == JsonValue::Type::Number && code->num == error));
    CHECK(refused.Find("controlled_folder_access"));
    CHECK(IsThere(file));
    // Where a save would go instead: the default folder takes it here.
    const JsonValue* instead = refused.Find("instead");
    CHECK((instead && instead->type == JsonValue::Type::String &&
           SamePath(WideFromUtf8(instead->str), FallbackClipsDir())));
    CHECK_FALSE(made.Find("instead"));
    std::filesystem::remove_all(base);
}

TEST_CASE("engine pipe: an unknown request type answers ok:false") {
    HandlerRig rig;
    const JsonValue resp = rig.Request("not_a_valid_type_name");
    CHECK(IsBool(resp.Find("ok"), false));
    CHECK(resp.Find("error"));
}

TEST_CASE("engine pipe: preview_config prices a quality change without applying it") {
    HandlerRig rig;
    const std::string before = rig.cfg.encode_quality_preset;
    JsonValue patch = JsonValue::MakeObject();
    patch.Set("encode.quality_preset", JsonValue::MakeStr("ultra"));
    JsonValue req = JsonValue::MakeObject();
    req.Set("config", std::move(patch));
    const JsonValue resp = rig.Request("preview_config", std::move(req));
    CHECK(IsBool(resp.Find("ok"), true));
    const JsonValue* tier = resp.Find("apply_tier");
    REQUIRE(tier);
    CHECK(tier->str == "realloc");
    const JsonValue* ring_bytes = resp.Find("ring_bytes");
    REQUIRE(ring_bytes);
    CHECK(ring_bytes->num > 0);
    CHECK(rig.cfg.encode_quality_preset == before);
}

TEST_CASE("engine pipe: a HUD layout set through set_config is stored and applied at once, a bad one neither") {
    HandlerRig rig;
    AddonHost  host(ServeNothing, [] { return std::wstring(); });
    rig.api.addons = &host;
    const auto set = [&](const char* layout) {
        JsonValue patch = JsonValue::MakeObject();
        patch.Set("ui.hud_layout", ParseJson(layout));
        return IsBool(rig.SetConfig(std::move(patch)).Find("ok"), true);
    };
    const auto applied = [&] {
        const HudLayout hud = host.Hud();
        return hud.size() == 1 && hud[0].game == "game.exe" && hud[0].panels.size() == 1 && hud[0].panels[0].hidden;
    };
    CHECK(set(R"([{"game":"game.exe","panels":[{"addon":"a","id":"stats","hidden":true}]}])"));
    CHECK(applied());
    CHECK_FALSE(set(R"([{"game":"game.exe","panels":[{"addon":"a","id":"stats","spot":"middle"}]}])"));
    CHECK(applied());
    const JsonValue  resp   = rig.Request("get_config");
    const JsonValue* stored = resp.Find("config")->Find("ui.hud_layout");
    REQUIRE(stored);
    CHECK(ParseHudLayout(*stored).size() == 1);
    CHECK(set("[]"));
    CHECK(host.Hud().empty());
}

TEST_CASE("engine pipe: raw keys set through set_config come back from get_config") {
    HandlerRig rig;
    JsonValue monitors = JsonValue::MakeArray();
    monitors.arr.push_back(JsonValue::MakeStr("\\\\.\\DISPLAY9"));
    JsonValue source = JsonValue::MakeObject();
    source.Set("kind", JsonValue::MakeStr("output_loopback"));
    source.Set("device", JsonValue::MakeStr("default"));
    JsonValue sources = JsonValue::MakeArray();
    sources.arr.push_back(std::move(source));
    JsonValue game = JsonValue::MakeObject();
    game.Set("name", JsonValue::MakeStr("pipetest"));
    game.Set("path", JsonValue::MakeStr("C:\\Games\\pipetest"));
    JsonValue games = JsonValue::MakeArray();
    games.arr.push_back(std::move(game));

    JsonValue patch = JsonValue::MakeObject();
    patch.Set("capture.monitors", std::move(monitors));
    patch.Set("audio.sources", std::move(sources));
    patch.Set("games.list", std::move(games));
    REQUIRE(IsBool(rig.SetConfig(std::move(patch)).Find("ok"), true));

    const JsonValue  resp   = rig.Request("get_config");
    const JsonValue* config = resp.Find("config");
    REQUIRE(config);
    const JsonValue* got_monitors = config->Find("capture.monitors");
    const JsonValue* got_sources  = config->Find("audio.sources");
    const JsonValue* got_games    = config->Find("games.list");
    REQUIRE(got_monitors);
    REQUIRE(got_sources);
    REQUIRE(got_games);
    REQUIRE(got_monitors->arr.size() == 1);
    CHECK(got_monitors->arr[0].str == "\\\\.\\DISPLAY9");
    CHECK(got_sources->arr.size() == 1);
    const auto parsed_games = ParseGamesList(*got_games);
    REQUIRE(parsed_games.size() == 1);
    CHECK(parsed_games[0].path == L"C:\\Games\\pipetest");
}

#ifdef _WIN32  // Linux's: engine_pipe_linux_tests.cpp
TEST_CASE("self-restart: what the successor is handed is in its environment once, and the rest stays") {
    SetEnvironmentVariableW(L"OMBRA_TEST_RESTARTED", L"1");
    SetEnvironmentVariableW(L"OMBRA_TEST_RESTARTED_TOO", L"kept");
    const std::wstring block = EnvironmentWith({{L"ombra_test_restarted", L"42"}, {L"OMBRA_TEST_NEW", L"7"}});
    SetEnvironmentVariableW(L"OMBRA_TEST_RESTARTED", nullptr);
    SetEnvironmentVariableW(L"OMBRA_TEST_RESTARTED_TOO", nullptr);
    std::vector<std::wstring> entries;
    for (size_t at = 0; at < block.size() && block[at]; at += entries.back().size() + 1) entries.push_back(block.c_str() + at);
    const auto count = [&](const wchar_t* entry) { return std::count(entries.begin(), entries.end(), entry); };
    CHECK(count(L"ombra_test_restarted=42") == 1);
    CHECK(count(L"OMBRA_TEST_RESTARTED=1") == 0);
    CHECK(count(L"OMBRA_TEST_RESTARTED_TOO=kept") == 1);
    CHECK(count(L"OMBRA_TEST_NEW=7") == 1);
    CHECK(block.ends_with(std::wstring(2, L'\0')));
}
#endif

}  // namespace ombra::test
