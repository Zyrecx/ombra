#include <doctest/doctest.h>

#include "ombra/child_process.h"
#include "ombra/engine_system.h"
#include "ombra/util.h"
#include "ombra/wake_event.h"
#include "support/test_env.h"

#include <algorithm>
#include <chrono>
#include <future>
#include <thread>

using namespace ombra;
using ombra::test::SetEnvVar;

TEST_CASE("engine system: a variable taken is gone for the next one who asks") {
    const std::wstring longer(300, L'7');
    for (const std::wstring& value : {std::wstring(L"12"), longer}) {
        SetEnvVar("OMBRA_TEST_TAKEN", value);
        CHECK(TakeEnvVar(L"OMBRA_TEST_TAKEN") == value);
        CHECK(TakeEnvVar(L"OMBRA_TEST_TAKEN").empty());
    }
}

TEST_CASE("engine system: the process list holds this one, by its program's file name") {
    const auto processes = SnapshotProcesses();
    REQUIRE(processes);
    const auto self = std::find_if(processes->begin(), processes->end(),
                                   [](const RunningProcess& p) { return p.pid == OwnProcessId(); });
    REQUIRE(self != processes->end());
    CHECK(self->exe.starts_with(L"ombra-tests"));
}

TEST_CASE("engine system: no wait for an engine that isn't there, or a number another program has") {
    CHECK_FALSE(WaitForEngineProcess(0));
    const auto processes = SnapshotProcesses();
    REQUIRE(processes);
    const auto self = std::find_if(processes->begin(), processes->end(),
                                   [](const RunningProcess& p) { return p.pid == OwnProcessId(); });
    REQUIRE(self != processes->end());
    CHECK_FALSE(WaitForEngineProcess(self->parent_pid));  // whatever started the tests
}

TEST_CASE("engine system: the wait for an engine lasts until it has ended") {
    using namespace std::chrono_literals;
    StopEvent stop;
    auto      child = std::async(std::launch::async, [&] { return RunThisExe({L"child-test", L"wait"}, stop.Native(), 20000); });
    uint32_t  pid   = 0;
    for (int i = 0; i < 500 && !pid; ++i) {
        for (const RunningProcess& p : SnapshotProcesses().value_or(std::vector<RunningProcess>{}))
            if (p.parent_pid == OwnProcessId() && p.exe.starts_with(L"ombra-tests")) pid = p.pid;
        if (!pid) std::this_thread::sleep_for(10ms);
    }
    auto       waited  = std::async(std::launch::async, [&] { return WaitForEngineProcess(pid); });
    const bool waiting = waited.wait_for(200ms) == std::future_status::timeout;
    stop.Set();
    (void)child.get();
    CHECK(pid != 0);
    CHECK(waiting);
    CHECK(waited.get());
}

TEST_CASE("engine system: the system's build is known") {
    CHECK_FALSE(OsBuildString().empty());
    CHECK(OsBuildString() != L"unknown");
}
