#include "ombra/files.h"

#include "ombra/log.h"
#include "ombra/util.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <thread>

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

namespace ombra {

namespace {

void* AsHandle(int fd) { return reinterpret_cast<void*>(static_cast<intptr_t>(fd)); }
int   AsFd(void* handle) { return static_cast<int>(reinterpret_cast<intptr_t>(handle)); }

bool SyncPath(const std::string& path, int flags) {
    const int fd = open(path.c_str(), flags | O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    const bool ok = fsync(fd) == 0;
    close(fd);
    return ok;
}

// After a rename, which has happened whatever this says; some file systems can't sync a folder.
void SyncFolderOf(const std::string& path) {
    const size_t slash = path.rfind('/');
    SyncPath(slash == std::string::npos ? "." : slash == 0 ? "/" : path.substr(0, slash), O_DIRECTORY);
}

// Fails with EEXIST when `to` is there.
bool RenameToFree(const std::string& from, const std::string& to) {
    if (renameat2(AT_FDCWD, from.c_str(), AT_FDCWD, to.c_str(), RENAME_NOREPLACE) == 0) return true;
    if (errno != EINVAL && errno != ENOSYS && errno != EOPNOTSUPP) return false;
    // A file system that can't refuse (some network and FUSE ones): claim the name with an empty file or folder,
    // which only one can make, and rename over that.
    struct stat st{};
    if (lstat(from.c_str(), &st) != 0) return false;
    const bool folder = S_ISDIR(st.st_mode);
    if (folder) {
        if (mkdir(to.c_str(), 0700) != 0) return false;
    } else {
        const int fd = open(to.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        if (fd < 0) return false;
        close(fd);
    }
    if (rename(from.c_str(), to.c_str()) == 0) return true;
    const int why = errno;
    folder ? rmdir(to.c_str()) : unlink(to.c_str());
    errno = why;
    return false;
}

}  // namespace

std::wstring PathText(const std::filesystem::path& path) { return WideFromUtf8(path.string()); }

std::optional<FileFacts> LookAtFile(const std::wstring& path) {
    struct stat st{};
    if (stat(NarrowUtf8(path).c_str(), &st) != 0) return std::nullopt;
    return FileFacts{static_cast<uint64_t>(st.st_size), static_cast<int64_t>(st.st_mtim.tv_sec) * 1000000000 + st.st_mtim.tv_nsec,
                     S_ISDIR(st.st_mode)};
}

bool SamePath(const std::wstring& a, const std::wstring& b) { return a == b; }

bool NamesSameFile(const std::wstring& a, const std::wstring& b) {
    if (a == b) return true;
    struct stat x{}, y{};
    // The spelling counts: two hard links are one file too, under two names.
    return SameIgnoringCase(a, b) && lstat(NarrowUtf8(a).c_str(), &x) == 0 && lstat(NarrowUtf8(b).c_str(), &y) == 0 &&
           x.st_dev == y.st_dev && x.st_ino == y.st_ino;
}

std::wstring FitFileName(std::wstring name, size_t spare) {
    const size_t room  = 255 - std::min(spare, size_t{255});
    size_t       bytes = 0;
    for (size_t i = 0; i < name.size(); ++i) {
        bytes += NarrowUtf8(name.substr(i, 1)).size();
        if (bytes > room) {
            name.resize(i);
            break;
        }
    }
    return name;
}

size_t FileNameLength(const std::wstring& name) { return NarrowUtf8(name).size(); }

int LastFileError() { return errno; }

bool RemoveFile(const std::wstring& path) { return unlink(NarrowUtf8(path).c_str()) == 0; }

bool RenameOver(const std::wstring& from, const std::wstring& to, bool to_disk) {
    const std::string source = NarrowUtf8(from), target = NarrowUtf8(to);
    // Its bytes first: the new name can otherwise reach the disk before them, on an empty file.
    if (to_disk && !SyncPath(source, 0)) return false;
    if (rename(source.c_str(), target.c_str()) != 0) return false;
    if (to_disk) SyncFolderOf(target);
    return true;
}

Renamed RenameNew(const std::wstring& from, const std::wstring& to, bool to_disk) {
    const std::string source = NarrowUtf8(from), target = NarrowUtf8(to);
    // Linux would rename a file that is still being written.
    const DiskFile unwritten(from, DiskFile::Mode::kRead);
    if (unwritten.problem() == DiskFile::Problem::kInUse) return Renamed::kInUse;
    if (to_disk && !SyncPath(source, 0)) return Renamed::kOther;
    if (!RenameToFree(source, target)) {
        if (errno != EEXIST) return Renamed::kOther;
        if (!NamesSameFile(from, to)) return Renamed::kTaken;
        // The folder ignores case, so the file is in its own way: through a third name, and back if that fails.
        const std::filesystem::path end = target;
        const std::string step = (end.parent_path() / ("ombra-renaming-" + std::to_string(getpid()))).string() + end.extension().string();
        if (!RenameToFree(source, step)) return Renamed::kOther;
        if (!RenameToFree(step, target)) {
            const int why = errno;
            if (!RenameToFree(step, source)) Log::Warn("files: %s couldn't get its name back, it is now %s", source.c_str(), step.c_str());
            errno = why;
            return why == EEXIST ? Renamed::kTaken : Renamed::kOther;
        }
    }
    if (to_disk) SyncFolderOf(target);
    return Renamed::kDone;
}

FolderMade MakeNewFolder(const std::wstring& path) {
    if (mkdir(NarrowUtf8(path).c_str(), 0777) == 0) return FolderMade::kDone;
    return errno == EEXIST ? FolderMade::kTaken : FolderMade::kOther;
}

bool RemoveEmptyFolder(const std::wstring& path) { return rmdir(NarrowUtf8(path).c_str()) == 0; }

std::optional<uint64_t> FreeBytesAt(const std::wstring& folder) {
    struct statvfs fs{};
    if (statvfs(folder.empty() ? "." : NarrowUtf8(folder).c_str(), &fs) != 0) return std::nullopt;
    if (fs.f_blocks == 0) return std::nullopt;  // some FUSE ones don't count their space
    return static_cast<uint64_t>(fs.f_bavail) * fs.f_frsize;
}

DiskFile::DiskFile(const std::wstring& path, Mode mode) {
    const int flags = mode == Mode::kRead     ? O_RDONLY
                      : mode == Mode::kCreate ? O_WRONLY | O_CREAT
                      : mode == Mode::kNew    ? O_WRONLY | O_CREAT | O_EXCL
                                              : O_RDWR;
    int       fd    = open(NarrowUtf8(path).c_str(), flags | O_CLOEXEC, 0666);
    if (fd < 0) problem_ = errno == ENOENT || errno == ENOTDIR ? Problem::kMissing : errno == EEXIST ? Problem::kTaken : Problem::kOther;
    // A file system without locks (some network ones) refuses with another error: then there is none to respect.
    if (fd >= 0 && flock(fd, (mode == Mode::kRead ? LOCK_SH : LOCK_EX) | LOCK_NB) != 0 && errno == EWOULDBLOCK) {
        problem_ = Problem::kInUse;
        close(fd);
        fd = -1;
    }
    // Only once it's ours: O_TRUNC would empty the file another process is writing.
    if (fd >= 0 && mode == Mode::kCreate && ftruncate(fd, 0) != 0) {
        problem_ = Problem::kOther;
        close(fd);
        fd = -1;
    }
    handle_ = AsHandle(fd);
}

DiskFile::DiskFile(void* handle) : handle_(handle ? handle : AsHandle(-1)), borrowed_(true) {
    if (!IsOpen()) problem_ = Problem::kOther;
}

DiskFile::~DiskFile() { Close(); }

bool DiskFile::IsOpen() const { return AsFd(handle_) >= 0; }

void DiskFile::Close() {
    if (IsOpen() && !borrowed_) close(AsFd(handle_));
    handle_ = AsHandle(-1);
}

std::optional<uint64_t> DiskFile::Size() const {
    struct stat st{};
    if (fstat(AsFd(handle_), &st) != 0) return std::nullopt;
    return static_cast<uint64_t>(st.st_size);
}

bool DiskFile::ReadAt(uint64_t offset, void* to, size_t size) const {
    uint8_t* out = static_cast<uint8_t*>(to);
    while (size > 0) {
        const ssize_t got = pread(AsFd(handle_), out, size, static_cast<off_t>(offset));
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) return false;
        out += got;
        offset += static_cast<uint64_t>(got);
        size -= static_cast<size_t>(got);
    }
    return true;
}

bool DiskFile::SeekTo(uint64_t offset) { return lseek(AsFd(handle_), static_cast<off_t>(offset), SEEK_SET) >= 0; }

bool DiskFile::Write(const void* from, size_t size) {
    const uint8_t* p = static_cast<const uint8_t*>(from);
    while (size > 0) {
        const ssize_t wrote = write(AsFd(handle_), p, size);
        if (wrote < 0 && errno == EINTR) continue;
        if (wrote <= 0) return false;
        p += wrote;
        size -= static_cast<size_t>(wrote);
    }
    return true;
}

bool DiskFile::CutTo(uint64_t size) { return SeekTo(size) && ftruncate(AsFd(handle_), static_cast<off_t>(size)) == 0; }

bool DiskFile::Sync() { return fsync(AsFd(handle_)) == 0; }

// The file stays when the lock ends: removing it would let two processes each lock their own.
NamedLock::NamedLock(const std::wstring& name, int wait_ms)
    : handle_(AsHandle(open(NarrowUtf8(name).c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600))) {
    const int fd = AsFd(handle_);
    if (fd < 0) return;
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(wait_ms);
    // flock takes no time limit, so it is asked again; it is nearly always free the first time.
    while (!(held_ = flock(fd, LOCK_EX | LOCK_NB) == 0)) {
        if ((errno != EWOULDBLOCK && errno != EINTR) || std::chrono::steady_clock::now() >= until) return;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
}

NamedLock::~NamedLock() {
    if (AsFd(handle_) >= 0) close(AsFd(handle_));
}

}  // namespace ombra
