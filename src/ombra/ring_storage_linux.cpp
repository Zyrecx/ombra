// The ring's storage on Linux: private pages, and a file that is read and written, never mapped: a mapped page
// whose disk is gone or full raises SIGBUS, where pread and pwrite return an error.
#include "ombra/ring.h"

#include "ombra/util.h"

#include <algorithm>
#include <cerrno>
#include <cstring>

#include <fcntl.h>
#include <linux/fs.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace ombra {

uint8_t* RamArena::Reserve(size_t bytes) {
    void* const base = mmap(nullptr, bytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    return base == MAP_FAILED ? nullptr : static_cast<uint8_t*>(base);
}

// Refused only under a strict overcommit policy or an address-space limit; otherwise pages come as they are written.
bool RamArena::CommitPages(uint8_t* at, size_t bytes) { return mprotect(at, bytes, PROT_READ | PROT_WRITE) == 0; }

// A fresh reservation over the old pages: frees them and their share of the commit limit, which
// MADV_DONTNEED alone would keep.
void RamArena::DecommitPages(uint8_t* at, size_t bytes) {
    if (mmap(at, bytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0) == MAP_FAILED)
        madvise(at, bytes, MADV_DONTNEED);
}

void RamArena::Unreserve(uint8_t* base, size_t bytes) { munmap(base, bytes); }

namespace {

// Loops over short counts and EINTR.
bool WriteAll(int fd, const uint8_t* data, size_t size, size_t offset) {
    while (size > 0) {
        const ssize_t n = pwrite(fd, data, size, static_cast<off_t>(offset));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        data += n;
        size -= static_cast<size_t>(n);
        offset += static_cast<size_t>(n);
    }
    return true;
}

bool ReadAll(int fd, uint8_t* to, size_t size, size_t offset) {
    while (size > 0) {
        const ssize_t n = pread(fd, to, size, static_cast<off_t>(offset));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        to += n;
        size -= static_cast<size_t>(n);
        offset += static_cast<size_t>(n);
    }
    return true;
}

// No fsync: nobody reads the buffer after this process, and the page cache takes the writes.
// TODO: write from a thread of its own. Measured on btrfs at 60 fps: 0.1 ms a frame, but once or twice in 45 s
// a write waits 40 to 100 ms, and the pacer with it.
class FileArena final : public IRingArena {
public:
    FileArena() = default;
    FileArena(const FileArena&) = delete;
    FileArena& operator=(const FileArena&) = delete;
    ~FileArena() override {
        if (fd_ >= 0) close(fd_);
    }

    // Null, or the call that failed, with errno set.
    const char* Open(const std::wstring& file_path, size_t physical_bytes) {
        size_ = physical_bytes;
        fd_   = open(NarrowUtf8(file_path).c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
        if (fd_ < 0) return "open";
        // Emptied only once it is ours: another instance may be recording into it.
        if (flock(fd_, LOCK_EX | LOCK_NB) != 0) return "locking the file";
        owned_ = true;
        if (ftruncate(fd_, 0) != 0) return "emptying the file";
        // A file from before keeps its mode. Refused where the file system has no modes: nothing to set there.
        (void)!fchmod(fd_, 0600);
        // btrfs would write every lap to new blocks: fragments, and a full disk despite the space taken
        // below. Only an empty file can be told so, and not one that inherits compression; other file
        // systems refuse, and need nothing.
        int flags = 0;
        if (ioctl(fd_, FS_IOC_GETFLAGS, &flags) == 0) {
            if (flags & FS_COMPR_FL) {  // on its own first: btrfs refuses both changes in one call
                flags &= ~FS_COMPR_FL;
                ioctl(fd_, FS_IOC_SETFLAGS, &flags);
            }
            flags |= FS_NOCOW_FL;
            ioctl(fd_, FS_IOC_SETFLAGS, &flags);
        }
        // The space is taken now, so a disk that fills up later can't stop the buffer. Where that isn't
        // supported the file starts sparse, and a full disk is found by Write.
        int taken;
        do taken = fallocate(fd_, 0, 0, static_cast<off_t>(physical_bytes));
        while (taken != 0 && errno == EINTR);
        if (taken == 0) return nullptr;
        if (errno != EOPNOTSUPP && errno != ENOSYS) return "fallocate";
        return ftruncate(fd_, static_cast<off_t>(physical_bytes)) == 0 ? nullptr : "ftruncate";
    }

    // Open got as far as holding the file, so it is this ring's to remove.
    bool Owned() const { return owned_; }

    bool Write(size_t offset, const uint8_t* data, size_t size) override {
        const size_t first_chunk = (std::min)(size, size_ - offset);
        return WriteAll(fd_, data, first_chunk, offset) && WriteAll(fd_, data + first_chunk, size - first_chunk, 0);
    }
    bool ReadInto(size_t offset, size_t length, std::vector<uint8_t>& out) const override {
        out.resize(length);
        const size_t first_chunk = (std::min)(length, size_ - offset);
        return ReadAll(fd_, out.data(), first_chunk, offset) &&
               ReadAll(fd_, out.data() + first_chunk, length - first_chunk, 0);
    }
    size_t Size() const override { return size_; }

private:
    int    fd_    = -1;
    bool   owned_ = false;
    size_t size_  = 0;
};

}  // namespace

std::unique_ptr<IRingArena> CreateFileArena(const std::wstring& file_path, size_t physical_bytes,
                                            std::string* error) {
    auto fail = [&](const char* what, int code) {
        if (error) *error = std::string(what) + " failed, " + std::strerror(code);
        return nullptr;
    };
    OsError folder_error = 0;
    if (!EnsureParentDir(file_path, &folder_error)) return fail("creating the folder", folder_error);
    auto arena = std::make_unique<FileArena>();
    if (const char* failed = arena->Open(file_path, physical_bytes)) {
        const int code = errno;
        // A full disk may have given part of the space: hand it back.
        if (arena->Owned()) unlink(NarrowUtf8(file_path).c_str());
        return fail(failed, code);
    }
    return arena;
}

}  // namespace ombra
