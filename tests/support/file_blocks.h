// What gets in the way of a file being written, for tests: a full disk, and another program's hold.
#pragma once

#include <cstdint>
#include <string>

namespace ombra::test {

// While it lives, `path` can't be written at or past `from`, as on a disk with no more room. On Linux
// that goes for every file of this process and the programs it starts.
class FullDisk {
public:
    FullDisk(const std::wstring& path, uint64_t from);
    ~FullDisk();
    FullDisk(const FullDisk&) = delete;
    FullDisk& operator=(const FullDisk&) = delete;
    bool ok() const { return ok_; }

private:
    void*    file_ = nullptr;  // Windows: the handle with the lock
    uint64_t at_   = 0;        // Windows: where the lock starts; Linux: the limit there was
    bool     ok_   = false;
};

// While it lives, `path` is mapped into memory: on Windows it can't be cut shorter then.
class MappedFile {
public:
    explicit MappedFile(const std::wstring& path);
    ~MappedFile();
    MappedFile(const MappedFile&) = delete;
    MappedFile& operator=(const MappedFile&) = delete;
    bool ok() const { return view_ != nullptr; }

private:
    void*  view_ = nullptr;
    size_t size_ = 0;
};

}  // namespace ombra::test
