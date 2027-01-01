// process_watch_win.cpp: processes of our own, ended when the test says so.

#include <doctest/doctest.h>

#include "ombra/process_watch.h"

#include <windows.h>

#include <atomic>
#include <chrono>
#include <memory>
#include <string>
#include <thread>

using namespace ombra;

namespace {

void SleepMs(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

bool Reaches(const std::atomic<int>& count, int want) {
    for (int i = 0; i < 1000 && count < want; ++i) SleepMs(5);
    return count >= want;
}

// Never gets to run: it is made suspended, and ended.
struct Child {
    std::wstring        exe;
    PROCESS_INFORMATION pi{};

    Child() {
        wchar_t system[MAX_PATH]{};
        GetSystemDirectoryW(system, MAX_PATH);
        exe = std::wstring(system) + L"\\cmd.exe";
        STARTUPINFOW si{sizeof(si)};
        REQUIRE(CreateProcessW(exe.c_str(), nullptr, nullptr, nullptr, FALSE, CREATE_SUSPENDED | CREATE_NO_WINDOW, nullptr,
                               nullptr, &si, &pi));
    }
    ~Child() {
        End(1);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
    void End(UINT code) {
        TerminateProcess(pi.hProcess, code);
        WaitForSingleObject(pi.hProcess, 5000);
    }
};

}  // namespace

TEST_CASE("process watch: calls once, when the process ends") {
    Child            child;
    std::atomic<int> calls{0};
    const auto       watch = ProcessWatch::Create([&] { ++calls; });
    REQUIRE(watch);
    watch->Start(child.pi.hProcess);
    SleepMs(50);
    CHECK(calls == 0);
    child.End(7);
    REQUIRE(Reaches(calls, 1));
    CHECK(ProcessExitCode(child.pi.hProcess) == 7);
    SleepMs(50);
    CHECK(calls == 1);
}

TEST_CASE("process watch: one that has ended already calls too") {
    Child            child;
    std::atomic<int> calls{0};
    child.End(0);
    const auto watch = ProcessWatch::Create([&] { ++calls; });
    REQUIRE(watch);
    watch->Start(child.pi.hProcess);
    CHECK(Reaches(calls, 1));
}

TEST_CASE("process watch: none once it is gone, started or not") {
    Child            child;
    std::atomic<int> calls{0};
    auto             watch = ProcessWatch::Create([&] { ++calls; });
    REQUIRE(watch);
    watch->Start(child.pi.hProcess);
    watch.reset();
    REQUIRE(ProcessWatch::Create([&] { ++calls; }));
    child.End(0);
    SleepMs(50);
    CHECK(calls == 0);
}

TEST_CASE("process watch: its end waits for a callback under way") {
    Child            child;
    std::atomic<int> started{0}, ended{0};
    auto             watch = ProcessWatch::Create([&] {
        ++started;
        SleepMs(100);
        ++ended;
    });
    REQUIRE(watch);
    watch->Start(child.pi.hProcess);
    child.End(0);
    REQUIRE(Reaches(started, 1));
    watch.reset();
    CHECK(ended == 1);
}

TEST_CASE("process watch: its callback may destroy it, and goes on") {
    Child                         child;
    std::atomic<int>              calls{0};
    std::unique_ptr<ProcessWatch> watch;
    const std::string             kept(100, 'x');  // in the callback's own memory, freed if the watch took it along
    watch = ProcessWatch::Create([&, kept] {
        watch.reset();
        if (kept == std::string(100, 'x')) ++calls;
    });
    REQUIRE(watch);
    watch->Start(child.pi.hProcess);
    child.End(0);
    REQUIRE(Reaches(calls, 1));
    CHECK_FALSE(watch);
}

TEST_CASE("watched process: opened under its own name only, and it tells when it ended") {
    Child                           child;
    std::atomic<int>                calls{0};
    std::unique_ptr<WatchedProcess> process;
    const auto                      open = [&](DWORD pid, const std::wstring& exe) {
        return WatchedProcess::Open(pid, exe, [&] { ++calls; }, process);
    };
    CHECK(open(child.pi.dwProcessId, L"C:\\somewhere\\else.exe") == WatchedProcess::Opened::kAnother);
    CHECK(open(0, child.exe) == WatchedProcess::Opened::kRefused);
    CHECK_FALSE(process);
    REQUIRE(open(child.pi.dwProcessId, child.exe) == WatchedProcess::Opened::kYes);
    CHECK(process->Running());
    CHECK(ProcessRuns(child.pi.dwProcessId, child.exe));
    CHECK_FALSE(ProcessRuns(child.pi.dwProcessId, L"C:\\somewhere\\else.exe"));
    CHECK(ProcessStartTime(child.pi.dwProcessId, child.exe) != 0);
    CHECK(ProcessStartTime(child.pi.dwProcessId, L"C:\\somewhere\\else.exe") == 0);
    child.End(0);
    CHECK(Reaches(calls, 1));
    CHECK_FALSE(process->Running());
    // Still there to open, as we hold it.
    CHECK_FALSE(ProcessRuns(child.pi.dwProcessId, child.exe));
    CHECK(ProcessStartTime(child.pi.dwProcessId, child.exe) == 0);
}
