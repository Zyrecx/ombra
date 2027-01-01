#include "ombra/derived_clip.h"

#include "ombra/clip_file.h"
#include "ombra/log.h"
#include "ombra/save.h"

#include <windows.h>

#include <atomic>
#include <cstring>
#include <filesystem>
#include <utility>
#include <vector>

namespace ombra {

namespace {

namespace fs = std::filesystem;

constexpr DWORD kShareAll = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;

// `path` with every link resolved ("\\?\C:\...", "\\?\UNC\..."), or empty when it can't be
// opened or isn't a file (`dir` false) or folder (`dir` true).
std::wstring FinalPath(const std::wstring& path, bool dir) {
    if (path.empty()) return {};
    const HANDLE h = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, kShareAll, nullptr, OPEN_EXISTING,
                                 FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE) return {};
    std::wstring               out;
    BY_HANDLE_FILE_INFORMATION info{};
    if (GetFileInformationByHandle(h, &info) && ((info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) == dir) {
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
    return out;
}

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

// Temporary files of earlier runs in `dir` that nobody holds open: an engine that ended mid-run.
void SweepLeftovers(const std::wstring& dir) {
    WIN32_FIND_DATAW fd{};
    const HANDLE     find = FindFirstFileW((dir + L"\\*" + kDerivedClipPartExt).c_str(), &fd);
    if (find == INVALID_HANDLE_VALUE) return;
    do {
        if (fd.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) continue;
        const std::wstring path = dir + L"\\" + fd.cFileName;
        // No sharing: a run still writing it (or holding it) refuses this open.
        const HANDLE h = CreateFileW(path.c_str(), DELETE, 0, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (h == INVALID_HANDLE_VALUE) continue;
        if (MarkForDelete(h)) Log::Info("derived clip: removed the leftover %ls", path.c_str());
        CloseHandle(h);
    } while (FindNextFileW(find, &fd));
    FindClose(find);
}

}  // namespace

std::wstring ClipInsideRoot(const std::wstring& clip, const std::wstring& root) {
    const std::wstring file = FinalPath(clip, false);
    std::wstring       dir  = FinalPath(root, true);
    if (file.empty() || dir.empty()) return {};
    if (dir.back() != L'\\') dir += L'\\';
    if (file.size() <= dir.size() ||
        CompareStringOrdinal(file.c_str(), static_cast<int>(dir.size()), dir.c_str(), static_cast<int>(dir.size()), TRUE) !=
            CSTR_EQUAL)
        return {};
    return DisplayPath(file);
}

std::wstring DerivedClipPath(const std::wstring& src, const std::wstring& label) {
    const fs::path p(src);
    for (int n = 1; n < 1000; ++n) {
        const std::wstring suffix = n == 1 ? L" (" + label + L")" : L" (" + label + L" " + std::to_wstring(n) + L")";
        const fs::path     candidate = p.parent_path() / (p.stem().wstring() + suffix + L".mp4");
        if (GetFileAttributesW(candidate.c_str()) == INVALID_FILE_ATTRIBUTES) return candidate.wstring();
    }
    return {};
}

bool DerivedClip::Begin(const std::wstring& src, const std::wstring& label, HANDLE& writer, std::string& error) {
    writer = nullptr;
    if (Started()) {
        error = "a clip is already being written";
        return false;
    }
    const fs::path   p(src);
    const std::wstring dir = p.parent_path().wstring();
    WIN32_FILE_ATTRIBUTE_DATA src_info{};
    if (label.empty() || !GetFileAttributesExW(src.c_str(), GetFileExInfoStandard, &src_info)) {
        error = "the clip can't be found";
        return false;
    }
    // A floor, not a bound: the new clip may be larger than its source.
    const uint64_t src_bytes = (uint64_t{src_info.nFileSizeHigh} << 32) | src_info.nFileSizeLow;
    ULARGE_INTEGER free_bytes{};
    if (GetDiskFreeSpaceExW(dir.c_str(), &free_bytes, nullptr, nullptr) && free_bytes.QuadPart < ClipRoomNeeded(src_bytes)) {
        error = "there isn't enough free space beside the clip";
        return false;
    }
    SweepLeftovers(dir);

    static std::atomic<uint32_t> serial{0};
    HANDLE                       created = INVALID_HANDLE_VALUE;
    for (int attempt = 0; attempt < 8 && created == INVALID_HANDLE_VALUE; ++attempt) {
        temp_ = dir + L"\\." + p.stem().wstring() + L" (" + label + L") " + std::to_wstring(GetCurrentProcessId()) +
                L"-" + std::to_wstring(serial.fetch_add(1)) + kDerivedClipPartExt;
        created = CreateFileW(temp_.c_str(), FILE_GENERIC_READ | FILE_GENERIC_WRITE | DELETE, kShareAll, nullptr,
                              CREATE_NEW, FILE_ATTRIBUTE_HIDDEN, nullptr);
        if (created == INVALID_HANDLE_VALUE && GetLastError() != ERROR_FILE_EXISTS) break;
    }
    if (created == INVALID_HANDLE_VALUE) {
        Log::Warn("derived clip: couldn't create %ls (%lu)", temp_.c_str(), GetLastError());
        error = "couldn't create a file beside the clip";
        temp_.clear();
        return false;
    }
    // Its own open (not `created`'s), without write access: Finish's check that nobody writes the
    // file any more must not trip over Ombra's own handle.
    const HANDLE keeper = ReOpenFile(created, DELETE | FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES, kShareAll, 0);
    // Data only: no attributes (it stays hidden), extended attributes, delete or permissions.
    constexpr DWORD kWriterAccess = FILE_READ_DATA | FILE_WRITE_DATA | FILE_APPEND_DATA | FILE_READ_ATTRIBUTES |
                                    FILE_READ_EA | READ_CONTROL | SYNCHRONIZE;
    const bool dup = keeper != INVALID_HANDLE_VALUE &&
                     DuplicateHandle(GetCurrentProcess(), created, GetCurrentProcess(), &writer, kWriterAccess, FALSE, 0);
    if (!dup) {
        Log::Warn("derived clip: couldn't hold %ls (%lu)", temp_.c_str(), GetLastError());
        MarkForDelete(created);
        CloseHandle(created);
        if (keeper != INVALID_HANDLE_VALUE) CloseHandle(keeper);
        writer = nullptr;
        temp_.clear();
        error = "couldn't create a file beside the clip";
        return false;
    }
    CloseHandle(created);
    keeper_ = keeper;
    src_    = src;
    label_  = label;
    Log::Info("derived clip: writing %ls", temp_.c_str());
    return true;
}

DerivedClip::Result DerivedClip::Finish(std::wstring& path, std::string& error) {
    if (!Started()) {
        error = "no clip is being written";
        return Result::kFailed;
    }
    // Shares no writing: refused while any handle with write access is open, and keeps new ones
    // out until the rename is done.
    const HANDLE check = CreateFileW(temp_.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr,
                                     OPEN_EXISTING, 0, nullptr);
    if (check == INVALID_HANDLE_VALUE) {
        const DWORD e = GetLastError();
        if (e == ERROR_SHARING_VIOLATION) {
            error = "close the file before finishing it";
            return Result::kStillOpen;
        }
        Log::Warn("derived clip: couldn't reopen %ls (%lu)", temp_.c_str(), e);
        error = "the new clip's file is gone";
        Abandon();
        return Result::kFailed;
    }
    struct CloseCheck {
        HANDLE h;
        ~CloseCheck() { CloseHandle(h); }
    } close_check{check};

    ClipInfo    info;
    std::string why;
    if (!ReadClipInfo(temp_, info, &why)) {
        Log::Info("derived clip: %ls isn't a clip (%s)", temp_.c_str(), why.c_str());
        error = "the file isn't a clip Ombra can read: " + why;
        Abandon();
        return Result::kNotAClip;
    }

    FILE_BASIC_INFO basic{};
    if (GetFileInformationByHandleEx(keeper_, FileBasicInfo, &basic, sizeof(basic))) {
        basic.FileAttributes &= ~static_cast<DWORD>(FILE_ATTRIBUTE_HIDDEN);
        if (basic.FileAttributes == 0) basic.FileAttributes = FILE_ATTRIBUTE_NORMAL;
        basic.CreationTime.QuadPart = basic.LastAccessTime.QuadPart = basic.LastWriteTime.QuadPart =
            basic.ChangeTime.QuadPart = 0;  // unchanged
        SetFileInformationByHandle(keeper_, FileBasicInfo, &basic, sizeof(basic));
    }
    // A name taken between the pick and the rename picks again.
    for (int attempt = 0; attempt < 4; ++attempt) {
        const std::wstring dst = DerivedClipPath(src_, label_);
        if (dst.empty()) break;
        std::vector<BYTE> buf(sizeof(FILE_RENAME_INFO) + dst.size() * sizeof(wchar_t));
        auto*             rename = reinterpret_cast<FILE_RENAME_INFO*>(buf.data());
        rename->ReplaceIfExists  = FALSE;
        rename->FileNameLength   = static_cast<DWORD>(dst.size() * sizeof(wchar_t));
        std::memcpy(rename->FileName, dst.c_str(), rename->FileNameLength);
        if (SetFileInformationByHandle(keeper_, FileRenameInfo, rename, static_cast<DWORD>(buf.size()))) {
            CloseHandle(std::exchange(keeper_, nullptr));
            Log::Info("derived clip: %ls", dst.c_str());
            temp_.clear();
            path = dst;
            return Result::kDone;
        }
        const DWORD e = GetLastError();
        if (e != ERROR_ALREADY_EXISTS && e != ERROR_FILE_EXISTS) {
            Log::Warn("derived clip: couldn't rename %ls to %ls (%lu)", temp_.c_str(), dst.c_str(), e);
            break;
        }
    }
    error = "couldn't name the new clip";
    Abandon();
    return Result::kFailed;
}

void DerivedClip::Abandon() {
    if (!Started()) return;
    if (!MarkForDelete(keeper_)) Log::Warn("derived clip: couldn't delete %ls (%lu)", temp_.c_str(), GetLastError());
    CloseHandle(std::exchange(keeper_, nullptr));
    temp_.clear();
}

}  // namespace ombra
