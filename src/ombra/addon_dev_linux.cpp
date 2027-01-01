// Everything below the two folders is opened one name at a time from its parent's descriptor, never through a linked
// folder, and each file is checked on the descriptor it is then read from: what is swapped in between is seen.
// Unlike on Windows, a file that a build is still writing is copied as far as it is.
#include "ombra/addon_dev.h"
#include "ombra/addon_dev_platform.h"

#include "ombra/files.h"
#include "ombra/log.h"
#include "ombra/util.h"

#include <cerrno>
#include <utility>

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace ombra::addon_dev_detail {

namespace {

namespace fs = std::filesystem;

// Closing keeps errno: it still says what failed before.
class Fd {
public:
    explicit Fd(int fd) : fd_(fd) {}
    Fd(Fd&& other) noexcept : fd_(std::exchange(other.fd_, -1)) {}
    Fd& operator=(Fd&& other) noexcept {
        std::swap(fd_, other.fd_);
        return *this;
    }
    ~Fd() {
        const int why = errno;
        if (fd_ >= 0) close(fd_);
        errno = why;
    }
    explicit operator bool() const { return fd_ >= 0; }
    int      get() const { return fd_; }
    int      Release() { return std::exchange(fd_, -1); }

private:
    int fd_;
};

std::string Shown(const fs::path& path) { return NarrowUtf8(PathText(path)); }

// The folder the user chose may itself be a link.
Fd OpenRoot(const std::wstring& path) { return Fd(open(NarrowUtf8(path).c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC)); }

// The folder `rel` below `root`, or `root` itself when empty. Fails on a link at any step.
Fd OpenBelow(const Fd& root, const fs::path& rel) {
    Fd at(openat(root.get(), ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    for (const fs::path& name : rel) {
        if (!at) break;
        at = Fd(openat(at.get(), name.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    }
    return at;
}

bool ListOne(const Fd& root, const fs::path& rel, AddonFolderSource source, std::vector<CopyItem>& out, uint64_t& bytes,
             std::string& error) {
    const auto unreadable = [&] {
        error = "couldn't read the add-on's folder";
        Log::Warn("%s can't list \"%s\" in it (%d)", LogTag(source), Shown(rel).c_str(), errno);
        return false;
    };
    Fd         folder = OpenBelow(root, rel);
    DIR* const dir    = folder ? fdopendir(folder.get()) : nullptr;
    if (!dir) return unreadable();
    folder.Release();  // closedir closes it
    struct Closer {
        DIR* dir;
        ~Closer() { closedir(dir); }
    } const closer{dir};

    for (;;) {
        errno = 0;
        const dirent* const entry = readdir(dir);
        if (!entry) return errno == 0 || unreadable();
        const std::string name = entry->d_name;
        if (name == "." || name == "..") continue;
        const fs::path child = rel / name;
        struct stat    st{};
        if (fstatat(dirfd(dir), name.c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0) {
            if (errno == ENOENT) continue;  // removed since it was listed
            return unreadable();
        }
        const bool link = S_ISLNK(st.st_mode);
        if (source == AddonFolderSource::kInstall && (link || (S_ISREG(st.st_mode) && st.st_nlink > 1))) {
            error = LinkRefused(child);
            return false;
        }
        if (link && fstatat(dirfd(dir), name.c_str(), &st, 0) != 0) {
            error = LinkBroken(child);
            return false;
        }
        const bool is_dir = S_ISDIR(st.st_mode);
        if (link && is_dir) {
            Log::Info("%s not copying %s: a linked folder", LogTag(source), Shown(child).c_str());
            continue;
        }
        if (!is_dir && !S_ISREG(st.st_mode)) {  // git leaves a socket in the folders it watches
            Log::Info("%s not copying %s: a pipe, socket or device", LogTag(source), Shown(child).c_str());
            continue;
        }
        out.push_back({child, is_dir});
        if (!is_dir) bytes += static_cast<uint64_t>(st.st_size);
        if (!WithinCaps(out.size(), bytes, source, error)) return false;
    }
}

// `bytes` counts on through all files: one may have grown since the listing. False with errno, or with `error` set.
bool CopyFile(const Fd& from, const Fd& to, const fs::path& rel, AddonFolderSource source, size_t items, uint64_t& bytes,
              std::string& error) {
    const bool        install = source == AddonFolderSource::kInstall;
    const std::string name    = rel.filename().string();
    const Fd          from_dir = OpenBelow(from, rel.parent_path());
    if (!from_dir) return false;
    // O_PATH only finds it: a pipe or device that took its place is never opened.
    const Fd found(openat(from_dir.get(), name.c_str(), O_PATH | O_CLOEXEC | (install ? O_NOFOLLOW : 0)));
    struct stat st{};
    if (!found || fstat(found.get(), &st) != 0) return false;
    if (install && (S_ISLNK(st.st_mode) || (S_ISREG(st.st_mode) && st.st_nlink > 1))) {
        error = LinkRefused(rel);
        return false;
    }
    if (!S_ISREG(st.st_mode)) {
        errno = EINVAL;
        return false;
    }
    const Fd in(open(("/proc/self/fd/" + std::to_string(found.get())).c_str(), O_RDONLY | O_CLOEXEC));
    if (!in) return false;
    const Fd to_dir = OpenBelow(to, rel.parent_path());
    if (!to_dir) return false;
    // May be run if the source may; nothing else of its mode comes along.
    Fd out(openat(to_dir.get(), name.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0666 | (st.st_mode & 0111)));
    if (!out) return false;
    DiskFile          file(reinterpret_cast<void*>(static_cast<intptr_t>(out.get())));
    std::vector<char> buffer(256 * 1024);
    for (;;) {
        const ssize_t got = read(in.get(), buffer.data(), buffer.size());
        if (got < 0 && errno == EINTR) continue;
        if (got < 0) return false;
        if (got == 0) break;
        bytes += static_cast<uint64_t>(got);
        if (!WithinCaps(items, bytes, source, error) || !file.Write(buffer.data(), static_cast<size_t>(got))) return false;
    }
    return close(out.Release()) == 0;  // a network disk may only now say it is full
}

bool MakeFolder(const Fd& to, const fs::path& rel) {
    const Fd parent = OpenBelow(to, rel.parent_path());
    return parent && (mkdirat(parent.get(), rel.filename().c_str(), 0777) == 0 || errno == EEXIST);
}

}  // namespace

bool ListFolder(const std::wstring& from, AddonFolderSource source, std::vector<CopyItem>& out, uint64_t& bytes,
                std::string& error) {
    const Fd root = OpenRoot(from);
    if (!root) {
        error = "couldn't read the add-on's folder";
        Log::Warn("%s can't open %ls (%d)", LogTag(source), from.c_str(), errno);
        return false;
    }
    size_t next = out.size();
    if (!ListOne(root, {}, source, out, bytes, error)) return false;
    for (; next < out.size(); ++next) {
        const CopyItem item = out[next];  // a copy: listing adds to `out`
        if (item.dir && !ListOne(root, item.rel, source, out, bytes, error)) return false;
    }
    return true;
}

bool CopyItems(const std::wstring& from, const std::wstring& slot, AddonFolderSource source,
               const std::vector<CopyItem>& items, std::string& error) {
    error.clear();
    const Fd source_root = OpenRoot(from), slot_root = OpenRoot(slot);
    if (!source_root || !slot_root) {
        error = "couldn't read the add-on's folder";
        Log::Warn("%s can't open %ls or %ls", LogTag(source), from.c_str(), slot.c_str());
        return false;
    }
    uint64_t bytes = 0;
    for (const CopyItem& item : items) {
        if (item.dir ? MakeFolder(slot_root, item.rel)
                     : CopyFile(source_root, slot_root, item.rel, source, items.size(), bytes, error))
            continue;
        const int why = errno;
        if (error.empty()) error = "couldn't copy " + Shown(item.rel);
        Log::Warn("%s copying %s from %ls failed (%d): %s", LogTag(source), Shown(item.rel).c_str(), from.c_str(), why,
                  error.c_str());
        return false;
    }
    return true;
}

}  // namespace ombra::addon_dev_detail
