#include "support/file_blocks.h"

#include "ombra/files.h"
#include "ombra/util.h"

#include <csignal>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <unistd.h>

namespace ombra::test {

// The largest file this process may write stands in for the full disk.
FullDisk::FullDisk(const std::wstring&, uint64_t from) {
    rlimit limit{};
    if (getrlimit(RLIMIT_FSIZE, &limit) != 0) return;
    std::signal(SIGXFSZ, SIG_IGN);  // else the write ends the process instead of failing
    at_            = limit.rlim_cur;
    limit.rlim_cur = from;
    ok_            = setrlimit(RLIMIT_FSIZE, &limit) == 0;
}

FullDisk::~FullDisk() {
    rlimit limit{};
    if (!ok_ || getrlimit(RLIMIT_FSIZE, &limit) != 0) return;
    limit.rlim_cur = at_;
    setrlimit(RLIMIT_FSIZE, &limit);
}

MappedFile::MappedFile(const std::wstring& path) {
    const auto facts = LookAtFile(path);
    if (!facts || facts->bytes == 0) return;
    const int file = open(NarrowUtf8(path).c_str(), O_RDONLY | O_CLOEXEC);
    if (file < 0) return;
    size_           = static_cast<size_t>(facts->bytes);
    void* const map = mmap(nullptr, size_, PROT_READ, MAP_SHARED, file, 0);
    if (map != MAP_FAILED) view_ = map;
    close(file);
}

MappedFile::~MappedFile() {
    if (view_) munmap(view_, size_);
}

}  // namespace ombra::test
