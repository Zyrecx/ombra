// Instance isolation (paths.h) on Windows, and what only its named pipe has. The server itself is in
// pipe_server_tests.cpp, for both systems. No GPU and no engine.
//
// The harness runs under its own OMBRA_HOME (test_env.cpp), so the pipe tests behave the same
// whether or not the real Ombra is running on this machine. Several of them exist to prove that.

#include <doctest/doctest.h>

#include "support/raw_pipe.h"
#include "support/test_env.h"

#include "ombra/json.h"
#include "ombra/paths.h"
#include "ombra/pipe.h"
#include "ombra-ui/pipe_client.h"

#include <windows.h>

#include <algorithm>
#include <cwctype>
#include <string>

namespace ombra::test {

namespace {

constexpr wchar_t kInstalledPipe[]  = LR"(\\.\pipe\OmbraEngine)";
constexpr wchar_t kInstalledMutex[] = L"Local\\OmbraEnginePipeInstance";

std::wstring Expand(const wchar_t* s) {
    wchar_t buf[MAX_PATH];
    const DWORD n = ExpandEnvironmentStringsW(s, buf, MAX_PATH);
    return (n > 0 && n <= MAX_PATH) ? std::wstring(buf) : std::wstring();
}

JsonValue Empty(const JsonValue&, const PipeCaller&) { return JsonValue::MakeObject(); }

}  // namespace

TEST_CASE("instance: without OMBRA_HOME, the installed names and folders") {
    const InstancePaths p = ResolveInstancePaths(L"");
    CHECK_FALSE(p.isolated);
    // ombra-ui and ombra.exe builds from before this change use these literal names; an installed
    // engine and UI must keep finding each other.
    CHECK(p.pipe_name == kInstalledPipe);
    CHECK(p.instance_mutex == kInstalledMutex);
    CHECK(p.config_dir == Expand(L"%APPDATA%\\Ombra"));
    CHECK(p.data_dir == Expand(L"%LOCALAPPDATA%\\Ombra"));
}

TEST_CASE("instance: OMBRA_HOME moves every folder and renames the pipe and mutex") {
    const std::wstring  home = TestOutputPath(L"instance-a");
    const InstancePaths p    = ResolveInstancePaths(home);
    CHECK(p.isolated);
    CHECK(p.config_dir == home);
    CHECK(p.data_dir == home);
    CHECK(p.pipe_name != kInstalledPipe);
    CHECK(p.pipe_name.rfind(kInstalledPipe, 0) == 0);
    CHECK(p.instance_mutex != kInstalledMutex);
    CHECK(p.instance_mutex.rfind(kInstalledMutex, 0) == 0);
}

TEST_CASE("instance: one folder is one instance however it's spelled; two folders are two") {
    const std::wstring home = TestOutputPath(L"instance-a");
    std::wstring       shouted(home);
    std::transform(shouted.begin(), shouted.end(), shouted.begin(),
                   [](wchar_t c) { return static_cast<wchar_t>(std::towupper(c)); });

    const InstancePaths a = ResolveInstancePaths(home);
    CHECK(ResolveInstancePaths(shouted + L"\\").pipe_name == a.pipe_name);
    CHECK(ResolveInstancePaths(home + L"\\sub\\..").pipe_name == a.pipe_name);

    const InstancePaths b = ResolveInstancePaths(TestOutputPath(L"instance-b"));
    CHECK(b.pipe_name != a.pipe_name);
    CHECK(b.instance_mutex != a.instance_mutex);
}

TEST_CASE("instance: the test harness itself runs isolated") {
    // If this fails, every other test in this binary is talking to the real Ombra instance.
    REQUIRE(Instance().isolated);
    CHECK(Instance().config_dir == TestRoot());
    CHECK(Instance().pipe_name != kInstalledPipe);
}

TEST_CASE("pipe: an installed engine holding its instance lock doesn't stop an isolated server") {
    // What a resident engine holds. If the real Ombra is running this opens its existing mutex,
    // which is the same situation; nothing is created on the real pipe name.
    HANDLE installed_lock = CreateMutexW(nullptr, FALSE, kInstalledMutex);
    REQUIRE(installed_lock != nullptr);

    PipeServer server(Empty);
    CHECK(server.Start());
    RawPipeClient client;
    CHECK(client.Connected());
    client.Close();
    server.Stop();

    CloseHandle(installed_lock);
}

TEST_CASE("pipe: a server refuses to start on a pipe name another process created first") {
    HANDLE squatter = CreateNamedPipeW(Instance().pipe_name.c_str(), PIPE_ACCESS_DUPLEX,
                                       PIPE_TYPE_BYTE | PIPE_WAIT, PIPE_UNLIMITED_INSTANCES,
                                       4096, 4096, 0, nullptr);
    REQUIRE(squatter != INVALID_HANDLE_VALUE);
    {
        PipeServer server(Empty);
        CHECK_FALSE(server.Start());
    }
    CloseHandle(squatter);

    // The instance lock was released on the failure, so a retry once the name is free works.
    PipeServer server(Empty);
    CHECK(server.Start());
}

TEST_CASE("pipe client: a handshake nobody answers leaves no connection behind") {
    const HANDLE silent = CreateNamedPipeW(Instance().pipe_name.c_str(), PIPE_ACCESS_DUPLEX,
                                           PIPE_TYPE_BYTE | PIPE_REJECT_REMOTE_CLIENTS, 1, 4096, 4096, 0, nullptr);
    REQUIRE(silent != INVALID_HANDLE_VALUE);
    JsonValue request = JsonValue::MakeObject();
    request.Set("type", JsonValue::MakeStr("get_status"));
    request.Set("id", JsonValue::MakeNum(1));
    ombra_ui::PipeClient client;
    CHECK_FALSE(client.Request(request, 100));
    CHECK_FALSE(client.Connected());
    CloseHandle(silent);
}

TEST_CASE("pipe: the internal gate's default passes only ombra-ui.exe beside this image") {
    wchar_t self[MAX_PATH * 2];
    const DWORD n = GetModuleFileNameW(nullptr, self, MAX_PATH * 2);
    REQUIRE(n > 0);
    std::wstring dir(self, n);
    dir.erase(dir.find_last_of(L'\\') + 1);
    CHECK(IsSiblingOverlay(dir + L"ombra-ui.exe"));
    CHECK(IsSiblingOverlay(dir + L"OMBRA-UI.EXE"));
    CHECK_FALSE(IsSiblingOverlay(dir + L"ombra-ui.exe.bak"));
    CHECK_FALSE(IsSiblingOverlay(dir + L"sub\\ombra-ui.exe"));
    CHECK_FALSE(IsSiblingOverlay(L"C:\\Elsewhere\\ombra-ui.exe"));
    CHECK_FALSE(IsSiblingOverlay(L""));
    CHECK_FALSE(IsSiblingOverlay(std::wstring(self, n)));  // a real file, but not the overlay
    // The same file under another spelling still passes: identity, not path text.
    wchar_t short_path[MAX_PATH * 2];
    const DWORD s = GetShortPathNameW((dir + L"ombra-ui.exe").c_str(), short_path, MAX_PATH * 2);
    if (s > 0 && s < MAX_PATH * 2) CHECK(IsSiblingOverlay(std::wstring(short_path, s)));
    CHECK(IsSiblingOverlay(L"\\\\?\\" + dir + L"ombra-ui.exe"));
}

}  // namespace ombra::test
