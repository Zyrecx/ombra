#include "ombra/derived_clip.h"
#include "ombra/derived_clip_platform.h"

#include "ombra/log.h"

#include <windows.h>

#include <cstring>
#include <utility>
#include <vector>

namespace ombra::derived_clip_detail {

namespace {

constexpr DWORD kShareAll = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;

// "\\?\C:\x" -> "C:\x", "\\?\UNC\server\x" -> "\\server\x": the form the user knows.
std::wstring DisplayPath(std::wstring p) {
    if (p.rfind(L"\\\\?\\UNC\\", 0) == 0) return L"\\" + p.substr(7);
    if (p.rfind(L"\\\\?\\", 0) == 0) return p.substr(4);
    return p;
}

bool MarkForDelete(HANDLE h) {
    FILE_DISPOSITION_INFO del{TRUE};
    return SetFileInformationByHandle(h, FileDispositionInfo, &del, sizeof(del)) != 0;
}

}  // namespace

std::wstring FinalPath(const std::wstring& path, bool folder) {
    if (path.empty()) return {};
    const HANDLE h = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, kShareAll, nullptr, OPEN_EXISTING,
                                 FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE) return {};
    std::wstring               out;
    BY_HANDLE_FILE_INFORMATION info{};
    if (GetFileInformationByHandle(h, &info) && ((info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) == folder) {
        std::vector<wchar_t> buf(MAX_PATH);
        for (;;) {
            const DWORD n = GetFinalPathNameByHandleW(h, buf.data(), static_cast<DWORD>(buf.size()),
                                                      FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
            if (n == 0) break;
            if (n < buf.size()) {
                out.assign(buf.data(), n);
                break;
            }
            buf.resize(n + 1);
        }
    }
    CloseHandle(h);
    return DisplayPath(std::move(out));
}

bool NameTaken(const std::wstring& path) { return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES; }

void SweepLeftovers(const std::wstring& dir) {
    WIN32_FIND_DATAW fd{};
    const HANDLE     find = FindFirstFileW((dir + L"*" + kDerivedClipPartExt).c_str(), &fd);
    if (find == INVALID_HANDLE_VALUE) return;
    do {
        if (fd.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) continue;
        const std::wstring path = dir + fd.cFileName;
        // No sharing: a run still writing it (or holding it) refuses this open.
        const HANDLE h = CreateFileW(path.c_str(), DELETE, 0, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (h == INVALID_HANDLE_VALUE) continue;
        if (MarkForDelete(h)) Log::Info("derived clip: removed the leftover %ls", path.c_str());
        CloseHandle(h);
    } while (FindNextFileW(find, &fd));
    FindClose(find);
}

Made MakeFile(const std::wstring& path, HANDLE& writer, HANDLE& keeper) {
    const HANDLE created = CreateFileW(path.c_str(), FILE_GENERIC_READ | FILE_GENERIC_WRITE | DELETE, kShareAll, nullptr,
                                       CREATE_NEW, FILE_ATTRIBUTE_HIDDEN, nullptr);
    if (created == INVALID_HANDLE_VALUE) return GetLastError() == ERROR_FILE_EXISTS ? Made::kTaken : Made::kOther;
    // Its own open (not `created`'s), without write access: NoWriters must not trip over Ombra's own handle.
    const HANDLE held = ReOpenFile(created, DELETE | FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES, kShareAll, 0);
    // Data only: no attributes (it stays hidden), extended attributes, delete or permissions.
    constexpr DWORD kWriterAccess = FILE_READ_DATA | FILE_WRITE_DATA | FILE_APPEND_DATA | FILE_READ_ATTRIBUTES |
                                    FILE_READ_EA | READ_CONTROL | SYNCHRONIZE;
    HANDLE given = nullptr;
    if (held == INVALID_HANDLE_VALUE ||
        !DuplicateHandle(GetCurrentProcess(), created, GetCurrentProcess(), &given, kWriterAccess, FALSE, 0)) {
        const DWORD e = GetLastError();
        MarkForDelete(created);
        CloseHandle(created);
        if (held != INVALID_HANDLE_VALUE) CloseHandle(held);
        SetLastError(e);
        return Made::kOther;
    }
    CloseHandle(created);
    writer = given;
    keeper = held;
    return Made::kDone;
}

// Shares no writing: refused while any handle with write access is open.
NoWriters::NoWriters(const std::wstring& path, HANDLE) {
    const HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        state_ = GetLastError() == ERROR_SHARING_VIOLATION ? State::kSome : State::kGone;
        return;
    }
    hold_  = h;
    state_ = State::kNone;
}

NoWriters::~NoWriters() {
    if (hold_) CloseHandle(hold_);
}

Renamed RenameKept(HANDLE keeper, const std::wstring&, const std::wstring& to) {
    FILE_BASIC_INFO basic{};
    if (GetFileInformationByHandleEx(keeper, FileBasicInfo, &basic, sizeof(basic)) &&
        (basic.FileAttributes & FILE_ATTRIBUTE_HIDDEN)) {
        basic.FileAttributes &= ~static_cast<DWORD>(FILE_ATTRIBUTE_HIDDEN);
        if (basic.FileAttributes == 0) basic.FileAttributes = FILE_ATTRIBUTE_NORMAL;
        basic.CreationTime.QuadPart = basic.LastAccessTime.QuadPart = basic.LastWriteTime.QuadPart =
            basic.ChangeTime.QuadPart = 0;  // unchanged
        SetFileInformationByHandle(keeper, FileBasicInfo, &basic, sizeof(basic));
    }
    std::vector<BYTE> buf(sizeof(FILE_RENAME_INFO) + to.size() * sizeof(wchar_t));
    auto*             rename = reinterpret_cast<FILE_RENAME_INFO*>(buf.data());
    rename->ReplaceIfExists  = FALSE;
    rename->FileNameLength   = static_cast<DWORD>(to.size() * sizeof(wchar_t));
    std::memcpy(rename->FileName, to.c_str(), rename->FileNameLength);
    if (SetFileInformationByHandle(keeper, FileRenameInfo, rename, static_cast<DWORD>(buf.size()))) return Renamed::kDone;
    const DWORD e = GetLastError();
    return e == ERROR_ALREADY_EXISTS || e == ERROR_FILE_EXISTS ? Renamed::kTaken : Renamed::kOther;
}

bool DeleteKept(HANDLE keeper, const std::wstring&) { return MarkForDelete(keeper); }

void CloseKeeper(HANDLE keeper) { CloseHandle(keeper); }

}  // namespace ombra::derived_clip_detail
