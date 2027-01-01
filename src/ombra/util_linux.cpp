#include "ombra/util.h"

#include "ombra/log.h"

#include <cerrno>
#include <cstdlib>
#include <cwctype>

#include <fcntl.h>
#include <locale.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>

namespace ombra {

namespace {
constexpr uint32_t kReplacement = 0xFFFD;  // what a character that can't be one becomes, as on Windows

bool IsCharacter(uint32_t c) { return c <= 0x10FFFF && !(c >= 0xD800 && c <= 0xDFFF); }

std::wstring ParentOf(const std::wstring& path) {
    const size_t slash = path.rfind(L'/');
    return slash == std::wstring::npos ? L"." : slash == 0 ? L"/" : path.substr(0, slash);
}
}  // namespace

std::string NarrowUtf8(const std::wstring& w) {
    std::string out;
    out.reserve(w.size());
    for (const wchar_t wide : w) {
        uint32_t c = static_cast<uint32_t>(wide);
        if (!IsCharacter(c)) c = kReplacement;
        const auto tail = [&](int shift) { out += static_cast<char>(0x80 | ((c >> shift) & 0x3F)); };
        if (c < 0x80) {
            out += static_cast<char>(c);
        } else if (c < 0x800) {
            out += static_cast<char>(0xC0 | (c >> 6));
            tail(0);
        } else if (c < 0x10000) {
            out += static_cast<char>(0xE0 | (c >> 12));
            tail(6);
            tail(0);
        } else {
            out += static_cast<char>(0xF0 | (c >> 18));
            tail(12);
            tail(6);
            tail(0);
        }
    }
    return out;
}

std::wstring WideFromUtf8(const std::string& s) {
    std::wstring out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size();) {
        const unsigned char lead = static_cast<unsigned char>(s[i++]);
        if (lead < 0x80) {
            out += static_cast<wchar_t>(lead);
            continue;
        }
        const int more = lead >= 0xC2 && lead <= 0xDF ? 1 : (lead & 0xF0) == 0xE0 ? 2 : lead >= 0xF0 && lead <= 0xF4 ? 3 : 0;
        uint32_t  c    = more == 1 ? lead & 0x1F : more == 2 ? lead & 0x0F : lead & 0x07;
        int       got  = 0;
        while (got < more && i < s.size()) {
            const unsigned char next = static_cast<unsigned char>(s[i]);
            // The second byte's narrower range rules out overlong forms, surrogates and past U+10FFFF.
            const unsigned char low  = got > 0 ? 0x80 : lead == 0xE0 ? 0xA0 : lead == 0xF0 ? 0x90 : 0x80;
            const unsigned char high = got > 0 ? 0xBF : lead == 0xED ? 0x9F : lead == 0xF4 ? 0x8F : 0xBF;
            if (next < low || next > high) break;
            c = (c << 6) | (next & 0x3F);
            ++got;
            ++i;
        }
        out += static_cast<wchar_t>(more > 0 && got == more ? c : kReplacement);
    }
    return out;
}

// A locale of its own: the program's may be "C", where only a to z have a capital, or Turkish, where I isn't i's.
std::wstring LowerCase(std::wstring s) {
    static const locale_t kUnicode = newlocale(LC_CTYPE_MASK, "C.UTF-8", nullptr);
    for (wchar_t& c : s) {
        if (c >= L'A' && c <= L'Z') c += L'a' - L'A';
        else if (c > 0x7F && kUnicode) c = static_cast<wchar_t>(towlower_l(static_cast<wint_t>(c), kUnicode));
    }
    return s;
}

bool SameIgnoringCase(const std::wstring& a, const std::wstring& b) { return LowerCase(a) == LowerCase(b); }

int64_t QpcNow() {
    timespec now{};
    clock_gettime(CLOCK_MONOTONIC, &now);
    return static_cast<int64_t>(now.tv_sec) * 1000000000 + now.tv_nsec;
}

