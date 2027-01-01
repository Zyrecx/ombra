#include "ombra/files.h"

#include "ombra/util.h"

#include <windows.h>

#include <algorithm>
#include <limits>

namespace ombra {

namespace {
constexpr int64_t kTicksTo1970 = 116444736000000000;  // of 100 ns, from 1601
}

std::wstring PathText(const std::filesystem::path& path) { return path.wstring(); }

std::optional<FileFacts> LookAtFile(const std::wstring& path) {
    WIN32_FILE_ATTRIBUTE_DATA a{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &a)) return std::nullopt;
    const int64_t ticks = static_cast<int64_t>((uint64_t{a.ftLastWriteTime.dwHighDateTime} << 32) | a.ftLastWriteTime.dwLowDateTime);
    // A file without a time says 1601, which doesn't fit in nanoseconds: the oldest time that does.
    constexpr int64_t kMost = (std::numeric_limits<int64_t>::max)() / 100;
    return FileFacts{(uint64_t{a.nFileSizeHigh} << 32) | a.nFileSizeLow, std::clamp(ticks - kTicksTo1970, -kMost, kMost) * 100,
                     (a.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0};
}

bool SamePath(const std::wstring& a, const std::wstring& b) { return SameIgnoringCase(a, b); }

bool NamesSameFile(const std::wstring& a, const std::wstring& b) { return SamePath(a, b); }

std::wstring FitFileName(std::wstring name, size_t spare) {
    const size_t room = 255 - (std::min)(spare, size_t{255});
    if (name.size() <= room) return name;
    name.resize(room);
    if (!name.empty() && IS_HIGH_SURROGATE(name.back())) name.pop_back();
    return name;
}

size_t FileNameLength(const std::wstring& name) { return name.size(); }

int LastFileError() { return static_cast<int>(GetLastError()); }

bool RemoveFile(const std::wstring& path) { return DeleteFileW(path.c_str()) != 0; }

bool RenameOver(const std::wstring& from, const std::wstring& to, bool to_disk) {
    return MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING | (to_disk ? MOVEFILE_WRITE_THROUGH : 0)) != 0;
}

Renamed RenameNew(const std::wstring& from, const std::wstring& to, bool to_disk) {
    if (MoveFileExW(from.c_str(), to.c_str(), to_disk ? MOVEFILE_WRITE_THROUGH : 0)) return Renamed::kDone;
    const DWORD e = GetLastError();
    return e == ERROR_ALREADY_EXISTS || e == ERROR_FILE_EXISTS       ? Renamed::kTaken
         : e == ERROR_SHARING_VIOLATION || e == ERROR_ACCESS_DENIED ? Renamed::kInUse
                                                                    : Renamed::kOther;
}

FolderMade MakeNewFolder(const std::wstring& path) {
    if (CreateDirectoryW(path.c_str(), nullptr)) return FolderMade::kDone;
    return GetLastError() == ERROR_ALREADY_EXISTS ? FolderMade::kTaken : FolderMade::kOther;
}

bool RemoveEmptyFolder(const std::wstring& path) { return RemoveDirectoryW(path.c_str()) != 0; }

std::optional<uint64_t> FreeBytesAt(const std::wstring& folder) {
    std::wstring dir = folder.empty() ? L"." : folder;
    if (dir.back() != L'\\' && dir.back() != L'/') dir += L'\\';  // a share's root needs it
    ULARGE_INTEGER free_now{};
    if (!GetDiskFreeSpaceExW(dir.c_str(), &free_now, nullptr, nullptr)) return std::nullopt;
    return free_now.QuadPart;
}

DiskFile::DiskFile(const std::wstring& path, Mode mode) {
    const bool  makes  = mode == Mode::kCreate || mode == Mode::kNew;
    const DWORD access = mode == Mode::kRead ? GENERIC_READ : makes ? GENERIC_WRITE : GENERIC_READ | GENERIC_WRITE;
    const DWORD share  = mode == Mode::kRead ? FILE_SHARE_READ | FILE_SHARE_DELETE : makes ? FILE_SHARE_READ : 0;
    const DWORD how    = mode == Mode::kCreate ? CREATE_ALWAYS : mode == Mode::kNew ? CREATE_NEW : OPEN_EXISTING;
    handle_ = CreateFileW(path.c_str(), access, share, nullptr, how,
                          mode == Mode::kUpdate ? FILE_ATTRIBUTE_NORMAL : FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (IsOpen()) return;
    const DWORD e = GetLastError();
    problem_ = e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND       ? Problem::kMissing
             : e == ERROR_SHARING_VIOLATION || e == ERROR_LOCK_VIOLATION ? Problem::kInUse
             : e == ERROR_FILE_EXISTS                                    ? Problem::kTaken
                                                                         : Problem::kOther;
}

DiskFile::DiskFile(void* handle) : handle_(handle ? handle : INVALID_HANDLE_VALUE), borrowed_(true) {
    if (!IsOpen()) problem_ = Problem::kOther;
}

DiskFile::~DiskFile() { Close(); }

bool DiskFile::IsOpen() const { return handle_ != INVALID_HANDLE_VALUE; }

void DiskFile::Close() {
    if (IsOpen() && !borrowed_) CloseHandle(handle_);
    handle_ = INVALID_HANDLE_VALUE;
}

std::optional<uint64_t> DiskFile::Size() const {
    LARGE_INTEGER s{};
    if (!GetFileSizeEx(handle_, &s)) return std::nullopt;
    return static_cast<uint64_t>(s.QuadPart);
}

bool DiskFile::ReadAt(uint64_t offset, void* to, size_t size) const {
    uint8_t* out = static_cast<uint8_t*>(to);
    while (size > 0) {
        OVERLAPPED ov{};
        ov.Offset        = static_cast<DWORD>(offset);
        ov.OffsetHigh    = static_cast<DWORD>(offset >> 32);
        const DWORD want = static_cast<DWORD>((std::min)(size, size_t{1} << 30));
        DWORD       got  = 0;
        if (!ReadFile(handle_, out, want, &got, &ov) || got == 0) return false;
        out += got;
        offset += got;
        size -= got;
    }
    return true;
}

bool DiskFile::SeekTo(uint64_t offset) {
    LARGE_INTEGER li;
    li.QuadPart = static_cast<LONGLONG>(offset);
    return SetFilePointerEx(handle_, li, nullptr, FILE_BEGIN) != 0;
}

bool DiskFile::Write(const void* from, size_t size) {
    const uint8_t* p = static_cast<const uint8_t*>(from);
    while (size > 0) {
        const DWORD chunk = static_cast<DWORD>((std::min)(size, size_t{1} << 30));
        DWORD       wrote = 0;
        if (!WriteFile(handle_, p, chunk, &wrote, nullptr) || wrote == 0) return false;
        p += wrote;
        size -= wrote;
    }
    return true;
}

bool DiskFile::CutTo(uint64_t size) { return SeekTo(size) && SetEndOfFile(handle_); }

bool DiskFile::Sync() { return FlushFileBuffers(handle_) != 0; }

NamedLock::NamedLock(const std::wstring& name, int wait_ms) : handle_(CreateMutexW(nullptr, FALSE, name.c_str())) {
    if (!handle_) return;
    const DWORD r = WaitForSingleObject(handle_, static_cast<DWORD>(wait_ms));
    held_ = r == WAIT_OBJECT_0 || r == WAIT_ABANDONED;  // abandoned: its holder died
}

NamedLock::~NamedLock() {
    if (held_) ReleaseMutex(handle_);
    if (handle_) CloseHandle(handle_);
}

}  // namespace ombra
