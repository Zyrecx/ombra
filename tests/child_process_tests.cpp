// Running this executable again as a short-lived child (child_process.h). The child is this test program: main
// hands `child-test ...` to RunTestChild.
#include <doctest/doctest.h>

#include "ombra/child_process.h"
#include "ombra/json.h"
#include "ombra/protocol.h"
#include "ombra/util.h"
#include "ombra/wake_event.h"
#include "support/child_verbs.h"
#include "support/raw_pipe.h"

#include <chrono>
#include <string>
#include <thread>
#include <vector>

namespace ombra::test {

namespace {

// A new monitor list, sent over the overlay's own protocol: only a program the engine takes for the overlay
// gets an answer (engine_linux_tests.cpp).
int SendMonitors() {
    const auto ask = [](RawPipeClient& client, const JsonValue& request) {
        if (!client.Send(request)) return false;
        const JsonValue  answer = client.Receive(10000);
        const JsonValue* ok     = answer.Find("ok");
        WriteChildLine(WriteJsonCompact(answer));
        return ok && ok->b;
    };
    RawPipeClient client;
    if (!client.Connected()) return 2;
    JsonValue hello = JsonValue::MakeObject();
    hello.Set("type", JsonValue::MakeStr("hello"));
    hello.Set("id", JsonValue::MakeNum(1));
    hello.Set("v", JsonValue::MakeNum(kProtocolVersion));
    if (!ask(client, hello)) return 3;

    JsonValue monitors = JsonValue::MakeArray();
    monitors.arr.push_back(JsonValue::MakeStr("primary"));
    JsonValue patch = JsonValue::MakeObject();
    patch.Set("capture.monitors", std::move(monitors));
    JsonValue set = JsonValue::MakeObject();
    set.Set("type", JsonValue::MakeStr("set_config"));
    set.Set("id", JsonValue::MakeNum(2));
    set.Set("config", std::move(patch));
    return ask(client, set) ? 0 : 4;
}

}  // namespace

int RunTestChild(const std::vector<std::string>& args) {
    const std::string what = args.size() > 1 ? args[1] : "";
    if (what == "echo") {
        for (size_t i = 2; i < args.size(); ++i) WriteChildLine("[" + args[i] + "]");
        return 7;
    }
    if (what == "monitors") return SendMonitors();
    if (what == "flood") {
        const std::string line(1023, 'x');
        for (int i = 0; i < 1024; ++i) WriteChildLine(line);
        return 0;
    }
    if (what == "chatter") {
        for (const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(30); std::chrono::steady_clock::now() < end;)
            WriteChildLine(std::string(1023, 'x'));
    }
    if (what == "stall") EndChildWhenStuck(200, 60000, "gave up");
    if (what == "wait" || what == "stall") {
        WriteChildLine("waiting");
        std::this_thread::sleep_for(std::chrono::seconds(30));
    }
    return 1;
}

TEST_CASE("child: it gets each argument whole, and its output and exit code come back") {
    const std::vector<std::wstring> odd{L"two words", L"", L"a \"quote\"", L"C:\\ends in\\", L"\\\\\"", L"\u00e9\u65e5"};
    std::vector<std::wstring>       args{L"child-test", L"echo"};
    std::string                     expected;
    for (const std::wstring& arg : odd) {
        args.push_back(arg);
        expected += "[" + NarrowUtf8(arg) + "]\n";
    }
    for (const bool below_normal : {false, true}) {
        const ChildRun run = RunThisExe(args, WakeEvent::kNoHandle, 20000, below_normal);
        CHECK(run.error == "");
        CHECK(run.output == expected);
        CHECK(run.exit_code == 7);
        CHECK_FALSE(run.timed_out);
        CHECK_FALSE(run.stopped);
    }
}

TEST_CASE("child: more output than is kept doesn't hold it up") {
    const ChildRun run = RunThisExe({L"child-test", L"flood"}, WakeEvent::kNoHandle, 20000);
    CHECK(run.exit_code == 0);
    CHECK_FALSE(run.timed_out);
    CHECK(run.output.size() >= 256u << 10);
    CHECK(run.output.size() < 300u << 10);
}

TEST_CASE("child: one that hangs ends at the timeout, at the stop event, or by its own deadline") {
    const ChildRun late = RunThisExe({L"child-test", L"wait"}, WakeEvent::kNoHandle, 2000);
    CHECK(late.timed_out);
    CHECK_FALSE(late.stopped);
    CHECK_FALSE(late.lingering);
    CHECK(late.exit_code != 0);
    CHECK(late.output == "waiting\n");  // what came before the end is kept
    CHECK(late.elapsed_ms < 15000);

    const ChildRun chatter = RunThisExe({L"child-test", L"chatter"}, WakeEvent::kNoHandle, 2000);
    CHECK(chatter.timed_out);
    CHECK(chatter.elapsed_ms < 15000);

    StopEvent stop;
    stop.Set();
    const ChildRun stopped = RunThisExe({L"child-test", L"wait"}, stop.Native(), 20000);
    CHECK(stopped.stopped);
    CHECK_FALSE(stopped.timed_out);

    const ChildRun stalled = RunThisExe({L"child-test", L"stall"}, WakeEvent::kNoHandle, 20000);
    CHECK_FALSE(stalled.timed_out);
    CHECK(stalled.exit_code == 1);
    CHECK(stalled.output == "waiting\ntimeout=stall\ngave up\n");
}

}  // namespace ombra::test
