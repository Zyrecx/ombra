// The real engine program, started and stopped by its own command line in the tests' folder (test_env.h).
#include <doctest/doctest.h>

#include "support/process.h"

#include "ombra/brand.h"
#include "ombra/json.h"
#include "ombra/proc_linux.h"

#include <string>

#include <unistd.h>

namespace ombra::test {

namespace {

ProcessResult Ombra(const std::wstring& args) {
    std::wstring program = ProcessImagePath(getpid());
    program.replace(program.rfind(L'/') + 1, std::wstring::npos, L"" OMBRA_ENGINE_EXE);
    return RunProcess(Quote(program) + L" " + args, 60000);
}

// Ends the engine however the test leaves.
struct StopAtEnd {
    ~StopAtEnd() { Ombra(L"stop"); }
};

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

TEST_CASE("engine: an argument it doesn't know is an error, not a start") {
    const ProcessResult r = Ombra(L"nonsense");
    CHECK(r.exit_code == 1);
    CHECK(r.err.find("nonsense") != std::string::npos);
}

}  // namespace ombra::test
