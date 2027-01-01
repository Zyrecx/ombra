// process_watch_win.cpp and process_watch_linux.cpp: processes of our own, ended when the test says so.

#include <doctest/doctest.h>

#include "ombra/process_watch.h"
#include "support/test_env.h"

#ifdef _WIN32
#include <windows.h>
#else
#include "ombra/files.h"
#include "ombra/proc_linux.h"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
extern "C" {  // some glibc versions leave it out of the header, and the link fails
#include <sys/pidfd.h>
}

#include <cerrno>
#endif

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>
#include <utility>

using namespace ombra;

namespace {

void SleepMs(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

bool Reaches(const std::atomic<int>& count, int want) {
    for (int i = 0; i < 1000 && count < want; ++i) SleepMs(5);
    return count >= want;
}

#ifdef _WIN32

const std::wstring kElsewhere = L"C:\\somewhere\\else.exe";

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
    uint32_t                Id() const { return pi.dwProcessId; }
    WakeEvent::NativeHandle Process() const { return pi.hProcess; }
    void End(uint8_t code) {
        TerminateProcess(pi.hProcess, code);
        WaitForSingleObject(pi.hProcess, 5000);
    }
};

#else

const std::wstring kElsewhere = L"/somewhere/else";

// A fork of this program that only waits to be told its exit code. Also ends if the test does.
struct Child {
    std::wstring exe = ProcessImagePath(getpid());
    pid_t        pid = -1;
    int          process = -1, tell = -1;

    Child() {
        int ends[2];
        REQUIRE(pipe2(ends, O_CLOEXEC) == 0);
        pid = fork();
        if (pid == 0) {  // system calls only: the other threads, and their locks, aren't here
            close(ends[1]);
            uint8_t code = 1;
            while (read(ends[0], &code, 1) < 0 && errno == EINTR) {}
            _exit(code);
        }
        close(ends[0]);
        tell = ends[1];
        REQUIRE(pid > 0);
        process = pidfd_open(pid, 0);
        REQUIRE(process >= 0);
    }
    ~Child() {
        End(1);
        while (waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {}
        close(process);
    }
    uint32_t                Id() const { return static_cast<uint32_t>(pid); }
    WakeEvent::NativeHandle Process() const { return process; }
    // Not collected until this goes, as on Windows a process stays while a handle to it does.
    void End(uint8_t code) {
        if (tell < 0) return;
        CHECK(write(tell, &code, 1) == 1);
        close(std::exchange(tell, -1));
        pollfd ended{process, POLLIN, 0};
        while (poll(&ended, 1, 5000) < 0 && errno == EINTR) {}
    }
};

#endif

}  // namespace

TEST_CASE("process watch: calls once, when the process ends") {
    Child            child;
    std::atomic<int> calls{0};
    const auto       watch = ProcessWatch::Create([&] { ++calls; });
    REQUIRE(watch);
    watch->Start(child.Process());
    SleepMs(50);
    CHECK(calls == 0);
    child.End(7);
    REQUIRE(Reaches(calls, 1));
    CHECK(ProcessExitCode(child.Process()) == 7);
    CHECK(ProcessExitCode(child.Process()) == 7);  // and again
    SleepMs(50);
    CHECK(calls == 1);
}

TEST_CASE("process watch: one that has ended already calls too") {
    Child            child;
    std::atomic<int> calls{0};
    child.End(0);
    const auto watch = ProcessWatch::Create([&] { ++calls; });
    REQUIRE(watch);
    watch->Start(child.Process());
    CHECK(Reaches(calls, 1));
}

TEST_CASE("process watch: none once it is gone, started or not") {
    Child            child;
    std::atomic<int> calls{0};
    auto             watch = ProcessWatch::Create([&] { ++calls; });
    REQUIRE(watch);
    watch->Start(child.Process());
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
    watch->Start(child.Process());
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
    watch->Start(child.Process());
    child.End(0);
    REQUIRE(Reaches(calls, 1));
    CHECK_FALSE(watch);
}

TEST_CASE("watched process: opened under its own name only, and it tells when it ended") {
    Child                           child;
    std::atomic<int>                calls{0};
    std::unique_ptr<WatchedProcess> process;
    const auto                      open = [&](uint32_t pid, const std::wstring& exe) {
        return WatchedProcess::Open(pid, exe, [&] { ++calls; }, process);
    };
    CHECK(open(child.Id(), kElsewhere) == WatchedProcess::Opened::kAnother);
    CHECK(open(0, child.exe) == WatchedProcess::Opened::kRefused);
    CHECK_FALSE(process);
    REQUIRE(open(child.Id(), child.exe) == WatchedProcess::Opened::kYes);
    CHECK(process->Running());
    CHECK(ProcessRuns(child.Id(), child.exe));
    CHECK_FALSE(ProcessRuns(child.Id(), kElsewhere));
    // In 100 ns steps since 1601. A minute of room: for a slow machine, not for another unit.
    const double now = std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
    CHECK(std::abs(static_cast<double>(ProcessStartTime(child.Id(), child.exe)) / 1e7 - 11644473600.0 - now) < 60);
    CHECK(ProcessStartTime(child.Id(), kElsewhere) == 0);
    child.End(0);
    CHECK(Reaches(calls, 1));
    CHECK_FALSE(process->Running());
    // Still there to open, as we hold it.
    CHECK_FALSE(ProcessRuns(child.Id(), child.exe));
    CHECK(ProcessStartTime(child.Id(), child.exe) == 0);
}

#ifndef _WIN32
TEST_CASE("process watch: one that a signal ended has 128 and its number as exit code") {
    Child            child;
    std::atomic<int> calls{0};
    const auto       watch = ProcessWatch::Create([&] { ++calls; });
    REQUIRE(watch);
    watch->Start(child.Process());
    REQUIRE(kill(child.pid, SIGKILL) == 0);
    close(std::exchange(child.tell, -1));  // nobody is left to tell
    REQUIRE(Reaches(calls, 1));
    CHECK(ProcessExitCode(child.Process()) == 128 + SIGKILL);
}

TEST_CASE("process watch: a program whose file was removed while it runs is still that program") {
    const std::filesystem::path program = std::filesystem::canonical(test::TestRoot()) / "process-watch-sh";
    std::filesystem::copy_file(std::filesystem::canonical("/bin/sh"), program, std::filesystem::copy_options::overwrite_existing);
    int ends[2];
    REQUIRE(pipe2(ends, O_CLOEXEC) == 0);
    posix_spawn_file_actions_t files;
    posix_spawn_file_actions_init(&files);
    posix_spawn_file_actions_adddup2(&files, ends[0], STDIN_FILENO);  // waits for a command until that closes
    char        name[] = "sh";
    char* const argv[] = {name, nullptr};
    pid_t       pid    = -1;
    const int   error  = posix_spawn(&pid, program.c_str(), &files, nullptr, argv, environ);
    posix_spawn_file_actions_destroy(&files);
    close(ends[0]);
    std::filesystem::remove(program);
    if (!error) {
        CHECK(ProcessRuns(static_cast<uint32_t>(pid), PathText(program)));
        kill(pid, SIGKILL);
        while (waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {}
    }
    close(ends[1]);
    CHECK(error == 0);
}
#endif
