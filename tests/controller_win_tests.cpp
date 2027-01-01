// What the controller asks Windows: the window poll's cost, and a process's path.

#include <doctest/doctest.h>

#include "support/test_env.h"
#include "ombra/util.h"
#include "ombra/window_target.h"

#include <windows.h>

#include <filesystem>
#include <string>
#include <system_error>

namespace ombra::test {

namespace {

namespace fs = std::filesystem;

}  // namespace

TEST_CASE("arming: the window poll is cheap on this desktop (read-only)") {
    LARGE_INTEGER f, a, b;
    QueryPerformanceFrequency(&f);
    SnapshotTargetWindows();  // first call loads whatever it loads
    constexpr int kRuns = 20;
    QueryPerformanceCounter(&a);
    size_t windows = 0;
    for (int i = 0; i < kRuns; ++i) windows = SnapshotTargetWindows().size();
    QueryPerformanceCounter(&b);
    const double ms = 1000.0 * static_cast<double>(b.QuadPart - a.QuadPart) / static_cast<double>(f.QuadPart) / kRuns;
    MESSAGE("SnapshotTargetWindows: " << windows << " windows, " << ms << " ms per call");
    CHECK(ms < 20.0);
}

TEST_CASE("ProcessImagePath: a game under a path longer than MAX_PATH is still named") {
    wchar_t self[MAX_PATH]{};
    REQUIRE(GetModuleFileNameW(nullptr, self, MAX_PATH) > 0);
    const std::wstring top = TestRoot() + L"\\long";
    std::wstring       dir = top;
    for (int i = 0; i < 5; ++i) dir += L"\\" + std::wstring(60, L'd');
    const std::wstring exe = dir + L"\\Game.exe";
    REQUIRE(exe.size() > MAX_PATH);
    const std::wstring prefix = L"\\\\?\\";
    fs::create_directories(prefix + dir);
    fs::copy_file(fs::path(self).parent_path() / L"ombra-addon-stub.exe", prefix + exe,
                  fs::copy_options::overwrite_existing);

    std::wstring        cmd = L"\"" + exe + L"\" --play";
    STARTUPINFOW        si{sizeof(si)};
    PROCESS_INFORMATION pi{};
    REQUIRE(CreateProcessW((prefix + exe).c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr,
                           nullptr, &si, &pi));
    CHECK(ProcessImagePath(pi.dwProcessId) == exe);
    CHECK(ProcessImagePath(pi.hProcess) == exe);
    TerminateProcess(pi.hProcess, 0);
    WaitForSingleObject(pi.hProcess, 5000);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    std::error_code ec;
    fs::remove_all(prefix + top, ec);
    CHECK(ProcessImagePath(DWORD{0}).empty());
}

}  // namespace ombra::test
