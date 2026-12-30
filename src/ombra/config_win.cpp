#include "ombra/config_platform.h"

#include "ombra/util.h"

#include <windows.h>

#include <filesystem>
#include <fstream>

namespace ombra::config_detail {

namespace {
// Someone else has the file open for a moment (a toast starting, a virus scanner).
bool HeldByAnother(DWORD error) { return error == ERROR_ACCESS_DENIED || error == ERROR_SHARING_VIOLATION; }
constexpr int   kHeldTries  = 20;
constexpr DWORD kHeldWaitMs = 25;
}  // namespace

std::wstring ExpandVariables(const std::wstring& path) {
    wchar_t     buf[MAX_PATH];
    const DWORD n = ExpandEnvironmentStringsW(path.c_str(), buf, MAX_PATH);
    return n > 0 && n < MAX_PATH ? std::wstring(buf) : path;
}

bool SameFolderName(const std::wstring& a, const std::wstring& b) { return SameIgnoringCase(a, b); }

ConfigRead ReadWholeFile(const std::wstring& path, std::string& text) {
    HANDLE file = INVALID_HANDLE_VALUE;
    for (int tries = 1;; ++tries) {
        file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file != INVALID_HANDLE_VALUE) break;
        const DWORD error = GetLastError();
        if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND) return ConfigRead::kMissing;
        if (tries >= kHeldTries || !HeldByAnother(error)) return ConfigRead::kUnreadable;
        Sleep(kHeldWaitMs);
    }
    text.clear();
    char  buf[16 * 1024];
    DWORD got = 0;
    BOOL  ok  = FALSE;
    while ((ok = ReadFile(file, buf, sizeof(buf), &got, nullptr)) && got) text.append(buf, got);
    CloseHandle(file);
    return ok ? ConfigRead::kRead : ConfigRead::kUnreadable;
}

bool ReplaceWholeFile(const std::wstring& path, const std::string& text) {
    const std::wstring tmp = path + L".tmp";
    {
        std::ofstream f(std::filesystem::path{tmp},std::ios::binary | std::ios::trunc);
        if (!f) return false;
        f.write(text.data(), static_cast<std::streamsize>(text.size()));
        // Closed by hand: a full disk can fail only the last flush, which a destructor would swallow
        // and the rename below would then put a truncated file in place of the good one.
        f.close();
        if (!f) {
            DeleteFileW(tmp.c_str());
            return false;
        }
    }
    const DWORD attributes = GetFileAttributesW(path.c_str());
    const bool  read_only  = attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_READONLY);
    // A file someone is reading can't be replaced: they are done in milliseconds.
    for (int tries = 1; !MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH); ++tries) {
        if (tries < kHeldTries && !read_only && HeldByAnother(GetLastError())) {
            Sleep(kHeldWaitMs);
            continue;
        }
        DeleteFileW(tmp.c_str());  // best-effort; a stray .tmp left behind is harmless either way
        return false;
    }
    return true;
}

}  // namespace ombra::config_detail
