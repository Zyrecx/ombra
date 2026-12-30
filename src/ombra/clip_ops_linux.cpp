#include "ombra/clip_ops.h"
#include "ombra/clip_ops_platform.h"

#include "ombra/files.h"
#include "ombra/log.h"
#include "ombra/util.h"

#include <cerrno>
#include <climits>
#include <filesystem>

#include <fcntl.h>
#include <gio/gio.h>
#include <sys/stat.h>
#include <unistd.h>

namespace ombra {

namespace clip_ops_detail {

bool MoveToBin(const std::wstring& path, void*) {
    // Linux would move a file that is still being written.
    const DiskFile unwritten(path, DiskFile::Mode::kRead);
    if (unwritten.problem() == DiskFile::Problem::kInUse) return false;
    GFile*     file  = g_file_new_for_path(NarrowUtf8(path).c_str());
    GError*    error = nullptr;
    const bool moved = g_file_trash(file, nullptr, &error);  // refuses where there is no trash
    if (!moved) Log::Warn("clips: %ls was not moved to the trash: %s", path.c_str(), error ? error->message : "no reason given");
    g_clear_error(&error);
    g_object_unref(file);
    return moved && !LookAtFile(path);
}

std::optional<FileTimes> TimesOf(const std::wstring& path) {
    const auto facts = LookAtFile(path);
    if (!facts) return std::nullopt;
    return FileTimes{0, facts->written_ns};
}

void SetTimes(const std::wstring& path, const FileTimes& times) {
    constexpr int64_t kSecond = 1000000000;
    const int64_t     nanos   = ((times.written % kSecond) + kSecond) % kSecond;  // before 1970 too
    const timespec    t[2]    = {{0, UTIME_OMIT}, {static_cast<time_t>((times.written - nanos) / kSecond), static_cast<long>(nanos)}};
    utimensat(AT_FDCWD, NarrowUtf8(path).c_str(), t, 0);
}

bool NameTooLong(const std::wstring& name, const std::wstring& target, const std::wstring&) {
    return NarrowUtf8(name).size() > NAME_MAX || NarrowUtf8(target).size() >= PATH_MAX;  // both count bytes
}

std::wstring LockPath(const std::wstring& clip) {
    std::error_code             ec;
    const std::filesystem::path given  = NarrowUtf8(clip);
    const std::filesystem::path full   = std::filesystem::absolute(given, ec);
    if (ec) return clip;
    // The folder through its links; not the clip itself, which may be gone while its lock is held.
    const std::filesystem::path folder = std::filesystem::weakly_canonical(full.parent_path(), ec);
    // Case never tells clips apart here: some folders ignore it, and two clips sharing a lock only wait for each other.
    return LowerCase(PathText(ec ? full.lexically_normal() : folder / full.filename()));
}

}  // namespace clip_ops_detail

namespace {

// Locks of the open file, not the process: two in one process see each other, and they end with their holder.
int LockByte(int fd, int command, short type, short* found = nullptr) {
    struct flock lock{};
    lock.l_type   = type;
    lock.l_whence = SEEK_SET;
    lock.l_len    = 1;
    int r;
    do r = fcntl(fd, command, &lock);
    while (r != 0 && errno == EINTR);
    if (found) *found = r == 0 ? lock.l_type : static_cast<short>(F_UNLCK);
    return r;
}

}  // namespace

// Every holder ends up with a read lock. The first gets the write lock before it, so it knows it is alone, and
// turns it into a read lock in one step. The file stays, as NamedLock's does.
ClipBusyLock::ClipBusyLock(const std::wstring& clip) {
    const int fd = open(NarrowUtf8(clip_ops_detail::LockName(clip)).c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    handle_ = reinterpret_cast<void*>(static_cast<intptr_t>(fd));
    if (fd < 0) return;
    alone_ = LockByte(fd, F_OFD_SETLK, F_WRLCK) == 0;
    LockByte(fd, F_OFD_SETLKW, F_RDLCK);  // waits only while another holder is between its two steps
}

ClipBusyLock::~ClipBusyLock() {
    const int fd = static_cast<int>(reinterpret_cast<intptr_t>(handle_));
    if (fd >= 0) close(fd);
}

bool ClipBusy(const std::wstring& clip) {
    const int fd = open(NarrowUtf8(clip_ops_detail::LockName(clip)).c_str(), O_RDWR | O_CLOEXEC);
    if (fd < 0) return false;
    // Asks without locking, or a holder starting now would believe it isn't alone.
    short found = F_UNLCK;
    LockByte(fd, F_OFD_GETLK, F_WRLCK, &found);
    close(fd);
    return found != F_UNLCK;
}

}  // namespace ombra
