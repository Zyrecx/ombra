// The engine's main loop (engine_loop.h): how it ends, and the step it repeats.

#include <doctest/doctest.h>

#include "ombra/engine_loop.h"

#include <chrono>
#include <functional>
#include <optional>
#include <thread>

#ifdef _WIN32
#include <windows.h>
#endif

namespace ombra::test {

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

namespace {

void RunLoop() {
#ifdef _WIN32
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) DispatchMessageW(&msg);
#else
    WaitForEngineQuit();
#endif
}

// On a thread of its own, as the quit goes to a thread's queue on Windows: another test's loop must not get it.
void OnLoopThread(const std::function<void()>& body) {
    std::thread([&] {
#ifdef _WIN32
        MSG msg;
        PeekMessageW(&msg, nullptr, 0, 0, PM_NOREMOVE);  // makes the thread's queue
#endif
        body();
        EngineLoopEnded();
    }).join();
}

}  // namespace

// First in the file: it needs a process in which no loop ran yet.
TEST_CASE("engine loop: nothing to end before it runs; once it has ended nothing restarts the engine, and a quit still succeeds") {
    CHECK_FALSE(EngineLoopRunning());
    CHECK_FALSE(QuitEngineLoop());
    bool running = false, quit = false, after = true, quit_after = false;
    OnLoopThread([&] {
        SetEngineLoopThread();
        running = EngineLoopRunning();
        std::thread([&] { quit = QuitEngineLoop(); }).join();
        RunLoop();
        EngineLoopEnded();
        after      = EngineLoopRunning();
        quit_after = QuitEngineLoop();  // already closing: whoever asks gets what they asked for
    });
    CHECK(running);
    CHECK(quit);
    CHECK_FALSE(after);
    CHECK(quit_after);
}

TEST_CASE("engine loop: a step woken before the loop runs is run, then repeats until it returns no delay") {
    int runs = 0;
    OnLoopThread([&] {
        SetLoopStep([&]() -> std::optional<std::chrono::milliseconds> {
            if (++runs < 3) return 1ms;
            // Long enough for a repeat that shouldn't come.
            std::thread([] { std::this_thread::sleep_for(60ms); QuitEngineLoop(); }).detach();
            return std::nullopt;
        });
        WakeLoopStep();
        SetEngineLoopThread();
        RunLoop();
    });
    CHECK(runs == 3);
}

TEST_CASE("engine loop: a wake runs the step before its delay is over, and a quit doesn't wait for it") {
    int        runs  = 0;
    const auto start = Clock::now();
    OnLoopThread([&] {
        SetLoopStep([&]() -> std::optional<std::chrono::milliseconds> {
            if (++runs == 1) std::thread(WakeLoopStep).detach();
            else std::thread(QuitEngineLoop).detach();
            return 60s;
        });
        WakeLoopStep();
        SetEngineLoopThread();
        RunLoop();
    });
    CHECK(runs == 2);
    CHECK(Clock::now() - start < 30s);
}

TEST_CASE("engine loop: a new step doesn't take over the old one's wake") {
    int old_runs = 0, new_runs = 0;
    OnLoopThread([&] {
        SetLoopStep([&]() -> std::optional<std::chrono::milliseconds> { ++old_runs; return 1ms; });
        WakeLoopStep();
        SetLoopStep([&]() -> std::optional<std::chrono::milliseconds> { ++new_runs; return std::nullopt; });
        SetEngineLoopThread();
        std::thread([] { std::this_thread::sleep_for(30ms); QuitEngineLoop(); }).detach();
        RunLoop();
    });
    CHECK(old_runs == 0);
    CHECK(new_runs == 0);
}

TEST_CASE("engine loop: no step runs once the loop has ended") {
    int runs = 0;
    OnLoopThread([&] {
        SetLoopStep([&]() -> std::optional<std::chrono::milliseconds> {
            ++runs;
            return 1ms;
        });
        SetEngineLoopThread();
        QuitEngineLoop();
        RunLoop();
        EngineLoopEnded();
        WakeLoopStep();
        SetEngineLoopThread();
        std::thread([] { std::this_thread::sleep_for(30ms); QuitEngineLoop(); }).detach();
        RunLoop();
    });
    CHECK(runs == 0);
}

}  // namespace ombra::test
