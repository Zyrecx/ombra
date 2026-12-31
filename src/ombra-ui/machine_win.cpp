#include "ombra-ui/machine.h"

#include "ombra/games.h"

#include <windows.h>

namespace ombra_ui {

namespace {

std::wstring FromEnvironment(const wchar_t* name) {
    wchar_t text[MAX_PATH] = {};
    return GetEnvironmentVariableW(name, text, MAX_PATH) < MAX_PATH ? text : L"";
}

}  // namespace

std::optional<MainDisplay> FindMainDisplay() {
    DEVMODEW mode{};
    mode.dmSize = sizeof(mode);
    if (!EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &mode)) return {};
    return MainDisplay{static_cast<int>(mode.dmPelsWidth), static_cast<int>(mode.dmPelsHeight),
                       static_cast<int>(mode.dmDisplayFrequency)};
}

double MemoryGb() {
    MEMORYSTATUSEX mem{};
    mem.dwLength = sizeof(mem);
    return GlobalMemoryStatusEx(&mem) ? static_cast<double>(mem.ullTotalPhys) / (1024.0 * 1024.0 * 1024.0) : 0;
}

double ProcessAgeMs() {
    FILETIME created{}, exited{}, kernel{}, user{}, now{};
    if (!GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user)) return 0;
    GetSystemTimePreciseAsFileTime(&now);
    const auto ticks = [](const FILETIME& t) {
        return static_cast<long long>((static_cast<unsigned long long>(t.dwHighDateTime) << 32) | t.dwLowDateTime);
    };
    return static_cast<double>(ticks(now) - ticks(created)) / 1e4;
}

std::wstring HomeFolder() { return FromEnvironment(L"USERPROFILE"); }

// Program Files, JAVA_HOME, the per-user Python install, WindowsApps.
bool IsSharedRuntimeLocation(const std::wstring& path) {
    const std::wstring key = ombra::GameKey(path);
    auto under = [&](const wchar_t* env, const wchar_t* suffix) {
        const std::wstring folder = FromEnvironment(env);
        if (folder.empty()) return false;
        const std::wstring root = ombra::GameKey(folder + suffix);
        return !root.empty() && key.size() > root.size() && key.compare(0, root.size(), root) == 0 &&
               key[root.size()] == L'\\';
    };
    return under(L"ProgramFiles", L"") || under(L"ProgramFiles(x86)", L"") || under(L"ProgramW6432", L"") ||
           under(L"JAVA_HOME", L"") || under(L"LOCALAPPDATA", L"\\Programs\\Python") ||
           key.find(L"\\windowsapps\\") != std::wstring::npos;
}

}  // namespace ombra_ui
