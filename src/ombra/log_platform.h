// What log.cpp and telemetry.cpp ask of the system. log_win.cpp and log_linux.cpp each answer it; only
// these and their tests include this.
// None of these may log: they run under the log's own mutex.
#pragma once

#include "ombra/log.h"

#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

// A macro, so g_file is set before any constructor runs and can log.
#ifdef _WIN32
#define OMBRA_NO_LOG_FILE INVALID_HANDLE_VALUE
#else
#define OMBRA_NO_LOG_FILE (-1)
#endif

namespace ombra::log_detail {

struct LocalTime {
    unsigned year = 0, month = 0, day = 0, hour = 0, minute = 0, second = 0, millisecond = 0;
};
LocalTime LocalNow();
uint64_t  TickMs();  // steady, from any start
void      PauseMs(unsigned ms);

unsigned long ProcessId();
unsigned long ThreadId();
void          NameThisThread(const char* name);  // for debuggers and dumps

// Already existing is fine; a failure shows when the file won't open. Linux creates missing parents
// too: a new account can lack ~/.local/share.
void MakeDir(const std::wstring& path);

struct LogFile {
    std::wstring name;
    uint64_t     size = 0;
};
std::vector<LogFile> ListLogs(const std::wstring& dir);  // its *.log files
bool                 DeleteLog(const std::wstring& path);
bool                 SameFileName(const std::wstring& a, const std::wstring& b);

// printf into `out`, cut at `size`, always terminated. %ls comes out as UTF-8 and numbers keep a decimal
// point, whatever the process locale. False when an argument can't be converted.
bool FormatText(char* out, size_t size, const char* fmt, va_list args);
bool FormatText(char* out, size_t size, const wchar_t* fmt, va_list args);

// Copies UTF-8 into `out`, cut between characters at `size`, always terminated (log.cpp).
void CopyCut(char* out, size_t size, std::string_view utf8);

// stdout without taking its lock.
void EchoUnlocked(const char* text, size_t len);

}  // namespace ombra::log_detail
