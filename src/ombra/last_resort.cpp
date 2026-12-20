#include "ombra/last_resort.h"
#include "ombra/brand.h"
#include "ombra/log.h"
#include "ombra/paths.h"
#include "ombra/util.h"

#include <windows.h>
#include <knownfolders.h>
#include <shlobj.h>

#include <algorithm>
#include <cwchar>
#include <fstream>
#include <mutex>
#include <utility>

namespace ombra {

FolderRefusal RefusalOf(const FolderCheck& check) {
    if (check.refusal == "full") return FolderRefusal::kFull;
    switch (check.error) {
        case ERROR_DISK_FULL:
        case ERROR_HANDLE_DISK_FULL: return FolderRefusal::kFull;
        // Blocked when the volume says it is writable: a filter driver (an anti-ransomware tool)
        // can return it for one folder. Defender's Controlled Folder Access gives
        // ERROR_FILE_NOT_FOUND instead.
        case ERROR_WRITE_PROTECT:
            return check.volume_read_only == 0 ? FolderRefusal::kBlocked : FolderRefusal::kReadOnly;
        // The drive or share isn't there. Not ERROR_FILE_NOT_FOUND: a blocked folder can give it.
        case ERROR_PATH_NOT_FOUND:
        case ERROR_INVALID_DRIVE:
        case ERROR_NOT_READY:
        case ERROR_BAD_NETPATH:
        case ERROR_BAD_NET_NAME:
        case ERROR_NO_SUCH_DEVICE:
        case ERROR_DEVICE_NOT_CONNECTED: return FolderRefusal::kMissing;
        default: return FolderRefusal::kBlocked;
    }
}

const char* RefusalName(FolderRefusal r) {
    switch (r) {
        case FolderRefusal::kFull:     return "full";
        case FolderRefusal::kMissing:  return "missing";
        case FolderRefusal::kReadOnly: return "read_only";
        default:                       return "blocked";
    }
}

FolderRefusal RefusalFromName(const std::string& s) {
    if (s == "full") return FolderRefusal::kFull;
    if (s == "missing") return FolderRefusal::kMissing;
    if (s == "read_only") return FolderRefusal::kReadOnly;
    return FolderRefusal::kBlocked;
}

namespace {
std::wstring Normalized(std::wstring dir) {
    std::replace(dir.begin(), dir.end(), L'/', L'\\');
    if (dir.rfind(L"\\\\?\\UNC\\", 0) == 0) dir.erase(2, 6);  // \\?\UNC\server -> \\server
    else if (dir.rfind(L"\\\\?\\", 0) == 0) dir.erase(0, 4);
    while (dir.size() > 3 && dir.back() == L'\\') dir.pop_back();
    return dir;
}

bool SameDir(const std::wstring& a, const std::wstring& b) { return _wcsicmp(a.c_str(), b.c_str()) == 0; }

// `dir` is strictly inside `parent` (both Normalized).
bool IsBelow(const std::wstring& dir, const std::wstring& parent) {
    if (parent.empty() || dir.size() <= parent.size()) return false;
    if (_wcsnicmp(dir.c_str(), parent.c_str(), parent.size()) != 0) return false;
    return parent.back() == L'\\' || dir[parent.size()] == L'\\';
}

std::wstring KnownFolder(REFKNOWNFOLDERID id) {
    PWSTR       raw = nullptr;
    std::wstring dir;
    if (SUCCEEDED(SHGetKnownFolderPath(id, KF_FLAG_DONT_VERIFY, nullptr, &raw)) && raw) dir = raw;
    CoTaskMemFree(raw);
    return dir;
}

// The DWORD `name` under HKLM `key`: 1 read, 0 the key is there without it, -2 no such key, -1 the
// key can't be read.
int ReadMachineDword(const wchar_t* key, const wchar_t* name, DWORD* value) {
    HKEY       handle = nullptr;
    const LONG opened = RegOpenKeyExW(HKEY_LOCAL_MACHINE, key, 0, KEY_QUERY_VALUE, &handle);
    if (opened == ERROR_FILE_NOT_FOUND) return -2;
    if (opened != ERROR_SUCCESS) return -1;
    DWORD      size = sizeof(*value);
    const LONG got  = RegGetValueW(handle, nullptr, name, RRF_RT_REG_DWORD, nullptr, value, &size);
    RegCloseKey(handle);
    return got == ERROR_SUCCESS ? 1 : 0;
}
}  // namespace

const char* FailedDirPlace(const std::wstring& failed_dir, const std::wstring& videos) {
    if (failed_dir.empty()) return "";
    const std::wstring dir = Normalized(failed_dir), known = Normalized(videos);
    if (known.empty()) return "elsewhere";
    if (SameDir(dir, known)) return "videos";
    if (IsBelow(dir, known)) return "in_videos";
    if (IsBelow(known, dir)) return "above_videos";
    return "elsewhere";
}

const char* VideosPlace(const std::wstring& videos, const std::wstring& profile,
                        const std::vector<std::wstring>& onedrive_roots) {
    if (videos.empty()) return "unknown";
    const std::wstring dir = Normalized(videos);
    for (const std::wstring& root : onedrive_roots)
        if (!root.empty() && IsBelow(dir, Normalized(root))) return "onedrive";
    if (IsBelow(dir, Normalized(profile))) return "profile";
    return "elsewhere";
}

std::string ControlledFolderAccessMode() {
    static constexpr const wchar_t* kName = L"EnableControlledFolderAccess";
    DWORD mode = 0;
    // A policy, when one is set, overrides what Windows Security shows.
    int got = ReadMachineDword(
        L"SOFTWARE\\Policies\\Microsoft\\Windows Defender\\Windows Defender Exploit Guard\\Controlled Folder Access",
        kName, &mode);
    if (got != 1)
        got = ReadMachineDword(
            L"SOFTWARE\\Microsoft\\Windows Defender\\Windows Defender Exploit Guard\\Controlled Folder Access", kName,
            &mode);
    if (got == -2) return "absent";  // Defender's key isn't there: another antivirus, or none
    if (got < 0) return "unknown";
    if (got == 0) return "off";  // the key without the value: never switched on
    switch (mode) {
        case 0: return "off";
        case 1: return "block";
        case 2: return "audit";
        case 3: return "disk_block";
        case 4: return "disk_audit";
        default: return "value_" + std::to_string(mode);
    }
}

std::vector<std::pair<std::string, std::string>> FolderRefusalContext(const FolderCheck& check) {
    if (check.refusal != "no_folder" && check.refusal != "not_writable") return {};
    const std::wstring videos = KnownFolder(FOLDERID_Videos);
    std::vector<std::wstring> onedrive_roots;
    for (const wchar_t* name : {L"OneDrive", L"OneDriveConsumer", L"OneDriveCommercial"}) {
        wchar_t buf[MAX_PATH];
        const DWORD n = GetEnvironmentVariableW(name, buf, MAX_PATH);
        if (n > 0 && n < MAX_PATH) onedrive_roots.emplace_back(buf, n);
    }
    const DWORD attributes = videos.empty() ? INVALID_FILE_ATTRIBUTES : GetFileAttributesW(videos.c_str());
    const bool  videos_there = attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY);
    return {{"failed_dir", FailedDirPlace(check.failed_dir, videos)},
            {"videos_exists", videos_there ? "1" : "0"},
            {"videos_place", VideosPlace(videos, KnownFolder(FOLDERID_Profile), onedrive_roots)},
            {"controlled_folder_access", ControlledFolderAccessMode()},
            {"volume_read_only", check.volume_read_only < 0 ? "unknown" : check.volume_read_only ? "1" : "0"}};
}

