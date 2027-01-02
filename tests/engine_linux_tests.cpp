// The real engine program, started and stopped by its own command line in the tests' folder (test_env.h).
#include <doctest/doctest.h>

#include "support/process.h"
#include "support/test_env.h"

#include "ombra/brand.h"
#include "ombra/json.h"
#include "ombra/pipe_io.h"
#include "ombra/proc_linux.h"

#include <chrono>
#include <filesystem>
#include <string>
#include <thread>

#include <unistd.h>

namespace ombra::test {

namespace {

std::wstring OwnFolder() {
    const std::wstring self = ProcessImagePath(getpid());
    return self.substr(0, self.rfind(L'/') + 1);
}

// The engine program in `folder`, which ends in a slash.
ProcessResult Ombra(const std::wstring& args, const std::wstring& folder = OwnFolder()) {
    return RunProcess(Quote(folder + L"" OMBRA_ENGINE_EXE) + L" " + args, 60000);
}

// Ends the engine however the test leaves.
struct StopAtEnd {
    std::wstring folder = OwnFolder();
    ~StopAtEnd() { Ombra(L"stop", folder); }
};

// The engine that answers now, 0 when none does.
uint32_t EnginePid() {
    EnginePipe pipe;
    return pipe.Open() == EnginePipe::Opened::Yes ? static_cast<uint32_t>(pipe.EnginePid()) : 0;
}

}  // namespace

TEST_CASE("engine: starts, answers and stops by its command line") {
    const ProcessResult none = Ombra(L"status");
    REQUIRE(none.launched);
    CHECK(none.exit_code == 3);  // not running
    CHECK_FALSE(none.err.empty());

    const StopAtEnd     stop;
    const ProcessResult start = Ombra(L"start");
    INFO(start.err);
    REQUIRE(start.exit_code == 0);

    const ProcessResult status = Ombra(L"status --json");
    INFO(status.err);
    CHECK(status.exit_code == 0);
    JsonValue answer;
    REQUIRE_NOTHROW(answer = ParseJson(status.out));
    const JsonValue* ok = answer.Find("ok");
    REQUIRE(ok);
    CHECK(ok->b);

    CHECK(Ombra(L"start").exit_code == 0);  // already running is fine

    const ProcessResult stopped = Ombra(L"stop");
    INFO(stopped.err);
    CHECK(stopped.exit_code == 0);
    CHECK(Ombra(L"status").exit_code == 3);
}

TEST_CASE("engine: a new monitor list starts it again") {
    // Only the overlay beside the engine may change settings, so this test program plays it: a copy by its name,
    // next to a copy of the engine.
    namespace fs = std::filesystem;
    const fs::path dir = TestOutputPath(L"engine_and_overlay");
    fs::create_directories(dir);
    const std::wstring folder = dir.wstring() + L"/";
    fs::copy_file(OwnFolder() + L"" OMBRA_ENGINE_EXE, folder + L"" OMBRA_ENGINE_EXE);
    fs::copy_file(ProcessImagePath(getpid()), folder + L"" OMBRA_UI_EXE);

    const StopAtEnd stop{folder};
    REQUIRE(Ombra(L"start", folder).exit_code == 0);
    const uint32_t first = EnginePid();
    REQUIRE(first != 0);
    const ProcessResult sent = RunProcess(Quote(folder + L"" OMBRA_UI_EXE) + L" child-test monitors", 30000);
    INFO(sent.out);
    REQUIRE(sent.exit_code == 0);

    uint32_t   second = first;
    const auto until  = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while ((second == first || second == 0) && std::chrono::steady_clock::now() < until) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        second = EnginePid();
    }
    CHECK(second != 0);
    CHECK(second != first);
    CHECK(Ombra(L"status", folder).exit_code == 0);
}

TEST_CASE("engine: an argument it doesn't know is an error, not a start") {
    const ProcessResult r = Ombra(L"nonsense");
    CHECK(r.exit_code == 1);
    CHECK(r.err.find("nonsense") != std::string::npos);
}

}  // namespace ombra::test
