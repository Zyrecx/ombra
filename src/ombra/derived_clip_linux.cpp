// Who writes the file is asked with leases (fcntl F_SETLEASE): the kernel grants a read lease only while nobody has
// the file open for writing, and holds back whoever opens it for writing until the lease ends. Where there are no
// leases, or the file belongs to another user (a mount with a fixed owner), the writer's flock answers instead; it doesn't see a program that opened the path itself.
#include "ombra/derived_clip.h"
#include "ombra/derived_clip_platform.h"

#include "ombra/log.h"
#include "ombra/util.h"

#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <system_error>

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/vfs.h>
#include <unistd.h>

namespace ombra::derived_clip_detail {

namespace {

enum class Lease { kHeld, kRefused, kNoLeases };

// `fd` must be open for reading only. The lease ends with its last copy.
Lease TakeLease(int fd, int type) {
    // NFS and SMB also refuse one the server didn't offer, which says nothing about who has the file open.
    struct statfs fs{};
    if (fstatfs(fd, &fs) != 0) return Lease::kNoLeases;
    const auto kind = static_cast<uint32_t>(fs.f_type);
    constexpr uint32_t kNfs = 0x6969, kCifs = 0xFF534D42, kSmb2 = 0xFE534D42;  // linux/magic.h
    if (kind == kNfs || kind == kCifs || kind == kSmb2) return Lease::kNoLeases;
    // The kernel signals the holder when someone wants the file. Its usual SIGIO would end the program; SIGURG is
    // ignored unless asked for.
    if (fcntl(fd, F_SETSIG, SIGURG) != 0) return Lease::kNoLeases;
    if (fcntl(fd, F_SETLEASE, type) == 0) return Lease::kHeld;
    return errno == EAGAIN ? Lease::kRefused : Lease::kNoLeases;
}

// `path` still names the file `fd` has open. If not, errno says why: ENOENT also when another file is there.
bool StillAt(int fd, const std::string& path) {
    struct stat open_file{}, named{};
    if (fstat(fd, &open_file) != 0 || lstat(path.c_str(), &named) != 0) return false;
    if (open_file.st_dev == named.st_dev && open_file.st_ino == named.st_ino) return true;
    errno = ENOENT;
    return false;
}

}  // namespace

std::wstring FinalPath(const std::wstring& path, bool folder) {
    char* const full = realpath(NarrowUtf8(path).c_str(), nullptr);
    if (!full) return {};
    struct stat  st{};
    std::wstring out;
    if (stat(full, &st) == 0 && (folder ? S_ISDIR(st.st_mode) : S_ISREG(st.st_mode))) out = PathText(full);
    std::free(full);
    return out;
}

bool NameTaken(const std::wstring& path) {
    struct stat st{};
    return lstat(NarrowUtf8(path).c_str(), &st) == 0;
}

void SweepLeftovers(const std::wstring& dir) {
    const std::string ext = NarrowUtf8(kDerivedClipPartExt);
    std::error_code   ec;
    for (std::filesystem::directory_iterator it(NarrowUtf8(dir), ec), end; !ec && it != end; it.increment(ec)) {
        const std::string path = it->path().string();
        if (path.size() < ext.size() || path.compare(path.size() - ext.size(), ext.size(), ext) != 0) continue;
        // For reading only, so a Finish asking at this moment doesn't see a writer.
        const int fd = open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) continue;
        struct stat st{};
        // A write lease: granted only when nobody else has it open at all. Without leases it stays: a hidden file
        // left behind is better than deleting one that is being written.
        if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && TakeLease(fd, F_WRLCK) == Lease::kHeld && StillAt(fd, path) &&
            unlink(path.c_str()) == 0)
            Log::Info("derived clip: removed the leftover %s", path.c_str());
        close(fd);
    }
}

Made MakeFile(const std::wstring& path, int& writer, int& keeper) {
    const std::string name  = NarrowUtf8(path);
    const int         given = open(name.c_str(), O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0666);
    if (given < 0) return errno == EEXIST ? Made::kTaken : Made::kOther;
    // Belongs to this open of the file, so it lasts until every copy of `given` is closed, in any process. Fails
    // where there are no locks: then nothing there can tell.
    flock(given, LOCK_EX | LOCK_NB);
    // Its own open, for reading only: a read lease needs that, and it must not count as a writer.
    const int held = open(("/proc/self/fd/" + std::to_string(given)).c_str(), O_RDONLY | O_CLOEXEC);
    if (held < 0) {
        const int why = errno;
        unlink(name.c_str());
        close(given);
        errno = why;
        return Made::kOther;
    }
    writer = given;
    keeper = held;
    return Made::kDone;
}

// The lease and the lock are on `keeper`, and end when it closes.
NoWriters::NoWriters(const std::wstring& path, int keeper) {
    if (TakeLease(keeper, F_RDLCK) == Lease::kRefused) {
        state_ = State::kSome;
        return;
    }
    if (flock(keeper, LOCK_SH | LOCK_NB) != 0 && errno == EWOULDBLOCK) {
        fcntl(keeper, F_SETLEASE, F_UNLCK);
        state_ = State::kSome;
        return;
    }
    // Reading it and renaming it go by name.
    state_ = StillAt(keeper, NarrowUtf8(path)) ? State::kNone : State::kGone;
}

NoWriters::~NoWriters() = default;

Renamed RenameKept(int keeper, const std::wstring& from, const std::wstring& to) {
    if (!StillAt(keeper, NarrowUtf8(from))) return Renamed::kOther;
    return RenameNew(from, to);
}

bool DeleteKept(int keeper, const std::wstring& path) {
    const std::string name = NarrowUtf8(path);
    if (StillAt(keeper, name)) return unlink(name.c_str()) == 0;
    return errno == ENOENT;  // someone else removed or replaced it
}

void CloseKeeper(int keeper) { close(keeper); }

}  // namespace ombra::derived_clip_detail
