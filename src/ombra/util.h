// Small helpers shared by the engine and the test harness.
#pragma once

#ifdef _WIN32
#include <windows.h>
#include <objbase.h>  // CoInitializeEx; WIN32_LEAN_AND_MEAN leaves it out
#endif

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <string>

namespace ombra {

// What a failed system call leaves behind: GetLastError on Windows, errno on Linux. 0 is no error.
#ifdef _WIN32
using OsError = DWORD;
#else
using OsError = int;
#endif

std::string  NarrowUtf8(const std::wstring& w);
std::wstring WideFromUtf8(const std::string& s);

// Case folding that covers every script and doesn't depend on the system's language: for paths and names,
// never for text shown to the user.
std::wstring LowerCase(std::wstring s);
bool         SameIgnoringCase(const std::wstring& a, const std::wstring& b);
inline bool  SameIgnoringCase(const std::string& a, const std::string& b) { return SameIgnoringCase(WideFromUtf8(a), WideFromUtf8(b)); }

// A steady clock's ticks, and how many make a second.
int64_t QpcNow();
int64_t QpcFrequency();
// Milliseconds on a steady clock, from any start: for waits and deadlines inside one process.
uint64_t NowMs();
// From 1601, where a FILETIME starts, to 1970, in its steps of 100 ns.
inline constexpr int64_t kTicksTo1970 = 116'444'736'000'000'000;
// The wall clock where the user is, down to the second (no tm_wday, tm_yday or tm_isdst on Windows).
std::tm LocalTimeOf(std::chrono::system_clock::time_point at);

// Two lower-case hex digits for each byte.
std::string HexOf(const void* data, size_t size);
// Bytes nobody can guess, from the system. False when its generator failed.
bool RandomBytes(void* to, size_t size);
// HexOf that many of them; empty when the generator failed.
std::string RandomHex(size_t bytes);

std::wstring  EnvVar(const char* name);  // empty when unset
unsigned long OwnProcessId();

#ifdef _WIN32
// The exe a process was started from, of any length; empty when it can't be asked. By id it opens
// the process with PROCESS_QUERY_LIMITED_INFORMATION, which Windows also grants for a game under
// anti-cheat protection.
std::wstring ProcessImagePath(HANDLE process);
std::wstring ProcessImagePath(DWORD pid);
#endif

// Creates every missing directory in `path`'s parent chain. Returns false (and logs) instead of
// dying: a save target that can't be created is a failed save, never a dead engine.
// `error` (nullable) gets the error of the directory that failed, 0 on success;
// `failed_dir` (nullable) that directory, empty on success.
bool EnsureParentDir(const std::wstring& path, OsError* error = nullptr, std::wstring* failed_dir = nullptr);
// Where EnsureParentDir's walk starts: past C: or \\server\share, npos when `dir` is a share's root.
size_t FirstCreatableDirOffset(const std::wstring& dir);

// Whether a file of about `bytes` can go at `path`: creates its folder, checks the disk's room and
// that the folder takes a new file. False is a removed drive, a full disk or a read-only folder.
bool FolderTakesFile(const std::wstring& path, uint64_t bytes);
// Why it doesn't, for an error report.
struct FolderCheck {
    std::string refusal;                  // "" when it takes the file, else "no_folder", "no_volume", "full", "not_writable"
    uint64_t    free_bytes = UINT64_MAX;  // the volume's room; UINT64_MAX when it couldn't be read
    OsError     error      = 0;           // of the call that refused; 0 for "full"
    std::wstring failed_dir;              // "no_folder": the folder that couldn't be created;
                                          // "not_writable": the folder that refused the file
    // Whether the refusing folder's volume says it is read-only (FILE_READ_ONLY_VOLUME): 1 yes,
    // 0 no, -1 unreadable or not asked (asked only for ERROR_WRITE_PROTECT, which alone doesn't
    // say it: a filter driver can return it for a folder on a writable volume).
    int8_t      volume_read_only = -1;
};
FolderCheck CheckFolder(const std::wstring& path, uint64_t bytes);

// `path` if it can take the file, else `fallback` if that can (empty: no fallback), else empty.
std::wstring PickWritablePath(const std::wstring& path, const std::wstring& fallback, uint64_t bytes);

// Current refresh rate of `device` ("primary", or a `\\.\DISPLAYn` name as MonitorSpec carries
// it), rounded to the nearest Hz from the exact rate the display path runs at (143.98 -> 144,
// 59.94 -> 60). Falls back to DEVMODE's whole-Hz figure, which rounds down. 0 if neither reads, and on
// Linux so far.
int DisplayRefreshHz(const std::string& device);

#ifdef _WIN32
// Windows' "Choose your app mode" (Settings > Personalisation > Colours): true for Light, and when
// the value can't be read (Windows' own default).
bool WindowsAppsUseLightTheme();

struct ComInit {
    ComInit() { CoInitializeEx(nullptr, COINIT_MULTITHREADED); }
    ~ComInit() { CoUninitialize(); }
};
#else
struct ComInit {  // nothing to start on Linux
    ComInit() {}
};
#endif

}  // namespace ombra
