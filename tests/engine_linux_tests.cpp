// The real engine program, started and stopped by its own command line in the tests' folder (test_env.h).
#include <doctest/doctest.h>

#include "support/process.h"
#include "support/raw_pipe.h"

#include "ombra/brand.h"
#include "ombra/json.h"
#include "ombra/pipe_io.h"
#include "ombra/proc_linux.h"
#include "ombra/protocol.h"

#include <chrono>
#include <string>
#include <thread>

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
    const StopAtEnd stop;
    REQUIRE(Ombra(L"start").exit_code == 0);
    const uint32_t first = EnginePid();
    REQUIRE(first != 0);
    {
        RawPipeClient client;
        REQUIRE(client.Connected());
        JsonValue hello = JsonValue::MakeObject();
        hello.Set("type", JsonValue::MakeStr("hello"));
        hello.Set("id", JsonValue::MakeNum(1));
        hello.Set("v", JsonValue::MakeNum(kProtocolVersion));
        REQUIRE(client.Send(hello));
        REQUIRE(client.Receive().Find("ok"));

        JsonValue monitors = JsonValue::MakeArray();
        monitors.arr.push_back(JsonValue::MakeStr("primary"));
        JsonValue patch = JsonValue::MakeObject();
        patch.Set("capture.monitors", std::move(monitors));
        JsonValue set = JsonValue::MakeObject();
        set.Set("type", JsonValue::MakeStr("set_config"));
        set.Set("id", JsonValue::MakeNum(2));
        set.Set("config", std::move(patch));
        REQUIRE(client.Send(set));
        const JsonValue  answer = client.Receive(10000);
        const JsonValue* ok     = answer.Find("ok");
        REQUIRE(ok);
        CHECK(ok->b);
    }

    uint32_t   second = first;
    const auto until  = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while ((second == first || second == 0) && std::chrono::steady_clock::now() < until) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        second = EnginePid();
    }
    CHECK(second != 0);
    CHECK(second != first);
    CHECK(Ombra(L"status").exit_code == 0);
}

TEST_CASE("engine: an argument it doesn't know is an error, not a start") {
    const ProcessResult r = Ombra(L"nonsense");
    CHECK(r.exit_code == 1);
    CHECK(r.err.find("nonsense") != std::string::npos);
}

}  // namespace ombra::test
