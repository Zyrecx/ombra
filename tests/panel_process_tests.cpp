#include "ombra/panel_process.h"
#include "support/test_env.h"

#include <doctest/doctest.h>

#include <windows.h>

#include <atomic>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

using namespace ombra;
using namespace ombra::test;

namespace {

PanelFeed Feed(const std::string& id, uint32_t pid = 1) {
    PanelFeed feed{pid, {}};
    PanelFeed::Item& item = feed.panels.emplace_back();
    item.addon = "an-addon";
    item.id    = id;
    item.panel = JsonValue::MakeObject();
    return feed;
}

// The stub in ombra-ui's place; each process it starts is kept to be looked at.
struct Rig {
    std::wstring        how;
    std::mutex          mutex;
    std::vector<HANDLE> started;
    std::atomic<int>    launches{0};
    PanelProcess        panels;

    static PanelProcess::Times Quick() {
        PanelProcess::Times t;
        t.between_lines_ms = 50;
        t.unread_ms        = 200;
        t.linger_ms        = 100;
        t.ending_ms        = 200;
        t.relaunch_ms      = 100;
        return t;
    }
    explicit Rig(std::wstring h, PanelProcess::Times times = Quick())
        : how(std::move(h)),
          panels([this](HANDLE feed) { return Launch(feed); },
                 [](PanelFeed& feed) { for (auto& item : feed.panels) item.spot = "top_left"; }, times) {}
    ~Rig() {
        panels.Stop();
        for (const HANDLE process : started) {
            TerminateProcess(process, 0);
            CloseHandle(process);
        }
    }
    HANDLE Launch(HANDLE feed) {
        ++launches;
        if (how == L"none") return nullptr;
        wchar_t self[MAX_PATH]{};
        GetModuleFileNameW(nullptr, self, MAX_PATH);
        const std::wstring exe = (std::filesystem::path(self).parent_path() / L"ombra-addon-stub.exe").wstring();
        std::wstring cmd = L"\"" + exe + L"\" --panels " + std::to_wstring(reinterpret_cast<uintptr_t>(feed)) + L" " + how;
        STARTUPINFOW        si{sizeof(si)};
        PROCESS_INFORMATION pi{};
        if (!CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi))
            return nullptr;
        CloseHandle(pi.hThread);
        HANDLE kept = nullptr;
        DuplicateHandle(GetCurrentProcess(), pi.hProcess, GetCurrentProcess(), &kept, 0, FALSE, DUPLICATE_SAME_ACCESS);
        std::lock_guard<std::mutex> lock(mutex);
        started.push_back(kept);
        return pi.hProcess;
    }
    // The n-th process's exit code once it ended (10 s at most), or STILL_ACTIVE.
    DWORD ExitOf(size_t n) {
        HANDLE process = nullptr;
        for (int i = 0; i < 1000 && !process; ++i) {
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (started.size() > n) process = started[n];
            }
            if (!process) Sleep(10);
        }
        REQUIRE(process);
        WaitForSingleObject(process, 10000);
        DWORD code = 0;
        GetExitCodeProcess(process, &code);
        return code;
    }
};

std::wstring FreshOutput(const wchar_t* name) {
    const std::wstring path = TestOutputPath(name);
    std::filesystem::remove(path);
    return path;
}

std::vector<PanelFeed> Told(const std::wstring& path) {
    std::vector<PanelFeed> out;
    std::ifstream          in(std::filesystem::path(path), std::ios::binary);
    for (std::string line; std::getline(in, line);)
        if (auto feed = ReadPanelFeed(line)) out.push_back(std::move(*feed));
    return out;
}

bool LastIs(const std::wstring& path, const std::string& id) {
    for (int i = 0; i < 1000; ++i, Sleep(10)) {
        const auto told = Told(path);
        if (!told.empty() && told.back().panels.size() == 1 && told.back().panels[0].id == id) return true;
    }
    return false;
}

}  // namespace

TEST_CASE("panel process: runs only while there are panels, and hears the last of many changes") {
    const std::wstring out = FreshOutput(L"panels-told.txt");
    Rig                rig(out);
    rig.panels.Show(std::nullopt);
    Sleep(50);
    CHECK(rig.launches == 0);
    for (int i = 0; i < 200; ++i) rig.panels.Show(Feed("p" + std::to_string(i)));
    REQUIRE(LastIs(out, "p199"));
    const auto told = Told(out);
    CHECK(told.size() < 20);
    CHECK(told.back().panels[0].spot == "top_left");
    rig.panels.Show(std::nullopt);
    CHECK(rig.ExitOf(0) == 0);  // by itself
    Sleep(150);
    CHECK(rig.launches == 1);
    // Back up at once: it didn't fail.
    rig.panels.Show(Feed("again"));
    REQUIRE(LastIs(out, "again"));
    CHECK(rig.launches == 2);
    rig.panels.Stop();
    CHECK(rig.ExitOf(1) == 0);
    rig.panels.Show(Feed("late"));
    Sleep(50);
    CHECK(rig.launches == 2);
}

