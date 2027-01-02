// controller.h: when the pipelines record, and which game is on screen. Headless, no GPU.

#include <doctest/doctest.h>

#include "ombra/controller.h"
#include "ombra/game_library.h"
#include "ombra/games.h"
#include "ombra/ring.h"
#include "ombra/supervisor.h"
#include "ombra/util.h"
#include "ombra/window_target.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace ombra::test {

namespace {

void SleepMs(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

GameEntry Entry(const wchar_t* name, const wchar_t* path, bool is_game) {
    GameEntry g;
    g.name    = name;
    g.path    = path;
    g.is_game = is_game;
    return g;
}

}  // namespace

TEST_SUITE("games") {

TEST_CASE("arm decision: the list decides when it knows the program, the heuristic only when it doesn't") {
    CHECK(DecideGameArm(GameVerdict::Game, 0.0).arm);
    CHECK_FALSE(DecideGameArm(GameVerdict::Game, 0.0).heuristic);
    CHECK_FALSE(DecideGameArm(GameVerdict::NotGame, 100.0).arm);  // fullscreen YouTube, marked
    CHECK_FALSE(DecideGameArm(GameVerdict::Unknown, kGameArmThreshold - 1).arm);
    const GameArmDecision guess = DecideGameArm(GameVerdict::Unknown, kGameArmThreshold);
    CHECK(guess.arm);
    CHECK(guess.heuristic);
}

namespace {
ArmInputs Inputs(bool enabled, bool only_games, bool window, bool present) {
    ArmInputs in;
    in.user_enabled   = enabled;
    in.only_in_games  = only_games;
    in.window_target  = window;
    in.target_present = present;
    return in;
}
}  // namespace

TEST_CASE("arming: When x What x the switch") {
    // Always records whether or not a game is open; Only in games only while one is.
    CHECK(WantArmed(Inputs(true, false, false, false)));
    CHECK(WantArmed(Inputs(true, false, false, true)));
    CHECK_FALSE(WantArmed(Inputs(true, true, false, false)));
    CHECK(WantArmed(Inputs(true, true, false, true)));
    // One window ignores When: it records while its program is open.
    CHECK_FALSE(WantArmed(Inputs(true, false, true, false)));
    CHECK(WantArmed(Inputs(true, false, true, true)));
    CHECK_FALSE(WantArmed(Inputs(true, true, true, false)));
    // Switched off, nothing records.
    CHECK_FALSE(WantArmed(Inputs(false, false, false, true)));
    CHECK_FALSE(WantArmed(Inputs(false, true, true, true)));

    // A recording overrides the switch and When, not What, nor every display off.
    const auto recording = [](ArmInputs in, bool display_off = false) {
        in.recording   = true;
        in.display_off = display_off;
        return in;
    };
    CHECK(WantArmed(recording(Inputs(false, false, false, false))));
    CHECK(WantArmed(recording(Inputs(false, true, false, false))));  // Only in games, no game
    CHECK(WantArmed(recording(Inputs(false, false, true, true))));
    CHECK_FALSE(WantArmed(recording(Inputs(false, false, true, false))));  // One window, gone
    CHECK_FALSE(WantArmed(recording(Inputs(true, false, false, false), true)));

    // Exclusive fullscreen: no picture of the game, so not even a recording goes on, and at once.
    for (const bool window : {false, true}) {
        ArmInputs in = recording(Inputs(true, false, window, true));
        ArmState st;
        CHECK(StepArm(st, in, 0, 10'000));
        in.exclusive = true;
        CHECK_FALSE(WantArmed(in));
        CHECK_FALSE(StepArm(st, in, 1'000, 10'000));
        in.exclusive = false;
        CHECK(StepArm(st, in, 2'000, 10'000));
    }

    // Switched off, a recording's display blank still settles; its end disarms at once.
    ArmState s;
    ArmInputs blank = recording(Inputs(false, false, false, false), true);
    CHECK(StepArm(s, recording(Inputs(false, false, false, false)), 0, 10'000));
    CHECK(StepArm(s, blank, 1'000, 10'000));
    CHECK(StepArm(s, recording(Inputs(false, false, false, false)), 2'000, 10'000));
    CHECK_FALSE(StepArm(s, Inputs(false, false, false, false), 3'000, 10'000));

    CHECK_FALSE(NeedsWindowPoll("desktop", "monitor"));
    CHECK(NeedsWindowPoll("desktop", "game"));  // to name the game it records
    CHECK(NeedsWindowPoll("desktop", "window"));
    CHECK(NeedsWindowPoll("game", "monitor"));

    CHECK(BufferController::InitialArmed("desktop", "monitor"));
    CHECK(BufferController::InitialArmed("desktop", "game"));  // the display until a game opens
    CHECK_FALSE(BufferController::InitialArmed("desktop", "window"));
    CHECK_FALSE(BufferController::InitialArmed("game", "monitor"));
    CHECK_FALSE(BufferController::InitialArmed("game", "game"));
}

// Always + displays never needed a game to arm, and so never looked for one: every clip was "Desktop",
// per-game folders did nothing and game_only audio captured nothing.
TEST_CASE("Always + displays still names the game it's recording") {
    const std::wstring exe = L"C:\\Games\\Renderer\\renderer.exe";
    GameLibrary lib(LauncherRoots{}, L"");
    lib.SetDecisions({Entry(L"Renderer", exe.c_str(), true)});
    std::mutex mutex;
    std::vector<WindowCandidate> windows;
    WindowCandidate candidate;
    candidate.id         = 1;
    candidate.pid        = OwnProcessId();
    candidate.image_path = exe;
    candidate.foreground = true;
    {
        std::lock_guard<std::mutex> lock(mutex);
        windows = {candidate};
    }
    const auto wait_for_pid = [&](BufferController& c, uint32_t pid) {
        for (int i = 0; i < 300 && c.CurrentGamePid() != pid; ++i) SleepMs(10);
        return c.CurrentGamePid() == pid;
    };
    {
        BufferController controller("desktop", "monitor", "", {}, &lib);
        controller.SetWindowSnapshotForTest([&] {
            std::lock_guard<std::mutex> lock(mutex);
            return windows;
        });
        std::vector<std::wstring> sessions;  // what the usage sink was told
        controller.SetGameSessionSink([&](const std::wstring& path, const std::wstring&, int64_t) {
            std::lock_guard<std::mutex> lock(mutex);
            sessions.push_back(path);
        });
        const auto sessions_now = [&] {
            std::lock_guard<std::mutex> lock(mutex);
            return sessions;
        };
        controller.Start();
        CHECK(wait_for_pid(controller, OwnProcessId()));
        CHECK(controller.CurrentGameFolder() == L"Renderer");
        CHECK(sessions_now() == std::vector<std::wstring>{exe});
        // It closes: the next foreground change clears it. A target change wakes the same pass.
        {
            std::lock_guard<std::mutex> lock(mutex);
            windows.clear();
        }
        controller.SetTarget("monitor", "wake");
        CHECK(wait_for_pid(controller, 0));
        for (int i = 0; i < 300 && !controller.CurrentGameFolder().empty(); ++i) SleepMs(10);
        CHECK(controller.CurrentGameFolder().empty());
        CHECK(sessions_now() == std::vector<std::wstring>{exe, L""});
        // Back, then the engine stops mid-game: Stop ends the session.
        {
            std::lock_guard<std::mutex> lock(mutex);
            windows = {candidate};
        }
        controller.SetTarget("monitor", "wake again");
        CHECK(wait_for_pid(controller, OwnProcessId()));
        controller.Stop();
        CHECK(sessions_now() == std::vector<std::wstring>{exe, L"", exe, L""});
    }
}

// Displays and One window find no game to arm for, so each needs its own way to the exclusive check.
TEST_CASE("a game in exclusive fullscreen: reported for every target, even minimized; pauses all but Displays") {
    const std::wstring exe = L"C:\\Games\\Renderer\\renderer.exe";
    GameLibrary lib(LauncherRoots{}, L"");
    lib.SetDecisions({Entry(L"Renderer", exe.c_str(), true)});
    for (const char* target : {"monitor", "game", "window"}) {
        CAPTURE(target);
        std::atomic<bool> exclusive{true}, minimized{false};
        std::atomic<int>  looks{0};
        Ring ring;
        ring.Init(1024 * 1024, 64 * 1024);
        PipelineSupervisor sup(60, 10000, 2, &ring);
        const bool displays = std::string(target) == "monitor";
        const auto wait_armed = [&](bool want) {
            for (int i = 0; i < 500 && sup.Armed() != want; ++i) SleepMs(10);
            return sup.Armed() == want;
        };
        BufferController controller("desktop", target, "renderer.exe", {&sup}, &lib);
        controller.SetWindowSnapshotForTest([&] {
            ++looks;
            WindowCandidate w;
            w.id         = 1;
            w.pid        = OwnProcessId();
            w.image_path = exe;
            w.foreground = !minimized;
            w.minimized  = minimized;
            return std::vector<WindowCandidate>{w};
        });
        controller.SetExclusiveProbeForTest([&](uint64_t) { return exclusive.load(); });
        const auto wait = [&](bool want) {
            for (int i = 0; i < 500 && controller.CurrentExclusiveGame().has_value() != want; ++i) SleepMs(10);
            return controller.CurrentExclusiveGame().has_value() == want;
        };
        controller.Start();
        REQUIRE(wait(true));
        CHECK(controller.CurrentExclusiveGame()->pid == OwnProcessId());
        CHECK(controller.CurrentExclusiveGame()->exe_path == exe);
        CHECK(controller.CurrentExclusiveGame()->flag == FullscreenFlag::None);
        CHECK(wait_armed(displays));
        minimized = true; // what opening the overlay does
        exclusive = false;
        const int from = looks;  // the 4th look starts after 2 whole passes that saw it minimized
        for (int i = 0; i < 1000 && looks < from + 4; ++i) SleepMs(10);
        REQUIRE(looks >= from + 4);
        CHECK(controller.CurrentExclusiveGame().has_value());
        CHECK(sup.Armed() == displays);
        minimized = false;
        CHECK(wait(false));
        CHECK(wait_armed(true));
        controller.Stop();
    }
}

TEST_CASE("arm rule: every display off stops recording after the settle, and coming back is immediate") {
    ArmInputs off = Inputs(true, false, false, false);
    off.display_off = true;
    CHECK_FALSE(WantArmed(off));

    ArmState s;
    CHECK(StepArm(s, Inputs(true, false, false, false), 0, 10'000));
    CHECK(StepArm(s, off, 1'000, 10'000));  // a brief blank costs no barrier
    CHECK(StepArm(s, Inputs(true, false, false, false), 5'000, 10'000));
    CHECK_FALSE(s.leaving);
    CHECK(StepArm(s, off, 6'000, 10'000));
    CHECK_FALSE(StepArm(s, off, 16'000, 10'000));
    CHECK(StepArm(s, Inputs(true, false, false, false), 16'001, 10'000));
}

TEST_CASE("controller: Always + a display disarms with the display off and re-arms with it on, with no poll") {
    Ring ring;
    ring.Init(1024 * 1024, 64 * 1024);
    PipelineSupervisor sup(60, 10000, 2, &ring);
    sup.SetArmed(true);
    BufferController controller("desktop", "monitor", "", {&sup});
    controller.SetWindowSnapshotForTest([] { return std::vector<WindowCandidate>{}; });
    controller.SetDisarmSettleForTest(50);
    controller.Start();
    const auto wait_for = [&](bool armed) {
        for (int i = 0; i < 300 && sup.Armed() != armed; ++i) SleepMs(10);
        return sup.Armed() == armed;
    };
    controller.SetDisplayOff(true);
    CHECK(wait_for(false));
    // Switching on while it's off doesn't start a recording.
    controller.SetUserEnabled(false);
    controller.SetUserEnabled(true);
    SleepMs(50);
    CHECK_FALSE(sup.Armed());
    controller.SetDisplayOff(false);
    CHECK(wait_for(true));
    controller.Stop();
}

TEST_CASE("controller: a recording keeps capture armed with the switch off, and its end disarms") {
    Ring ring;
    ring.Init(1024 * 1024, 64 * 1024);
    PipelineSupervisor sup(60, 10000, 2, &ring);
    sup.SetArmed(true);
    BufferController controller("desktop", "monitor", "", {&sup});
    controller.SetWindowSnapshotForTest([] { return std::vector<WindowCandidate>{}; });
    std::vector<std::pair<bool, bool>> reach;  // under the controller's lock
    controller.SetReachSink([&](bool replay_on, bool recording) { reach.emplace_back(replay_on, recording); });
    controller.Start();
    const auto wait_for = [&](bool armed) {
        for (int i = 0; i < 300 && sup.Armed() != armed; ++i) SleepMs(10);
        return sup.Armed() == armed;
    };
    std::shared_ptr<void> hold = controller.HoldRecording();
    std::shared_ptr<void> second = controller.HoldRecording();  // a second monitor's: no change
    controller.SetUserEnabled(false);
    CHECK(sup.Armed());  // no immediate disarm
    SleepMs(50);
    CHECK(sup.Armed());  // nor on the worker's pass
    second.reset();
    SleepMs(50);
    CHECK(sup.Armed());
    hold.reset();
    CHECK(wait_for(false));
    controller.SetUserEnabled(true);
    CHECK(sup.Armed());
    controller.Stop();
    CHECK(reach == std::vector<std::pair<bool, bool>>{{true, true}, {false, true}, {false, false}, {true, false}});
}

TEST_CASE("Only in games says a game is ready once, when it opens and the buffer starts for it") {
    const std::wstring client = L"C:\\Games\\One\\client.exe", match = L"C:\\Games\\One\\match.exe",
                       other = L"C:\\Games\\Two\\two.exe";
    GameLibrary lib(LauncherRoots{}, L"");
    lib.SetDecisions({Entry(L"One", client.c_str(), true), Entry(L"One", match.c_str(), true),
                      Entry(L"Two", other.c_str(), true)});
    std::mutex mutex;
    std::vector<WindowCandidate> windows;
    std::vector<std::wstring>    ready;
    bool exclusive = false;
    int  passes = 0;
    std::string what;  // capture.target
    const auto show = [&](const std::vector<std::wstring>& exes) {  // the first is in front
        std::lock_guard<std::mutex> lock(mutex);
        windows.clear();
        for (const std::wstring& exe : exes) {
            WindowCandidate w;
            w.id         = std::hash<std::wstring>{}(exe);
            w.pid        = OwnProcessId();
            w.image_path = exe;
            w.foreground = windows.empty();
            windows.push_back(w);
        }
    };
    using Names = std::vector<std::wstring>;
    const auto run = [&](const char* mode, const char* target, const auto& steps) {
        ready.clear();
        what = target;
        BufferController c(mode, target, "", {}, &lib);
        c.SetDisarmSettleForTest(0);
        c.SetExclusiveProbeForTest([&](uint64_t) {
            std::lock_guard<std::mutex> lock(mutex);
            return exclusive;
        });
        c.SetWindowSnapshotForTest([&] {
            std::lock_guard<std::mutex> lock(mutex);
            ++passes;
            return windows;
        });
        c.SetGameReadySink([&](const std::wstring& name) {
            std::lock_guard<std::mutex> lock(mutex);
            ready.push_back(name);
        });
        c.Start();
        int wakes = 0;
        // What it has said once a whole pass has seen the windows as they are: the third to begin
        // from here comes after one that began and ended.
        const auto said = [&] {
            const auto count = [&] {
                std::lock_guard<std::mutex> lock(mutex);
                return passes;
            };
            const int want = count() + 3;
            for (int i = 0; i < 300 && count() < want; ++i) {
                c.SetTarget(what, std::to_string(++wakes));
                SleepMs(10);
            }
            CHECK(count() >= want);
            std::lock_guard<std::mutex> lock(mutex);
            return ready;
        };
        said();
        steps(c, said);
        c.Stop();
    };

    show({});
    run("game", "monitor", [&](BufferController& c, const auto& said) {
        show({client});
        CHECK(said() == Names{L"One"});
        show({match, client});  // the same game by name
        CHECK(said() == Names{L"One"});
        c.SetDisplayOff(true);
        CHECK(said() == Names{L"One"});
        c.SetDisplayOff(false);
        CHECK(said() == Names{L"One"});
        show({other, client});
        CHECK(said() == Names{L"One", L"Two"});
        show({client, other});  // back and forth between two open games
        CHECK(said() == Names{L"One", L"Two"});
        show({other});
        said();
        show({client, other});  // one of them closed and opened again
        CHECK(said() == Names{L"One", L"Two", L"One"});
        show({});
        said();
        show({client});
        CHECK(said() == Names{L"One", L"Two", L"One", L"One"});
    });
    // Already open when the engine starts.
    show({client, other});
    run("game", "monitor", [&](BufferController&, const auto& said) {
        CHECK(said().empty());
        show({other, client});
        CHECK(said().empty());
    });
    exclusive = true;
    run("game", "game", [&](BufferController&, const auto& said) {
        CHECK(said().empty());
        {
            std::lock_guard<std::mutex> lock(mutex);
            exclusive = false;
        }
        CHECK(said().empty());
    });
    run("game", "window", [&](BufferController&, const auto& said) {
        CHECK(said().empty());
        what = "monitor";  // the setting changed, no game opened
        CHECK(said().empty());
    });
    show({});
    run("desktop", "monitor", [&](BufferController& c, const auto& said) {
        show({client});
        CHECK(said().empty());
        c.SetMode("game");  // the setting changed, no game opened
        CHECK(said().empty());
    });
    show({});
    run("game", "monitor", [&](BufferController& c, const auto& said) {
        c.SetUserEnabled(false);
        show({client});
        CHECK(said().empty());
        c.SetUserEnabled(true);  // the switch has its own answer
        CHECK(said().empty());
    });
    // Exclusive fullscreen: The game can't record it, so the buffer starts once it leaves that.
    show({});
    exclusive = true;
    run("game", "game", [&](BufferController&, const auto& said) {
        show({client});
        CHECK(said().empty());
        {
            std::lock_guard<std::mutex> lock(mutex);
            exclusive = false;
        }
        CHECK(said() == Names{L"One"});
    });
}

// Two games open while a display records: the one in front is the one on screen.
TEST_CASE("Always + displays with two games: the clip follows the one in front") {
    const std::wstring first = L"C:\\Games\\First\\first.exe", second = L"C:\\Games\\Second\\second.exe";
    GameLibrary lib(LauncherRoots{}, L"");
    lib.SetDecisions({Entry(L"First", first.c_str(), true), Entry(L"Second", second.c_str(), true)});
    std::mutex mutex;
    bool second_in_front = false;
    const auto snapshot = [&] {
        std::lock_guard<std::mutex> lock(mutex);
        WindowCandidate one, two;
        one.id = 1;
        one.image_path = first;
        one.foreground = !second_in_front;
        two.id = 2;
        two.image_path = second;
        two.foreground = second_in_front;
        return std::vector<WindowCandidate>{one, two};
    };
    {
        BufferController controller("desktop", "monitor", "", {}, &lib);
        controller.SetWindowSnapshotForTest(snapshot);
        controller.Start();
        const auto wait_for_folder = [&](const std::wstring& want) {
            for (int i = 0; i < 300 && controller.CurrentGameFolder() != want; ++i) SleepMs(10);
            return controller.CurrentGameFolder() == want;
        };
        CHECK(wait_for_folder(L"First"));
        {
            std::lock_guard<std::mutex> lock(mutex);
            second_in_front = true;
        }
        controller.SetTarget("monitor", "wake");
        CHECK(wait_for_folder(L"Second"));
        controller.Stop();
    }
}

TEST_CASE("arming: a game that goes away disarms only after the settle; one that comes back costs nothing") {
    constexpr int64_t kSettle = 10'000;
    ArmState s;
    CHECK(StepArm(s, Inputs(true, true, false, true), 0, kSettle));  // arms at once

    // The window is recreated (fullscreen toggle): gone for 3 s, back. No disarm, so no barrier.
    CHECK(StepArm(s, Inputs(true, true, false, false), 1'000, kSettle));
    CHECK(StepArm(s, Inputs(true, true, false, false), 4'000, kSettle));
    CHECK(StepArm(s, Inputs(true, true, false, true), 4'500, kSettle));
    CHECK_FALSE(s.leaving);

    // The game quits: still armed until the settle has passed since it went, counted afresh.
    CHECK(StepArm(s, Inputs(true, true, false, false), 20'000, kSettle));
    CHECK(StepArm(s, Inputs(true, true, false, false), 29'999, kSettle));
    CHECK_FALSE(StepArm(s, Inputs(true, true, false, false), 30'000, kSettle));
    CHECK_FALSE(StepArm(s, Inputs(true, true, false, false), 90'000, kSettle));

    // The switch turned off disarms at once, no settle.
    CHECK(StepArm(s, Inputs(true, true, false, true), 100'000, kSettle));
    CHECK_FALSE(StepArm(s, Inputs(false, true, false, true), 100'001, kSettle));
    // And back on with the game still open: at once.
    CHECK(StepArm(s, Inputs(true, true, false, true), 100'002, kSettle));
}

}  // TEST_SUITE

TEST_CASE("SanitizeFolderName: reserved device names, with or without an extension") {
    CHECK(SanitizeFolderName(L"CON") == L"CON_");
    CHECK(SanitizeFolderName(L"con.foo") == L"con_.foo");
    CHECK(SanitizeFolderName(L"LPT1.tar.gz") == L"LPT1_.tar.gz");
    CHECK(SanitizeFolderName(L"NUL .x") == L"NUL_ .x");
    CHECK(SanitizeFolderName(L"Control") == L"Control");
    CHECK(SanitizeFolderName(L"CONSOLE.foo") == L"CONSOLE.foo");
    CHECK(SanitizeFolderName(std::wstring(100, L'x')).size() == 64);
}

TEST_CASE("ForegroundRescoreDue: every 5 s for the first minute of focus") {
    CHECK_FALSE(ForegroundRescoreDue(4'000, 4'000));
    CHECK(ForegroundRescoreDue(5'000, 5'000));
    CHECK_FALSE(ForegroundRescoreDue(7'000, 2'000));
    CHECK(ForegroundRescoreDue(59'000, 5'000));
    CHECK_FALSE(ForegroundRescoreDue(60'000, 5'000));
}

}  // namespace ombra::test