int64_t QpcFrequency() { return 1000000000; }

std::wstring EnvVar(const char* name) {
    const char* value = std::getenv(name);
    return value ? WideFromUtf8(value) : std::wstring();
}

bool RandomBytes(void* to, size_t size) {
    for (char* at = static_cast<char*>(to); size > 0;) {
        const ssize_t n = getrandom(at, size, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        at += n;
        size -= static_cast<size_t>(n);
    }
    return true;
}

unsigned long OwnProcessId() { return static_cast<unsigned long>(getpid()); }

std::tm LocalTimeOf(std::chrono::system_clock::time_point at) {
    const time_t seconds = std::chrono::system_clock::to_time_t(at);
    std::tm      local{};
    tzset();  // localtime_r alone keeps the time zone the process started with
    localtime_r(&seconds, &local);
    return local;
}

// TODO: ask the desktop, once the engine captures on Linux.
int DisplayRefreshHz(const std::string&) { return 0; }

size_t FirstCreatableDirOffset(const std::wstring&) { return 0; }

bool EnsureParentDir(const std::wstring& path, OsError* error, std::wstring* failed_dir) {
    if (error) *error = 0;
    if (failed_dir) failed_dir->clear();
    const size_t slash = path.rfind(L'/');
    if (slash == std::wstring::npos || slash == 0) return true;
    const std::wstring dir = path.substr(0, slash);
    for (size_t pos = 0; pos != std::wstring::npos;) {
        pos = dir.find(L'/', pos + 1);
        const std::wstring prefix = dir.substr(0, pos);
        const std::string  narrow = NarrowUtf8(prefix);
        if (mkdir(narrow.c_str(), 0777) == 0) continue;
        int         why = errno;
        struct stat st{};
        const bool  there = stat(narrow.c_str(), &st) == 0;
        // A folder that is already there will do, whatever refused the attempt to create it.
        if (there && S_ISDIR(st.st_mode)) continue;
        // Something has that name: a file, or a link or mount whose target is gone, which stat explains.
        if (why == EEXIST) why = there ? ENOTDIR : errno;
        Log::Warn("could not create output directory \"%ls\" for \"%ls\" (error %d)", prefix.c_str(), path.c_str(), why);
        if (error) *error = why;
        if (failed_dir) *failed_dir = prefix;
        return false;
    }
    return true;
}

FolderCheck CheckFolder(const std::wstring& path, uint64_t bytes) {
    FolderCheck check;
    if (!EnsureParentDir(path, &check.error, &check.failed_dir)) {
        check.refusal = "no_folder";
        if (check.error == EROFS) check.volume_read_only = 1;
        return check;
    }
    const std::wstring folder = ParentOf(path);
    struct statvfs     fs{};
    if (statvfs(NarrowUtf8(folder).c_str(), &fs) != 0) {
        check.error   = errno;
        check.refusal = "no_volume";
        return check;
    }
    // No blocks at all: a file system that doesn't count its space (some FUSE ones). A read-only one has
    // none free either, but that isn't the reason: the probe below names it.
    if (fs.f_blocks != 0) check.free_bytes = static_cast<uint64_t>(fs.f_bavail) * fs.f_frsize;
    if (check.free_bytes < bytes && !(fs.f_flag & ST_RDONLY)) {
        check.refusal = "full";
        return check;
    }
    // Its own short name: the clip's may already be as long as a name can be.
    std::string probe = NarrowUtf8(folder) + "/.ombra-probe-XXXXXX";
    const int   fd    = mkostemp(probe.data(), O_CLOEXEC);
    if (fd < 0) {
        check.error      = errno;
        check.failed_dir = folder;
        check.refusal    = "not_writable";
        if (check.error == EROFS) check.volume_read_only = 1;
        return check;
    }
    close(fd);
    unlink(probe.c_str());
    return check;
}

}  // namespace ombra
