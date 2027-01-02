#include "ombra/paths.h"

#include "ombra/paths_platform.h"

#include <cstdio>
#include <cwchar>

namespace ombra {

const InstancePaths& Instance() {
    // Never destroyed: a detached worker can still read it while the process exits.
    static const InstancePaths& instance = *new InstancePaths(ResolveInstancePaths(paths_detail::HomeOverride()));
    return instance;
}

std::wstring SetupCompletedPath() {
    const std::wstring& dir = Instance().config_dir;
    return dir.empty() ? L"" : JoinPath(dir, L"setup_completed");
}

bool SetupCompleted() {
    const std::wstring path = SetupCompletedPath();
    return !path.empty() && paths_detail::Exists(path);
}

bool FirstRunDone() {
    const std::wstring& dir = Instance().config_dir;
    return !dir.empty() && paths_detail::Exists(JoinPath(dir, L"first_run_done"));
}

std::wstring AutotuneResultFilePath() {
    const std::wstring& base = Instance().data_dir;
    return base.empty() ? std::wstring() : JoinPath(base, L"autotune_result.json");
}

std::wstring ThumbsDir() {
    const std::wstring& base = Instance().data_dir;
    return base.empty() ? std::wstring() : JoinPath(base, L"thumbs");
}

std::wstring MonitorThumbPath(const std::string& device) {
    const std::wstring dir = ThumbsDir();
    if (dir.empty()) return {};
    std::wstring name(device.begin(), device.end());  // "primary" or "\\.\DISPLAYn": ASCII
    for (wchar_t& c : name) {
        if (c == L'\\' || c == L':' || c == L'.' || c == L'/') c = L'_';
    }
    return JoinPath(dir, L"mon_" + name + L".png");
}

std::wstring WindowThumbPath(uint64_t hwnd) {
    const std::wstring dir = ThumbsDir();
    if (dir.empty()) return {};
    wchar_t name[40];
    std::swprintf(name, sizeof(name) / sizeof(name[0]), L"win_%016llX.png", static_cast<unsigned long long>(hwnd));
    return JoinPath(dir, name);
}

}  // namespace ombra
