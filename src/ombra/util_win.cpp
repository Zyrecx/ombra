#include "ombra/util.h"

#include "ombra/log.h"

#include <bcrypt.h>

#include <iterator>
#include <vector>

namespace ombra {

std::string NarrowUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0,
                                      nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), n, nullptr,
                        nullptr);
    return out;
}

std::wstring WideFromUtf8(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

// CharLowerBuffW and CompareStringOrdinal map by the system's own case table.
std::wstring LowerCase(std::wstring s) {
    if (!s.empty()) CharLowerBuffW(s.data(), static_cast<DWORD>(s.size()));
    return s;
}

bool SameIgnoringCase(const std::wstring& a, const std::wstring& b) {
    return CompareStringOrdinal(a.c_str(), static_cast<int>(a.size()), b.c_str(), static_cast<int>(b.size()), TRUE) == CSTR_EQUAL;
}

int64_t QpcNow() {
    LARGE_INTEGER li;
    QueryPerformanceCounter(&li);
    return li.QuadPart;
}

int64_t QpcFrequency() {
    LARGE_INTEGER li;
    QueryPerformanceFrequency(&li);
    return li.QuadPart;
}

std::wstring EnvVar(const char* name) {
    const std::wstring wide = WideFromUtf8(name);
    std::wstring       value(GetEnvironmentVariableW(wide.c_str(), nullptr, 0), L'\0');
    if (value.empty()) return value;
    const DWORD n = GetEnvironmentVariableW(wide.c_str(), value.data(), static_cast<DWORD>(value.size()));
    value.resize(n < value.size() ? n : 0);  // more: another thread set a longer one meanwhile
    return value;
}

bool RandomBytes(void* to, size_t size) {
    return BCRYPT_SUCCESS(BCryptGenRandom(nullptr, static_cast<PUCHAR>(to), static_cast<ULONG>(size), BCRYPT_USE_SYSTEM_PREFERRED_RNG));
}

unsigned long OwnProcessId() { return GetCurrentProcessId(); }

std::tm LocalTimeOf(std::chrono::system_clock::time_point at) {
    // Not localtime_s: a TZ variable changes that one's answer.
    using Ticks = std::chrono::duration<int64_t, std::ratio<1, 10'000'000>>;
    ULARGE_INTEGER t{};
    t.QuadPart = static_cast<uint64_t>(std::chrono::duration_cast<Ticks>(at.time_since_epoch()).count() +
                                       116'444'736'000'000'000);  // from 1601 to 1970
    const FILETIME utc{t.LowPart, t.HighPart};
    SYSTEMTIME     st_utc{}, st{};
    FileTimeToSystemTime(&utc, &st_utc);
    SystemTimeToTzSpecificLocalTime(nullptr, &st_utc, &st);
    std::tm local{};
    local.tm_year = st.wYear - 1900;
    local.tm_mon  = st.wMonth - 1;
    local.tm_mday = st.wDay;
    local.tm_hour = st.wHour;
    local.tm_min  = st.wMinute;
    local.tm_sec  = st.wSecond;
    return local;
}

std::wstring ProcessImagePath(HANDLE process) {
    wchar_t path[MAX_PATH];
    DWORD   n = MAX_PATH;
    if (QueryFullProcessImageNameW(process, 0, path, &n)) return std::wstring(path, n);
    if (GetLastError() != ERROR_INSUFFICIENT_BUFFER) return {};
    std::wstring longer(32768, L'\0');  // the longest path Windows takes
    n = static_cast<DWORD>(longer.size());
    longer.resize(QueryFullProcessImageNameW(process, 0, longer.data(), &n) ? n : 0);
    return longer;
}

std::wstring ProcessImagePath(DWORD pid) {
    const HANDLE process = pid ? OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid) : nullptr;
    if (!process) return {};
    std::wstring path = ProcessImagePath(process);
    CloseHandle(process);
    return path;
}

int DisplayRefreshHz(const std::string& device) {
    std::wstring name;
    if (device.empty() || device == "primary") {
        MONITORINFOEXW mi{};
        mi.cbSize = sizeof(mi);
        const HMONITOR primary = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
        if (!GetMonitorInfoW(primary, &mi)) return 0;
        name = mi.szDevice;
    } else {
        name = WideFromUtf8(device);
    }
    // The active path's target refresh is a rational (143980/1000 on a 143.98 Hz panel), where
    // DEVMODE's dmDisplayFrequency truncates it to 143.
    UINT32 path_count = 0, mode_count = 0;
    if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &path_count, &mode_count) == ERROR_SUCCESS) {
        std::vector<DISPLAYCONFIG_PATH_INFO> paths(path_count);
        std::vector<DISPLAYCONFIG_MODE_INFO> modes(mode_count);
        if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &path_count, paths.data(), &mode_count, modes.data(),
                               nullptr) == ERROR_SUCCESS) {
            for (UINT32 i = 0; i < path_count; ++i) {
                DISPLAYCONFIG_SOURCE_DEVICE_NAME source{};
                source.header.type      = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
                source.header.size      = sizeof(source);
                source.header.adapterId = paths[i].sourceInfo.adapterId;
                source.header.id        = paths[i].sourceInfo.id;
                if (DisplayConfigGetDeviceInfo(&source.header) != ERROR_SUCCESS) continue;
                if (_wcsicmp(source.viewGdiDeviceName, name.c_str()) != 0) continue;
                const DISPLAYCONFIG_RATIONAL r = paths[i].targetInfo.refreshRate;
                if (r.Numerator > 0 && r.Denominator > 0)
                    return static_cast<int>((static_cast<uint64_t>(r.Numerator) + r.Denominator / 2) / r.Denominator);
            }
        }
    }
    DEVMODEW dm{};
    dm.dmSize = sizeof(dm);
    if (!EnumDisplaySettingsW(name.c_str(), ENUM_CURRENT_SETTINGS, &dm)) return 0;
    // 0 and 1 both mean "hardware default" per the DEVMODE docs, not a real rate.
    return dm.dmDisplayFrequency > 1 ? static_cast<int>(dm.dmDisplayFrequency) : 0;
}

