#include "ombra/log.h"

#include "ombra/log_platform.h"
#include "ombra/paths.h"

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace ombra {

namespace {

using log_detail::LocalNow;
using log_detail::LocalTime;

constexpr size_t kMaxLineBytes = 4096;  // truncated beyond this, not fatal

std::mutex            g_mutex;
log_detail::FileHandle g_file     = OMBRA_NO_LOG_FILE;
bool                  g_opened    = false;  // an open was attempted for g_file_day
unsigned              g_file_day  = 0;
size_t                g_prune_max = 0;      // 0: this process doesn't prune
std::atomic<int>      g_level{static_cast<int>(LogLevel::Info)};
std::atomic<bool>     g_echo{true};
char                  g_process   = 'E';
thread_local const char* t_thread_name = nullptr;

struct Repeat {
    uint64_t    window_start = 0;
    int         in_window    = 0;
    int         suppressed   = 0;
    const char* level_tag    = "";
    std::string sample;  // the last suppressed line's text, for Shutdown's summary
};
// Never destroyed: a detached worker can still log while the process exits.
auto& g_repeat = *new std::unordered_map<uint64_t, Repeat>;

// The repeat key: the call site plus the text with digit runs left out, so one site logging the
// same thing in a loop collapses while distinct lines from one format (per-adapter, per-stage) don't.
uint64_t RepeatKey(const void* site, const char* text) {
    uint64_t h = 1469598103934665603ull ^ reinterpret_cast<uintptr_t>(site);
    for (const char* p = text; *p; ++p) {
        if (*p >= '0' && *p <= '9') continue;
        h = (h ^ static_cast<unsigned char>(*p)) * 1099511628211ull;
    }
    return h;
}

std::wstring LogsDir() {
    const std::wstring& base = Instance().data_dir;
    return base.empty() ? std::wstring() : JoinPath(base, L"logs");
}

std::wstring FileNameFor(const LocalTime& t) {
    wchar_t buf[32];
    std::swprintf(buf, sizeof(buf) / sizeof(buf[0]), L"ombra-%04u%02u%02u.log", t.year, t.month, t.day);
    return buf;
}

// "[HH:MM:SS.mmm] [LEVEL] [P pid thread] text\n", cut at `size`. Returns its length.
size_t FormatLine(char* out, size_t size, const LocalTime& t, const char* level_tag, const char* thread, const char* text) {
    std::snprintf(out, size, "[%02u:%02u:%02u.%03u] [%s] [%c %lu %s] %s\n", t.hour, t.minute, t.second, t.millisecond,
                  level_tag, g_process, log_detail::ProcessId(), thread, text);
    return std::strlen(out);
}

void CloseLocked() {
    if (log_detail::IsOpen(g_file)) log_detail::Close(g_file);
    g_file = OMBRA_NO_LOG_FILE;
}

void OpenLocked(const LocalTime& st) {
    CloseLocked();
    g_opened   = true;
    g_file_day = st.day;
    const std::wstring dir = LogsDir();
    if (dir.empty()) return;  // no file logging; the stdout echo still works
    // Not EnsureParentDir: it logs on failure, and this runs under g_mutex. data_dir and logs are
    // the two levels that may be missing.
    log_detail::MakeDir(Instance().data_dir);
    log_detail::MakeDir(dir);
    const std::wstring name = FileNameFor(st);
    if (g_prune_max) log_detail::PruneDir(dir, name, g_prune_max);
    g_file = log_detail::OpenAppend(JoinPath(dir, name));
}

void EnsureOpenLocked(const LocalTime& st) {
    // A resident engine runs for days: roll to the new day's file (and prune) at midnight.
    if (!g_opened || st.day != g_file_day) OpenLocked(st);
}

const char* LevelTag(LogLevel level) {
    switch (level) {
        case LogLevel::Debug: return "DEBUG";
        case LogLevel::Warn:  return "WARN ";
        case LogLevel::Error: return "ERROR";
        default:              return "INFO ";
    }
}

void EmitLocked(const LocalTime& st, const char* level_tag, const char* text) {
    char thread[24];
    if (t_thread_name) {
        std::snprintf(thread, sizeof(thread), "%s", t_thread_name);
    } else {
        std::snprintf(thread, sizeof(thread), "%lu", log_detail::ThreadId());
    }
    char line[kMaxLineBytes + 96];
    const size_t len = FormatLine(line, sizeof(line), st, level_tag, thread, text);
    if (g_echo.load(std::memory_order_relaxed)) std::fwrite(line, 1, len, stdout);
    if (log_detail::IsOpen(g_file)) log_detail::AppendLine(g_file, std::string_view(line, len));
}

void WriteLine(LogLevel level, const void* site, const char* text) {
    if (static_cast<int>(level) < g_level.load(std::memory_order_relaxed)) return;
    const LocalTime st  = LocalNow();
    const uint64_t  now = log_detail::TickMs();

    std::lock_guard<std::mutex> lock(g_mutex);
    EnsureOpenLocked(st);

    Repeat& r = g_repeat[RepeatKey(site, text)];
    if (r.window_start == 0 || now - r.window_start >= static_cast<uint64_t>(log_detail::kRepeatWindowMs)) {
        r.window_start = now;
        r.in_window    = 0;
    }
    if (++r.in_window > log_detail::kBurst) {
        ++r.suppressed;
        r.level_tag = LevelTag(level);
        r.sample    = text;
        return;
    }
    if (r.suppressed) {
        char buf[kMaxLineBytes + 64];
        std::snprintf(buf, sizeof(buf), "%s (and %d more like it suppressed)", text, r.suppressed);
        r.suppressed = 0;
        r.sample.clear();
        EmitLocked(st, LevelTag(level), buf);
        return;
    }
    EmitLocked(st, LevelTag(level), text);
}

void LogV(LogLevel level, const char* fmt, va_list args) {
    if (static_cast<int>(level) < g_level.load(std::memory_order_relaxed)) return;
    char text[kMaxLineBytes];
    if (!log_detail::FormatText(text, sizeof(text), fmt, args)) {
        WriteLine(level, fmt, (std::string("<unformattable> ") + fmt).c_str());
        return;
    }
    WriteLine(level, fmt, text);
}

void LogVW(LogLevel level, const wchar_t* fmt, va_list args) {
    if (static_cast<int>(level) < g_level.load(std::memory_order_relaxed)) return;
    char       text[kMaxLineBytes];
    const bool ok = log_detail::FormatText(text, sizeof(text), fmt, args);
    WriteLine(level, fmt, ok ? text : "<unencodable log message>");
}

}  // namespace

LogLevel ParseLogLevel(std::string_view s) { return s == "debug" ? LogLevel::Debug : LogLevel::Info; }

namespace log_detail {

void PruneDir(const std::wstring& dir, const std::wstring& keep_name, size_t max_bytes) {
    std::vector<LogFile> entries = ListLogs(dir);

    // Oldest first by the YYYYMMDD in the name, whatever the prefix (ombra-, and umbra- from before
    // the rename); a name without a date sorts first.
    auto date_of = [](const std::wstring& name) {
        const size_t dash = name.rfind(L'-');
        return dash == std::wstring::npos ? std::wstring() : name.substr(dash + 1);
    };
    std::sort(entries.begin(), entries.end(), [&](const LogFile& a, const LogFile& b) {
        const std::wstring da = date_of(a.name), db = date_of(b.name);
        return da != db ? da < db : a.name < b.name;
    });

    uint64_t total = 0;
    for (const auto& e : entries) total += e.size;
    for (const auto& e : entries) {
        if (total <= max_bytes) break;
        if (SameFileName(e.name, keep_name)) continue;
        if (DeleteLog(JoinPath(dir, e.name))) total -= e.size;
    }
}

void CopyCut(char* out, size_t size, std::string_view utf8) {
    size_t n = utf8.size();
    if (n >= size) {
        n = size - 1;
        while (n > 0 && (static_cast<unsigned char>(utf8[n]) & 0xC0) == 0x80) --n;  // not inside a character
    }
    utf8.copy(out, n);
    out[n] = '\0';
}

void ResetRepeatState() {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_repeat.clear();
}

}  // namespace log_detail

std::wstring Log::Init() {
    const LocalTime st = LocalNow();
    std::lock_guard<std::mutex> lock(g_mutex);
    EnsureOpenLocked(st);
    if (!log_detail::IsOpen(g_file)) return L"";
    return JoinPath(LogsDir(), FileNameFor(st));
}

void Log::SetProcessTag(char tag) { g_process = tag; }

void Log::SetThreadName(const char* name) {
    t_thread_name = name;
    log_detail::NameThisThread(name);
}

const char* Log::CurrentThreadName() { return t_thread_name; }

void Log::Emergency(const char* thread, const char* text) {
    // Static, not stack: this runs on the crash thread (crash.cpp), but keep it frame-light anyway.
    static char line[kMaxLineBytes + 96];
    const LocalTime st = LocalNow();
    bool locked = false;
    for (int i = 0; i < 20 && !(locked = g_mutex.try_lock()); ++i) log_detail::PauseMs(10);
    if (locked && (!g_opened || st.day != g_file_day)) OpenLocked(st);  // only when the mutex is ours
    const size_t len = FormatLine(line, sizeof(line), st, "ERROR", thread, text);
    // The file first: writing to a stdout nobody reads any more can end the process.
    const log_detail::FileHandle file = g_file;
    if (log_detail::IsOpen(file)) log_detail::AppendLine(file, std::string_view(line, len));
    // Unlocked: the crashed thread may hold the stdout stream lock.
    log_detail::EchoUnlocked(line, len);
    if (locked) g_mutex.unlock();
}

void Log::SetEcho(bool on) { g_echo.store(on, std::memory_order_relaxed); }

void Log::SetLevel(LogLevel level) { g_level.store(static_cast<int>(level), std::memory_order_relaxed); }

LogLevel Log::Level() { return static_cast<LogLevel>(g_level.load(std::memory_order_relaxed)); }

void Log::EnablePruning(size_t max_total_bytes) {
    const LocalTime st = LocalNow();
    std::lock_guard<std::mutex> lock(g_mutex);
    g_prune_max = max_total_bytes;
    const std::wstring dir = LogsDir();
    if (!dir.empty() && max_total_bytes) log_detail::PruneDir(dir, FileNameFor(st), max_total_bytes);
}

void Log::Shutdown() {
    const LocalTime st = LocalNow();
    std::lock_guard<std::mutex> lock(g_mutex);
    for (auto& [site, r] : g_repeat) {
        if (!r.suppressed) continue;
        char buf[kMaxLineBytes + 64];
        std::snprintf(buf, sizeof(buf), "%d more suppressed, last: %s", r.suppressed, r.sample.c_str());
        r.suppressed = 0;
        EnsureOpenLocked(st);
        EmitLocked(st, r.level_tag, buf);
    }
    CloseLocked();
    g_opened = false;
}

void Log::Debug(const char* fmt, ...) { va_list a; va_start(a, fmt); LogV(LogLevel::Debug, fmt, a); va_end(a); }
void Log::Info(const char* fmt, ...)  { va_list a; va_start(a, fmt); LogV(LogLevel::Info, fmt, a); va_end(a); }
void Log::Warn(const char* fmt, ...)  { va_list a; va_start(a, fmt); LogV(LogLevel::Warn, fmt, a); va_end(a); }
void Log::Error(const char* fmt, ...) { va_list a; va_start(a, fmt); LogV(LogLevel::Error, fmt, a); va_end(a); }

void Log::DebugW(const wchar_t* fmt, ...) { va_list a; va_start(a, fmt); LogVW(LogLevel::Debug, fmt, a); va_end(a); }
void Log::InfoW(const wchar_t* fmt, ...)  { va_list a; va_start(a, fmt); LogVW(LogLevel::Info, fmt, a); va_end(a); }
void Log::WarnW(const wchar_t* fmt, ...)  { va_list a; va_start(a, fmt); LogVW(LogLevel::Warn, fmt, a); va_end(a); }
void Log::ErrorW(const wchar_t* fmt, ...) { va_list a; va_start(a, fmt); LogVW(LogLevel::Error, fmt, a); va_end(a); }

}  // namespace ombra
