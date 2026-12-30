#include "ombra/log_platform.h"

#include "ombra/util.h"

#include <windows.h>

#include <cerrno>
#include <clocale>
#include <cstdio>
#include <cwchar>

namespace ombra::log_detail {

FileHandle OpenAppend(const std::wstring& path) {
    // FILE_APPEND_DATA without FILE_WRITE_DATA: every WriteFile goes to the current end of file,
    // atomically against other appenders, so lines from the engine, overlay and toasts never tear
    // (the CRT's "a" mode seeks then writes: not atomic across processes). FILE_SHARE_DELETE lets
    // the engine prune a file another process still holds open.
    return CreateFileW(path.c_str(), FILE_APPEND_DATA | SYNCHRONIZE,
                       FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_ALWAYS,
                       FILE_ATTRIBUTE_NORMAL, nullptr);
}

bool IsOpen(FileHandle file) { return file != OMBRA_NO_LOG_FILE; }

void Close(FileHandle file) { CloseHandle(file); }

bool AppendLine(FileHandle file, std::string_view line) {
    // Unbuffered: this process can be killed at any time, and a logged line must survive it.
    DWORD written = 0;
    return WriteFile(file, line.data(), static_cast<DWORD>(line.size()), &written, nullptr) &&
           written == line.size();
}

LocalTime LocalNow() {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    return {st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds};
}

uint64_t TickMs() { return GetTickCount64(); }

void PauseMs(unsigned ms) { Sleep(ms); }

unsigned long ProcessId() { return GetCurrentProcessId(); }

unsigned long ThreadId() { return GetCurrentThreadId(); }

void NameThisThread(const char* name) {
    wchar_t wide[64];
    if (MultiByteToWideChar(CP_UTF8, 0, name, -1, wide, 64) > 0) SetThreadDescription(GetCurrentThread(), wide);
}

void MakeDir(const std::wstring& path) { CreateDirectoryW(path.c_str(), nullptr); }

std::vector<LogFile> ListLogs(const std::wstring& dir) {
    std::vector<LogFile> files;
    WIN32_FIND_DATAW     fd{};
    HANDLE h = FindFirstFileW((dir + L"\\*.log").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return files;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        files.push_back({fd.cFileName, (static_cast<uint64_t>(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow});
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return files;
}

bool DeleteLog(const std::wstring& path) { return DeleteFileW(path.c_str()) != FALSE; }

bool SameFileName(const std::wstring& a, const std::wstring& b) { return _wcsicmp(a.c_str(), b.c_str()) == 0; }

bool FormatText(char* out, size_t size, const char* fmt, va_list args) {
    // %ls arguments (paths, localized HRESULT messages) are converted with this locale's code page.
    // Under the process default "C" locale anything outside ASCII fails the whole call and the
    // line came out empty. Only LC_CTYPE is UTF-8: numbers keep the "C" decimal point.
    static const _locale_t utf8 = _create_locale(LC_CTYPE, ".UTF-8");
    errno = 0;
    const int n = utf8 ? _vsnprintf_s_l(out, size, _TRUNCATE, fmt, utf8, args)
                       : _vsnprintf_s(out, size, _TRUNCATE, fmt, args);
    return n >= 0 || (out[0] != '\0' && errno != EILSEQ);  // else a conversion failure, not a truncation
}

bool FormatText(char* out, size_t size, const wchar_t* fmt, va_list args) {
    wchar_t wide[4096];
    _vsnwprintf_s(wide, sizeof(wide) / sizeof(wchar_t), _TRUNCATE, fmt, args);
    const std::string text = NarrowUtf8(wide);
    CopyCut(out, size, text);
    return !text.empty() || wide[0] == L'\0';
}

void EchoUnlocked(const char* text, size_t len) {
    _fwrite_nolock(text, 1, len, stdout);
    _fflush_nolock(stdout);
}

}  // namespace ombra::log_detail
