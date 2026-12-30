#include "ombra/config_platform.h"

#include "ombra/paths_platform.h"
#include "ombra/util.h"

#include <cerrno>
#include <cstdio>
#include <cstdlib>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace ombra::config_detail {

namespace {

bool IsNameStart(char c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_'; }
bool IsNamePart(char c) { return IsNameStart(c) || (c >= '0' && c <= '9'); }

bool WriteAll(int fd, const std::string& text) {
    for (size_t at = 0; at < text.size();) {
        const ssize_t n = write(fd, text.data() + at, text.size() - at);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        at += static_cast<size_t>(n);
    }
    return true;
}

bool IsLink(const std::string& path) {
    struct stat st {};
    return lstat(path.c_str(), &st) == 0 && S_ISLNK(st.st_mode);
}

// The file behind a link, so that a config.json kept elsewhere (a dotfiles folder) stays a link. Empty when the
// link leads nowhere: its drive may just not be mounted.
std::string BehindLinks(const std::string& path) {
    char* real = realpath(path.c_str(), nullptr);
    if (!real) return IsLink(path) ? std::string() : path;
    std::string out = real;
    free(real);
    return out;
}

}  // namespace

std::wstring ExpandVariables(const std::wstring& path) {
    const std::string in = NarrowUtf8(path);
    std::string       out;
    size_t            at = 0;
    if (const std::string home = paths_detail::UserHome(); !home.empty() && (in == "~" || in.starts_with("~/"))) {
        out = home;
        at  = 1;
    }
    while (at < in.size()) {
        if (in[at] == '$') {
            const bool   braces = at + 1 < in.size() && in[at + 1] == '{';
            const size_t start  = at + (braces ? 2 : 1);
            size_t       end    = start;
            if (end < in.size() && IsNameStart(in[end]))
                while (end < in.size() && IsNamePart(in[end])) ++end;
            const bool whole = end > start && (!braces || (end < in.size() && in[end] == '}'));
            if (const char* value = whole ? std::getenv(in.substr(start, end - start).c_str()) : nullptr) {
                out += value;
                at = end + (braces ? 1 : 0);
                continue;
            }
        }
        out += in[at++];
    }
    return WideFromUtf8(out);
}

bool SameFolderName(const std::wstring& a, const std::wstring& b) { return a == b; }

ConfigRead ReadWholeFile(const std::wstring& path, std::string& text) {
    const std::string narrow = NarrowUtf8(path);
    const int         fd     = open(narrow.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        const bool missing = errno == ENOENT || errno == ENOTDIR;
        return missing && !IsLink(narrow) ? ConfigRead::kMissing : ConfigRead::kUnreadable;
    }
    text.clear();
    char    buf[16 * 1024];
    ssize_t got = 0;
    while ((got = read(fd, buf, sizeof(buf))) > 0 || (got < 0 && errno == EINTR))
        if (got > 0) text.append(buf, static_cast<size_t>(got));
    close(fd);
    return got == 0 ? ConfigRead::kRead : ConfigRead::kUnreadable;
}

bool ReplaceWholeFile(const std::wstring& path, const std::string& text) {
    const std::string target = BehindLinks(NarrowUtf8(path));
    if (target.empty()) return false;
    const std::string tmp = target + ".tmp";
    // A rename would replace a read-only file without asking.
    struct stat old {};
    const bool  exists = stat(target.c_str(), &old) == 0;
    if (exists && access(target.c_str(), W_OK) != 0) return false;

    // For this user only: add-on settings can hold tokens. A .tmp left by a crash would keep its own mode.
    unlink(tmp.c_str());
    const int fd = open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) return false;
    if (exists) (void)!fchmod(fd, old.st_mode & 0777);
    // fsync: without it a power cut can leave the new name on an empty file.
    const bool written = WriteAll(fd, text) && fsync(fd) == 0;
    const bool closed  = close(fd) == 0;
    if (written && closed && rename(tmp.c_str(), target.c_str()) == 0) return true;
    unlink(tmp.c_str());
    return false;
}

}  // namespace ombra::config_detail
