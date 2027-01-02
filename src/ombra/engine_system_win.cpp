#include "ombra/engine_system.h"

#include "ombra/util.h"

#include <windows.h>
#include <objbase.h>
#include <shellapi.h>
#include <tlhelp32.h>

#include <winrt/base.h>

namespace ombra {

// GetVersionEx lies (app-manifest-gated compatibility shims) on anything past Win8; the registry
// value is what Settings > About shows and isn't subject to that.
std::wstring OsBuildString() {
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", 0,
                       KEY_READ, &key) != ERROR_SUCCESS) {
        return L"unknown";
    }
    wchar_t build[32]{};
    DWORD   build_size = sizeof(build);
    const bool known =
        RegGetValueW(key, nullptr, L"CurrentBuildNumber", RRF_RT_REG_SZ, nullptr, build, &build_size) == ERROR_SUCCESS;
    DWORD ubr = 0, ubr_size = sizeof(ubr);
    RegGetValueW(key, nullptr, L"UBR", RRF_RT_REG_DWORD, nullptr, &ubr, &ubr_size);
    RegCloseKey(key);
    if (!known) return L"unknown";
    return std::wstring(build) + L"." + std::to_wstring(ubr);
}

std::wstring TakeEnvVar(const wchar_t* name) {
    std::wstring value;
    for (DWORD need = GetEnvironmentVariableW(name, nullptr, 0); need > value.size();) {
        value.resize(need);
        need = GetEnvironmentVariableW(name, value.data(), static_cast<DWORD>(value.size()));
        if (need < value.size()) {
            value.resize(need);
            break;
        }
    }
    SetEnvironmentVariableW(name, nullptr);
    return value;
}

bool WaitForEngineProcess(unsigned long pid) {
    HANDLE engine = pid ? OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid) : nullptr;
    if (!engine) return false;
    const std::wstring mine = ProcessImagePath(GetCurrentProcessId());
    const bool         same = !mine.empty() && SameIgnoringCase(mine, ProcessImagePath(engine));
    if (same) WaitForSingleObject(engine, INFINITE);
    CloseHandle(engine);
    return same;
}

std::optional<std::vector<RunningProcess>> SnapshotProcesses() {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return std::nullopt;
    std::vector<RunningProcess> out;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe))
        out.push_back({pe.th32ProcessID, pe.th32ParentProcessID, pe.szExeFile});
    CloseHandle(snap);
    if (out.empty()) return std::nullopt;
    return out;
}

UserActivity ReadUserActivity() {
    UserActivity  now;
    LASTINPUTINFO input{sizeof(input)};
    if (GetLastInputInfo(&input)) now.idle_ms = GetTickCount() - input.dwTime;
    QUERY_USER_NOTIFICATION_STATE state{};
    if (SUCCEEDED(SHQueryUserNotificationState(&state)))
        now.busy_fullscreen = state == QUNS_BUSY || state == QUNS_RUNNING_D3D_FULL_SCREEN || state == QUNS_PRESENTATION_MODE;
    return now;
}

void StartSystemApis() { winrt::init_apartment(winrt::apartment_type::multi_threaded); }

SystemApiScope::SystemApiScope() : entered_(SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) {}
SystemApiScope::~SystemApiScope() {
    if (entered_) CoUninitialize();
}

}  // namespace ombra
