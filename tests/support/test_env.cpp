#include "support/test_env.h"

#include "ombra/util.h"

#include <windows.h>
#include <psapi.h>

#include <fcntl.h>
#include <io.h>

#include <cstdio>

namespace ombra::test {

namespace {

std::wstring g_root;

}  // namespace

void InitTestEnvironment() {
    // Long form: TEMP may be an 8.3 path (CI runners: RUNNER~1), while Windows hands back long paths
    // (GetFinalPathNameByHandle), so tests comparing the two would fail on the name form alone.
    wchar_t short_temp[MAX_PATH], temp[MAX_PATH];
    GetTempPathW(MAX_PATH, short_temp);
    const DWORD n = GetLongPathNameW(short_temp, temp, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) wcscpy_s(temp, short_temp);
    SYSTEMTIME st{};
    GetLocalTime(&st);
    wchar_t name[64];
    swprintf_s(name, L"ombra-tests\\%04u%02u%02u-%02u%02u%02u-%lu", st.wYear, st.wMonth, st.wDay,
               st.wHour, st.wMinute, st.wSecond, GetCurrentProcessId());
    g_root = std::wstring(temp) + name;

    // Before anything calls Instance(): it reads OMBRA_HOME once per process.
    EnsureParentDir(g_root + L"\\x");
    SetEnvironmentVariableW(L"OMBRA_HOME", g_root.c_str());

    std::printf("ombra-tests output: %ls\n", g_root.c_str());
}

const std::wstring& TestRoot() { return g_root; }

std::wstring TestOutputPath(const std::wstring& relative) { return g_root + L"\\" + relative; }

void SetEnvVar(const char* name, const std::wstring& value) {
    SetEnvironmentVariableW(WideFromUtf8(name).c_str(), value.empty() ? nullptr : value.c_str());
}

size_t PrivateBytes() {
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc));
    return pmc.PrivateUsage;
}

StdoutSilencer::StdoutSilencer() {
    if (GetEnvironmentVariableW(L"OMBRA_TEST_VERBOSE", nullptr, 0) > 0) return;
    std::fflush(stdout);
    int nul = -1;
    if (_sopen_s(&nul, "NUL", _O_WRONLY, _SH_DENYNO, 0) != 0) return;
    saved_fd_ = _dup(_fileno(stdout));
    _dup2(nul, _fileno(stdout));
    _close(nul);
}

StdoutSilencer::~StdoutSilencer() {
    if (saved_fd_ < 0) return;
    std::fflush(stdout);
    _dup2(saved_fd_, _fileno(stdout));
    _close(saved_fd_);
}

}  // namespace ombra::test
