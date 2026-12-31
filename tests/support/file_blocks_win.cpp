#include "support/file_blocks.h"

#include <windows.h>

namespace ombra::test {

namespace {

constexpr DWORD kLockBytes = 1u << 30;

HANDLE OpenShared(const std::wstring& path) {
    return CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                       OPEN_EXISTING, 0, nullptr);
}

OVERLAPPED At(uint64_t offset) {
    OVERLAPPED at{};
    at.Offset     = static_cast<DWORD>(offset);
    at.OffsetHigh = static_cast<DWORD>(offset >> 32);
    return at;
}

}  // namespace

// A lock on the bytes past `from` stands in for the full disk: writes there fail.
FullDisk::FullDisk(const std::wstring& path, uint64_t from) : at_(from) {
    const HANDLE file = OpenShared(path);
    if (file == INVALID_HANDLE_VALUE) return;
    file_         = file;
    OVERLAPPED at = At(from);
    ok_ = LockFileEx(file, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, kLockBytes, 0, &at) != 0;
}

FullDisk::~FullDisk() {
    if (!file_) return;
    OVERLAPPED at = At(at_);
    if (ok_) UnlockFileEx(file_, 0, kLockBytes, 0, &at);
    CloseHandle(file_);
}

MappedFile::MappedFile(const std::wstring& path) {
    const HANDLE file = OpenShared(path);
    if (file == INVALID_HANDLE_VALUE) return;
    const HANDLE map = CreateFileMappingW(file, nullptr, PAGE_READONLY, 0, 0, nullptr);
    if (map) {
        view_ = MapViewOfFile(map, FILE_MAP_READ, 0, 0, 0);  // the view keeps the mapping and the file
        CloseHandle(map);
    }
    CloseHandle(file);
}

MappedFile::~MappedFile() {
    if (view_) UnmapViewOfFile(view_);
}

}  // namespace ombra::test
