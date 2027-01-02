#include "ombra/update.h"
#include "ombra/update_platform.h"

#include "ombra/crash_upload.h"
#include "ombra/util.h"

#include <windows.h>
#include <wtsapi32.h>

#include <ctime>
#include <optional>

namespace ombra {

namespace {

std::wstring ExeDir() {
    wchar_t     exe[MAX_PATH]{};
    const DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return {};
    std::wstring dir(exe, n);
    const size_t slash = dir.find_last_of(L'\\');
    return slash == std::wstring::npos ? std::wstring() : dir.substr(0, slash);
}

bool DirWritable(const std::wstring& dir) {
    const std::wstring probe = dir + L"\\.ombra-write-test";
    HANDLE f = CreateFileW(probe.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    CloseHandle(f);
    return true;
}

int64_t UnixFromFileTime(uint64_t ticks) { return static_cast<int64_t>(ticks / 10'000'000) - 11'644'473'600; }

// When this Windows session was signed in to; 0 when unknown. Not the uptime: Fast Startup keeps that
// running across a shutdown, which does end the session (and a setup still working in it).
int64_t SignedInUnix() {
    WTSINFOW* info  = nullptr;
    DWORD     bytes = 0;
    if (!WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, WTS_CURRENT_SESSION, WTSSessionInfo,
                                     reinterpret_cast<LPWSTR*>(&info), &bytes))
        return 0;
    const int64_t ticks = bytes >= sizeof(WTSINFOW) ? info->LogonTime.QuadPart : 0;
    WTSFreeMemory(info);
    return ticks > 0 ? UnixFromFileTime(static_cast<uint64_t>(ticks)) : 0;
}

}  // namespace

namespace update_detail {

InstallKind ThisInstallKind() {
    const std::wstring dir = ExeDir();
    const bool uninstaller = !dir.empty() &&
                             GetFileAttributesW((dir + L"\\unins000.exe").c_str()) != INVALID_FILE_ATTRIBUTES;
    return DetectInstallKind(dir, uninstaller, uninstaller && DirWritable(dir));
}

uint32_t StartSetup(const std::wstring& installer, const std::wstring& log) {
    // /UPDATE tells setup (installer/ombra.iss) to wait for this engine (/ENGINEPID) to exit and
    // start it again afterwards, whether or not the install worked. A silent setup shows nothing,
    // so its log goes beside the download.
    std::wstring cmd = L"\"" + installer + L"\" /VERYSILENT /SUPPRESSMSGBOXES /NORESTART /UPDATE /ENGINEPID=" +
                       std::to_wstring(GetCurrentProcessId());
    if (!log.empty()) {
        DeleteFileW(log.c_str());  // so one found later is this attempt's (SetupLogState)
        cmd += L" /LOG=\"" + log + L"\"";
    }
    STARTUPINFOW        si{sizeof(si)};
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(installer.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr,
                        nullptr, &si, &pi))
        return GetLastError();
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return 0;
}

void ReportSetupLeftOldVersion(const std::wstring& setup_log, int64_t attempted_unix) {
    const std::string state     = SetupLogState(setup_log, attempted_unix);
    const int64_t     signed_in = SignedInUnix();
    std::optional<std::string> log;  // unset sends Ombra's own log, as every report does
    if (state == "present") log = crash_upload::TodaysLogWith(setup_log, "setup.log");
    crash_upload::ReportError(crash_upload::ErrorKind::Update, "setup_left_old_version", "",
                              "update setup ran, the old version is still installed", log,
                              {{"setup_log", state},
                               {"seconds_since_attempt", std::to_string(static_cast<int64_t>(std::time(nullptr)) - attempted_unix)},
                               {"signed_in_since_attempt", signed_in == 0 ? "unknown" : signed_in > attempted_unix ? "yes" : "no"}});
}

}  // namespace update_detail

const char* SetupLogState(const std::wstring& path, int64_t attempted_unix) {
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data)) return "missing";
    const int64_t written = UnixFromFileTime(ULARGE_INTEGER{{data.ftLastWriteTime.dwLowDateTime, data.ftLastWriteTime.dwHighDateTime}}.QuadPart);
    // Apply deletes the old log and notes the attempt just after starting setup, which may already have
    // written by then: a minute of slack.
    if (written < attempted_unix - 60) return "stale";
    const HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                 nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return "unreadable";
    CloseHandle(f);
    return "present";
}

void CleanupStaleInstallers(const std::wstring& dir, const std::string& current_version) {
    const auto current = ParseSemVer(current_version);
    if (dir.empty() || !current) return;
    WIN32_FIND_DATAW entry{};
    const HANDLE search = FindFirstFileW((dir + L"\\Ombra-Setup-*.exe").c_str(), &entry);
    if (search == INVALID_HANDLE_VALUE) return;
    do {
        if (entry.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) continue;
        const std::wstring name = entry.cFileName;
        const std::wstring prefix = L"Ombra-Setup-", suffix = L".exe";
        if (!name.starts_with(prefix) || !name.ends_with(suffix)) continue;
        const auto version = ParseSemVer(NarrowUtf8(name.substr(prefix.size(), name.size() - prefix.size() - suffix.size())));
        if (!version || CompareSemVer(*version, *current) > 0) continue;

        // An exclusive handle refuses a setup that is open/running. Delete by that same handle,
        // so no other process can open it for a handoff between the check and the deletion.
        const HANDLE file = CreateFileW((dir + L"\\" + name).c_str(), DELETE | FILE_READ_ATTRIBUTES, 0,
                                        nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (file == INVALID_HANDLE_VALUE) continue;
        BY_HANDLE_FILE_INFORMATION info{};
        if (GetFileInformationByHandle(file, &info) &&
            !(info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))) {
            FILE_DISPOSITION_INFO disposition{TRUE};
            SetFileInformationByHandle(file, FileDispositionInfo, &disposition, sizeof(disposition));
        }
        CloseHandle(file);
    } while (FindNextFileW(search, &entry));
    FindClose(search);
}

}  // namespace ombra
