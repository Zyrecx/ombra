// The Games list's system half on Windows: where the launchers are, and the two that keep their installs
// in the registry.
#include "ombra/game_library_win.h"

#include "ombra/game_library.h"
#include "ombra/game_library_system.h"

#include <shlobj.h>

#include <algorithm>
#include <utility>

namespace ombra {

using namespace game_library_system;

namespace {

std::wstring ReadRegString(HKEY root, const wchar_t* subkey, const wchar_t* value) {
    wchar_t buf[MAX_PATH * 2]{};
    for (DWORD view : {RRF_SUBKEY_WOW6464KEY, RRF_SUBKEY_WOW6432KEY}) {
        DWORD bytes = sizeof(buf);  // a failed call may have rewritten it
        if (RegGetValueW(root, subkey, value, RRF_RT_REG_SZ | view, nullptr, buf, &bytes) == ERROR_SUCCESS) return buf;
    }
    return {};
}

// Every subkey of `key` in the 64-bit and the 32-bit registry view, each opened for reading.
template <typename Fn>
void ForEachSubkey(HKEY hive, const wchar_t* key, Fn&& fn) {
    for (REGSAM view : {KEY_WOW64_64KEY, KEY_WOW64_32KEY}) {
        HKEY parent = nullptr;
        if (RegOpenKeyExW(hive, key, 0, KEY_READ | view, &parent) != ERROR_SUCCESS) continue;
        wchar_t name[256];
        for (DWORD i = 0;; ++i) {
            DWORD len = 256;
            if (RegEnumKeyExW(parent, i, name, &len, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) break;
            HKEY sub = nullptr;
            if (RegOpenKeyExW(parent, name, 0, KEY_READ | view, &sub) != ERROR_SUCCESS) continue;
            fn(std::wstring(name, len), sub);
            RegCloseKey(sub);
        }
        RegCloseKey(parent);
    }
}

// A key that isn't redirected between the two registry views shows up in both walks.
void AddUnique(std::vector<GameEntry>& out, GameEntry g) {
    for (const auto& o : out)
        if (GameKey(o.path) == GameKey(g.path)) return;
    out.push_back(std::move(g));
}

std::wstring ReadKeyString(HKEY key, const wchar_t* value) {
    wchar_t buf[MAX_PATH * 2]{};
    DWORD   bytes = sizeof(buf) - sizeof(wchar_t);
    if (RegGetValueW(key, nullptr, value, RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ, nullptr, buf, &bytes) != ERROR_SUCCESS)
        return {};
    return buf;
}

}  // namespace

LauncherRoots DefaultLauncherRoots() {
    LauncherRoots r;
    PWSTR pd = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_ProgramData, 0, nullptr, &pd)) && pd) r.program_data = pd;
    CoTaskMemFree(pd);
    std::wstring steam = ReadRegString(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"SteamPath");
    if (steam.empty()) steam = ReadRegString(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Valve\\Steam", L"InstallPath");
    if (!steam.empty()) r.steam_roots.push_back(TidyPath(steam));
    r.scan_registry = true;
    return r;
}

std::vector<GameEntry> ScanGog(HKEY hive, const wchar_t* uninstall_key) {
    std::vector<GameEntry> out;
    ForEachSubkey(hive, uninstall_key, [&](const std::wstring& name, HKEY k) {
        // "<digits>_is1" only: "GOGPACK..." entries are GOG's own redistributables.
        if (name.size() < 5 || name.compare(name.size() - 4, 4, L"_is1") != 0) return;
        if (!std::all_of(name.begin(), name.end() - 4, [](wchar_t c) { return c >= L'0' && c <= L'9'; })) return;
        if (ReadKeyString(k, L"Publisher") != L"GOG.com") return;
        const std::wstring folder = TidyPath(ReadKeyString(k, L"InstallLocation"));
        if (!IsDir(folder)) return;
        GameEntry g;
        g.path   = folder;
        g.name   = ReadKeyString(k, L"DisplayName");
        if (g.name.empty()) g.name = LastComponent(folder);
        g.source = GameSource::Gog;
        // DisplayIcon is "C:\path\Game.exe" or "...exe",0; the exe's own icon resource.
        std::wstring icon = ReadKeyString(k, L"DisplayIcon");
        if (const size_t comma = icon.find_last_of(L','); comma != std::wstring::npos) icon.resize(comma);
        if (icon.size() >= 2 && icon.front() == L'"' && icon.back() == L'"') icon = icon.substr(1, icon.size() - 2);
        if (IsFile(icon)) g.icon = icon;
        AddUnique(out, std::move(g));
    });
    return out;
}

std::vector<GameEntry> ScanUbisoft(HKEY hive, const wchar_t* installs_key) {
    std::vector<GameEntry> out;
    ForEachSubkey(hive, installs_key, [&](const std::wstring&, HKEY k) {
        const std::wstring folder = TidyPath(ReadKeyString(k, L"InstallDir"));  // forward slashes
        if (!IsDir(folder)) return;
        GameEntry g;
        g.path   = folder;
        g.name   = LastComponent(folder);  // the launcher's record has no title
        g.source = GameSource::Ubisoft;
        AddUnique(out, std::move(g));
    });
    return out;
}

namespace game_library_system {

std::wstring ResolveFolder(const std::wstring& folder) { return folder; }

std::vector<GameEntry> ScanRegistry() {
    std::vector<GameEntry> all = ScanGog(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall");
    for (GameEntry& g : ScanUbisoft(HKEY_LOCAL_MACHINE, L"SOFTWARE\\ubisoft\\Launcher\\Installs")) all.push_back(std::move(g));
    return all;
}

}  // namespace game_library_system

}  // namespace ombra