size_t FirstCreatableDirOffset(const std::wstring& dir) {
    const size_t colon = dir.find(L':');
    if (colon != std::wstring::npos) return colon + 1;
    const bool long_unc = dir.rfind(L"\\\\?\\UNC\\", 0) == 0;
    if (!long_unc && dir.rfind(L"\\\\", 0) != 0 && dir.rfind(L"//", 0) != 0) return 0;
    // \\server\share is the root: neither part can be created, and both must be there already.
    const size_t server_end = dir.find_first_of(L"\\/", long_unc ? 8 : 2);
    if (server_end == std::wstring::npos) return std::wstring::npos;
    return dir.find_first_of(L"\\/", server_end + 1);
}

bool EnsureParentDir(const std::wstring& path, DWORD* error, std::wstring* failed_dir) {
    if (error) *error = 0;
    if (failed_dir) failed_dir->clear();
    const size_t slash = path.find_last_of(L"\\/");
    if (slash == std::wstring::npos) return true;
    const std::wstring dir = path.substr(0, slash);
    if (dir.empty()) return true;

    size_t pos = FirstCreatableDirOffset(dir);
    if (pos == std::wstring::npos) return true;  // a share's root: FolderTakesFile tests it by writing
    while (true) {
        pos = dir.find_first_of(L"\\/", pos + 1);
        const std::wstring prefix = (pos == std::wstring::npos) ? dir : dir.substr(0, pos);
        if (!prefix.empty() && !CreateDirectoryW(prefix.c_str(), nullptr)) {
            const DWORD why = GetLastError();
            // A folder that is already there will do, whatever refused the attempt to create it.
            const DWORD attributes = why == ERROR_ALREADY_EXISTS ? FILE_ATTRIBUTE_DIRECTORY : GetFileAttributesW(prefix.c_str());
            if (attributes == INVALID_FILE_ATTRIBUTES || !(attributes & FILE_ATTRIBUTE_DIRECTORY)) {
                Log::Warn("could not create output directory \"%ls\" for \"%ls\" (error %lu)", prefix.c_str(),
                          path.c_str(), why);
                if (error) *error = why;
                if (failed_dir) *failed_dir = prefix;
                return false;
            }
        }
        if (pos == std::wstring::npos) break;
    }
    return true;
}

namespace {
// 1 when the volume holding `dir` says it is read-only, 0 when it says not, -1 unreadable.
// GetVolumePathNameW parses the path, so a folder that doesn't exist yet still names its volume.
int8_t VolumeReadOnly(const std::wstring& dir) {
    if (dir.empty()) return -1;
    wchar_t root[MAX_PATH + 1];
    if (!GetVolumePathNameW(dir.c_str(), root, static_cast<DWORD>(std::size(root)))) return -1;
    DWORD flags = 0;
    if (!GetVolumeInformationW(root, nullptr, 0, nullptr, nullptr, &flags, nullptr, 0)) return -1;
    return (flags & FILE_READ_ONLY_VOLUME) ? 1 : 0;
}
}  // namespace

FolderCheck CheckFolder(const std::wstring& path, uint64_t bytes) {
    FolderCheck check;
    auto        refuse = [&](const char* why) {
        // Only for the error it explains: a missing share could stall the volume query for seconds.
        if (check.error == ERROR_WRITE_PROTECT)
            check.volume_read_only = VolumeReadOnly(check.failed_dir.empty() ? path : check.failed_dir);
        check.refusal = why;
        return check;
    };
    if (!EnsureParentDir(path, &check.error, &check.failed_dir)) return refuse("no_folder");
    const std::wstring folder = path.substr(0, path.find_last_of(L"\\/") + 1);
    ULARGE_INTEGER free_now{};
    if (!GetDiskFreeSpaceExW(folder.empty() ? L"." : folder.c_str(), &free_now, nullptr, nullptr)) {
        check.error = GetLastError();
        return refuse("no_volume");
    }
    check.free_bytes = free_now.QuadPart;
    if (free_now.QuadPart < bytes) return refuse("full");
    HANDLE probe = CreateFileW((path + L".probe").c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                               FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
    if (probe == INVALID_HANDLE_VALUE) {
        check.error      = GetLastError();
        if (const size_t slash = path.find_last_of(L"\\/"); slash != std::wstring::npos)
            check.failed_dir = path.substr(0, slash + (slash > 0 && path[slash - 1] == L':' ? 1 : 0));
        return refuse("not_writable");
    }
    CloseHandle(probe);
    return check;
}

bool WindowsAppsUseLightTheme() {
    DWORD light = 1, size = sizeof(light);
    RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                 L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &light, &size);
    return light != 0;
}

}  // namespace ombra