std::vector<std::wstring> LastResortClipsDirs(uint64_t bytes) {
    if (Instance().isolated) return {Instance().data_dir + L"\\last-resort-clips"};
    std::vector<std::pair<uint64_t, std::wstring>> drives;
    const DWORD mask = GetLogicalDrives();
    for (wchar_t c = L'A'; c <= L'Z'; ++c) {
        if (!(mask & (1u << (c - L'A')))) continue;
        const std::wstring root = std::wstring(1, c) + L":\\";
        if (GetDriveTypeW(root.c_str()) != DRIVE_FIXED) continue;
        ULARGE_INTEGER avail{};
        if (!GetDiskFreeSpaceExW(root.c_str(), &avail, nullptr, nullptr) || avail.QuadPart < bytes) continue;
        drives.emplace_back(avail.QuadPart, root + L"" OMBRA_PRODUCT_NAME);
    }
    std::stable_sort(drives.begin(), drives.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    std::vector<std::wstring> dirs;
    for (auto& [room, dir] : drives) dirs.push_back(std::move(dir));
    return dirs;
}

namespace {
std::wstring ListPath() {
    const std::wstring& base = Instance().data_dir;
    return base.empty() ? std::wstring() : base + L"\\last_resort_folders.txt";
}
}  // namespace

void RememberLastResortDir(const std::wstring& dir) {
    static std::mutex mutex;  // each monitor's save runs on its own thread
    std::lock_guard<std::mutex> lock(mutex);
    const std::wstring path = ListPath();
    if (path.empty()) return;
    for (const std::wstring& known : UsedLastResortDirs())
        if (_wcsicmp(known.c_str(), dir.c_str()) == 0) return;
    std::ofstream out(path.c_str(), std::ios::binary | std::ios::app);
    out << NarrowUtf8(dir) << '\n';
    out.close();
    if (!out) Log::Warn("couldn't note \"%ls\" as a clip folder: the Clips screen won't list it", dir.c_str());
}

std::vector<std::wstring> UsedLastResortDirs() {
    std::vector<std::wstring> dirs;
    const std::wstring path = ListPath();
    if (path.empty()) return dirs;
    std::ifstream in(path.c_str(), std::ios::binary);
    for (std::string line; std::getline(in, line);)
        if (!line.empty()) dirs.push_back(WideFromUtf8(line));
    return dirs;
}

}  // namespace ombra