TEST_CASE("panel process: the next panel finds it still there, and a settings change is sent") {
    PanelProcess::Times times = Rig::Quick();
    times.linger_ms           = 60000;
    const std::wstring out = FreshOutput(L"panels-linger.txt");
    Rig                rig(out, times);
    rig.panels.Refresh();  // nothing is up: nothing to send
    rig.panels.Show(Feed("p"));
    REQUIRE(LastIs(out, "p"));
    rig.panels.Show(std::nullopt);
    bool empty = false;
    for (int i = 0; i < 1000 && !empty; ++i, Sleep(10)) empty = Told(out).back().panels.empty();
    CHECK(empty);
    rig.panels.Show(Feed("q"));
    REQUIRE(LastIs(out, "q"));
    const size_t lines = Told(out).size();
    rig.panels.Refresh();
    for (int i = 0; i < 1000 && Told(out).size() == lines; ++i) Sleep(10);
    CHECK(Told(out).size() == lines + 1);
    CHECK(Told(out).back().panels[0].id == "q");
    CHECK(rig.launches == 1);
}

TEST_CASE("panel process: failures long past don't count against one that lasted") {
    PanelProcess::Times times = Rig::Quick();
    times.relaunch_ms         = 400;
    times.lasted_ms           = 300;
    const std::wstring out = FreshOutput(L"panels-lasted.txt");
    Rig                rig(out, times);
    const auto         kill = [&](size_t n) {
        // The launch counts before its process is there to end.
        for (int i = 0; i < 1000; ++i, Sleep(10)) {
            std::lock_guard<std::mutex> lock(rig.mutex);
            if (rig.started.size() > n) break;
        }
        std::lock_guard<std::mutex> lock(rig.mutex);
        REQUIRE(rig.started.size() > n);
        TerminateProcess(rig.started[n], 9);
    };
    rig.panels.Show(Feed("p"));
    kill(0);
    kill(1);  // the next one waits 800 ms
    for (int i = 0; i < 1000 && rig.launches < 3; ++i) Sleep(10);
    Sleep(400);
    rig.panels.Show(std::nullopt);
    CHECK(rig.ExitOf(2) == 0);
    rig.panels.Show(Feed("q"));
    kill(3);
    const ULONGLONG from = GetTickCount64();
    for (int i = 0; i < 1000 && rig.launches < 5; ++i) Sleep(10);
    CHECK(GetTickCount64() - from < 1200);  // not 1600
}

TEST_CASE("panel process: one that dies is started again, each time later") {
    Rig             rig(L"once");
    const ULONGLONG from = GetTickCount64();
    rig.panels.Show(Feed("p"));
    CHECK(rig.ExitOf(0) == 7);
    CHECK(rig.ExitOf(1) == 7);
    CHECK(rig.ExitOf(2) == 7);
    CHECK(GetTickCount64() - from >= 100 + 200);
    rig.panels.Show(std::nullopt);
    Sleep(50);
    const int after = rig.launches;
    Sleep(1000);
    CHECK(rig.launches == after);
}

TEST_CASE("panel process: one that can't start is tried again, not in a loop") {
    Rig rig(L"none");
    rig.panels.Show(Feed("p"));
    Sleep(250);
    CHECK(rig.launches >= 2);
    CHECK(rig.launches <= 3);
}

TEST_CASE("panel process: one that never reads is ended") {
    PanelFeed big = Feed("p");
    big.panels[0].panel.Set("text", JsonValue::MakeStr(std::string(300 * 1024, 'x')));  // more than the pipe holds
    SUBCASE("by its unread line") {
        Rig rig(L"deaf");
        rig.panels.Show(big);
        CHECK(rig.ExitOf(0) == 1);
    }
    SUBCASE("by Stop, mid-line") {
        PanelProcess::Times times = Rig::Quick();
        times.unread_ms           = 60000;
        Rig rig(L"deaf", times);
        rig.panels.Show(big);
        for (int i = 0; i < 500 && rig.launches == 0; ++i) Sleep(10);
        Sleep(50);
        const ULONGLONG from = GetTickCount64();
        rig.panels.Stop();
        CHECK(GetTickCount64() - from < 5000);
        CHECK(rig.ExitOf(0) == 1);
    }
    SUBCASE("when the panels go") {
        Rig rig(L"deaf");
        rig.panels.Show(Feed("p"));
        for (int i = 0; i < 500 && rig.launches == 0; ++i) Sleep(10);
        rig.panels.Show(std::nullopt);
        CHECK(rig.ExitOf(0) == 1);
    }
}
