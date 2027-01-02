// What the engine's requests ask of Linux itself (engine_pipe_system.h), and its main loop (engine_loop.h).

#include <doctest/doctest.h>

#include "support/scoped_env_linux.h"

#include "ombra/engine_loop.h"
#include "ombra/engine_pipe_system.h"

#include <algorithm>
#include <string>
#include <thread>
#include <vector>

namespace ombra::test {

TEST_CASE("engine loop: nothing to end before it runs, and asking ends the wait") {
    CHECK_FALSE(QuitEngineLoop());
    CHECK_FALSE(EngineLoopRunning());
    SetEngineLoopThread();
    CHECK(EngineLoopRunning());
    std::thread other([] { CHECK(QuitEngineLoop()); });
    WaitForEngineQuit();
    other.join();
    WaitForEngineQuit();  // asked once is enough
    EngineLoopEnded();
    CHECK_FALSE(EngineLoopRunning());
    CHECK(QuitEngineLoop());  // already closing: whoever asks gets what they asked for
}

TEST_CASE("self-restart: what the successor is handed is in its environment once, and the rest stays") {
    const ScopedEnv older("OMBRA_TEST_RESTARTED", "1"), longer("OMBRA_TEST_RESTARTED_TOO", "kept");
    const auto      entries = EnvironmentWith({{L"OMBRA_TEST_RESTARTED", L"42"}, {L"OMBRA_TEST_NEW", L"7"}});
    const auto      count   = [&](const std::string& entry) { return std::count(entries.begin(), entries.end(), entry); };
    CHECK(count("OMBRA_TEST_RESTARTED=42") == 1);
    CHECK(count("OMBRA_TEST_RESTARTED=1") == 0);
    CHECK(count("OMBRA_TEST_NEW=7") == 1);
    CHECK(count("OMBRA_TEST_RESTARTED_TOO=kept") == 1);
}

TEST_CASE("system memory: a total, and a share of it in use") {
    const auto memory = ReadSystemMemory();
    REQUIRE(memory);
    CHECK(memory->total_mb > 256);
    CHECK(memory->load_pct > 0);
    CHECK(memory->load_pct < 100);
}

}  // namespace ombra::test
