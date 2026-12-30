#include "ombra/log_platform.h"

#include "ombra/util.h"

#include <cerrno>
#include <cstdio>
#include <cwchar>
#include <filesystem>

#include <dirent.h>
#include <fcntl.h>
#include <locale.h>
#include <pthread.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

namespace ombra::log_detail {

namespace {

// The locale the formatting below runs in, for this thread only: UTF-8 text, "C" numbers.
class Utf8Text {
public:
    Utf8Text() {
        static const locale_t utf8 = newlocale(LC_CTYPE_MASK, "C.UTF-8", static_cast<locale_t>(nullptr));
        if (utf8) before_ = uselocale(utf8);
    }
    ~Utf8Text() {
        if (before_) uselocale(before_);
    }
    Utf8Text(const Utf8Text&) = delete;
    Utf8Text& operator=(const Utf8Text&) = delete;

private:
    locale_t before_ = nullptr;
};

}  // namespace

FileHandle OpenAppend(const std::wstring& path) {
    // O_APPEND: every write goes to the current end of file, whole against other appenders, so lines
    // from the engine, overlay and toasts never tear.
    return open(NarrowUtf8(path).c_str(), O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0600);
}

bool IsOpen(FileHandle file) { return file != OMBRA_NO_LOG_FILE; }

void Close(FileHandle file) { close(file); }

bool AppendLine(FileHandle file, std::string_view line) {
    // Unbuffered: this process can be killed at any time, and a logged line must survive it.
    ssize_t n = 0;
    do {
        n = write(file, line.data(), line.size());
    } while (n < 0 && errno == EINTR);
    return n == static_cast<ssize_t>(line.size());
}

LocalTime LocalNow() {
    timespec now{};
    clock_gettime(CLOCK_REALTIME, &now);
    tm t{};
    tzset();  // localtime_r alone keeps the time zone the process started with
    localtime_r(&now.tv_sec, &t);
    const auto u = [](int v) { return static_cast<unsigned>(v); };
    return {u(t.tm_year + 1900), u(t.tm_mon + 1), u(t.tm_mday), u(t.tm_hour), u(t.tm_min), u(t.tm_sec),
            static_cast<unsigned>(now.tv_nsec / 1000000)};
}

uint64_t TickMs() {
    timespec now{};
    clock_gettime(CLOCK_BOOTTIME, &now);  // counts sleep too, as GetTickCount64 does
    return static_cast<uint64_t>(now.tv_sec) * 1000 + static_cast<uint64_t>(now.tv_nsec) / 1000000;
}

void PauseMs(unsigned ms) {
    timespec left{static_cast<time_t>(ms / 1000), static_cast<long>(ms % 1000) * 1000000};
    while (nanosleep(&left, &left) != 0 && errno == EINTR) {}
}

unsigned long ProcessId() { return static_cast<unsigned long>(getpid()); }

unsigned long ThreadId() { return static_cast<unsigned long>(gettid()); }

void NameThisThread(const char* name) {
    if (gettid() == getpid()) return;  // the main thread's name is the program's, in ps and pkill
    char cut[16];  // the longest the kernel takes; a longer one is refused, not cut
    std::snprintf(cut, sizeof(cut), "%s", name);
    pthread_setname_np(pthread_self(), cut);
}

void MakeDir(const std::wstring& path) {
    std::error_code ignored;
    std::filesystem::create_directories(NarrowUtf8(path), ignored);
}

std::vector<LogFile> ListLogs(const std::wstring& dir) {
    std::vector<LogFile> files;
    const std::string    folder = NarrowUtf8(dir);
    DIR* const           d      = opendir(folder.c_str());
    if (!d) return files;
    while (const dirent* e = readdir(d)) {
        const std::string name = e->d_name;
        struct stat       st{};
        if (!name.ends_with(".log") || fstatat(dirfd(d), e->d_name, &st, 0) != 0 || !S_ISREG(st.st_mode)) continue;
        files.push_back({WideFromUtf8(name), static_cast<uint64_t>(st.st_size)});
    }
    closedir(d);
    return files;
}

bool DeleteLog(const std::wstring& path) { return unlink(NarrowUtf8(path).c_str()) == 0; }

bool SameFileName(const std::wstring& a, const std::wstring& b) { return a == b; }

bool FormatText(char* out, size_t size, const char* fmt, va_list args) {
    const Utf8Text locale;
    return std::vsnprintf(out, size, fmt, args) >= 0;  // a cut line returns the length it wanted
}

bool FormatText(char* out, size_t size, const wchar_t* fmt, va_list args) {
    const Utf8Text locale;
    wchar_t        wide[4096];
    wide[0] = L'\0';
    errno   = 0;
    // -1 is a cut line as well as a failure; only the failure sets EILSEQ.
    if (std::vswprintf(wide, sizeof(wide) / sizeof(wide[0]), fmt, args) < 0 && errno == EILSEQ) return false;
    wide[sizeof(wide) / sizeof(wide[0]) - 1] = L'\0';
    CopyCut(out, size, NarrowUtf8(wide));
    return true;
}

void EchoUnlocked(const char* text, size_t len) {
    // Past stdio's buffer: what it still holds may belong to the thread that crashed.
    while (len > 0) {
        const ssize_t n = write(STDOUT_FILENO, text, len);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return;
        text += n;
        len -= static_cast<size_t>(n);
    }
}

}  // namespace ombra::log_detail
