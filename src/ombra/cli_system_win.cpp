#include "ombra/cli_system.h"

#include "ombra/brand.h"

#include <windows.h>

#include <atomic>

namespace ombra::cli {

namespace {

std::wstring      g_last_words;  // set before the handler is, and left alone while it may run
std::atomic<bool> g_pressed{false};

bool IsCtrlC(DWORD event) { return event == CTRL_C_EVENT || event == CTRL_BREAK_EVENT; }

BOOL WINAPI SayLastWords(DWORD event) {
    if (IsCtrlC(event)) Emit(Stream::kErr, g_last_words);
    return FALSE;  // the default handler ends the process
}

BOOL WINAPI NotePressed(DWORD event) {
    if (!IsCtrlC(event)) return FALSE;
    g_pressed = true;
    return TRUE;
}

}  // namespace

std::string Utf8(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

std::wstring Wide(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

// A console gets UTF-16 (any character shows). Redirected output (`$p = ombra clip`, a .bat's
// `for /f`) is in the console's output code page, which is what PowerShell and cmd decode it
// with; with no console at all, UTF-8. --json output is ASCII, so it reads the same everywhere.
// A character that code page lacks (a CJK folder name under code page 437) can't reach the caller
// intact in any encoding it would decode; stderr then says so and names the ways out.
void Emit(Stream to, const std::wstring& text) {
    const HANDLE h = GetStdHandle(to == Stream::kOut ? STD_OUTPUT_HANDLE : STD_ERROR_HANDLE);
    if (!h || h == INVALID_HANDLE_VALUE) return;
    DWORD mode = 0, written = 0;
    if (GetConsoleMode(h, &mode)) {
        WriteConsoleW(h, text.data(), static_cast<DWORD>(text.size()), &written, nullptr);
        return;
    }
    UINT cp = GetConsoleOutputCP();
    if (cp == 0) cp = CP_UTF8;
    const int n = WideCharToMultiByte(cp, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    std::string bytes(static_cast<size_t>(n), '\0');
    BOOL lost = FALSE;
    // UTF-8 (and UTF-7) take no lost-character flag, and lose nothing.
    BOOL* lost_flag = (cp == CP_UTF8 || cp == CP_UTF7) ? nullptr : &lost;
    WideCharToMultiByte(cp, 0, text.data(), static_cast<int>(text.size()), bytes.data(), n, nullptr, lost_flag);
    WriteFile(h, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr);
    static bool warned = false;
    if (lost && to == Stream::kOut && !warned) {
        warned = true;
        Emit(Stream::kErr, L"" OMBRA_CLI_NAME ": this output has characters code page " + std::to_wstring(cp) +
                                   L" can't show (printed as ?): use --json, or run chcp 65001 first\n");
    }
}

std::tm LocalNow() {
    SYSTEMTIME now{};
    GetLocalTime(&now);  // not localtime_s, which a TZ variable changes (util_win.cpp)
    std::tm local{};
    local.tm_year = now.wYear - 1900;
    local.tm_mon  = now.wMonth - 1;
    local.tm_mday = now.wDay;
    local.tm_hour = now.wHour;
    local.tm_min  = now.wMinute;
    local.tm_sec  = now.wSecond;
    return local;
}

std::wstring FullPath(const std::wstring& path) {
    const DWORD n = GetFullPathNameW(path.c_str(), 0, nullptr, nullptr);
    if (n == 0) return path;
    std::wstring out(n, L'\0');
    const DWORD m = GetFullPathNameW(path.c_str(), n, out.data(), nullptr);
    out.resize(m < n ? m : 0);
    return out.empty() ? path : out;
}

OnCtrlC::OnCtrlC(const std::wstring& last_words) {
    g_last_words = last_words;
    SetConsoleCtrlHandler(SayLastWords, TRUE);
}
OnCtrlC::OnCtrlC() {
    g_pressed = false;
    SetConsoleCtrlHandler(NotePressed, TRUE);
}
OnCtrlC::~OnCtrlC() {  // whichever it was: taking out one that isn't there only fails
    SetConsoleCtrlHandler(SayLastWords, FALSE);
    SetConsoleCtrlHandler(NotePressed, FALSE);
}
bool OnCtrlC::Pressed() { return g_pressed; }

EngineProcess EngineProcess::Start(std::wstring& error) {
    EngineProcess started;
    std::wstring  self(MAX_PATH, L'\0');
    DWORD         n = 0;
    while ((n = GetModuleFileNameW(nullptr, self.data(), static_cast<DWORD>(self.size()))) == self.size())
        self.resize(self.size() * 2);
    if (n == 0) {
        error = L"can't find " OMBRA_PRODUCT_NAME "'s folder";
        return started;
    }
    self.resize(n);
    const std::wstring engine  = self.substr(0, self.find_last_of(L'\\') + 1) + L"" OMBRA_ENGINE_EXE;
    std::wstring       cmdline = L"\"" + engine + L"\"";
    STARTUPINFOW       si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(engine.c_str(), cmdline.data(), nullptr, nullptr, FALSE,
                        DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP, nullptr, nullptr, &si, &pi)) {
        error = L"couldn't start " + engine + L" (error " + std::to_wstring(GetLastError()) + L")";
        return started;
    }
    CloseHandle(pi.hThread);
    started.handle_ = pi.hProcess;
    started.pid_    = pi.dwProcessId;
    return started;
}

EngineProcess EngineProcess::Open(unsigned long pid) {
    EngineProcess engine;
    if (pid) engine.handle_ = OpenProcess(SYNCHRONIZE, FALSE, pid);
    return engine;
}

EngineProcess::~EngineProcess() {
    if (handle_) CloseHandle(handle_);
}

bool EngineProcess::WaitForEnd(unsigned long timeout_ms) const { return WaitForSingleObject(handle_, timeout_ms) == WAIT_OBJECT_0; }

std::wstring EngineProcess::HowItEnded() const {
    DWORD code = 0;
    if (!GetExitCodeProcess(handle_, &code)) return L"no exit code";
    return L"exit code " + std::to_wstring(code);
}

}  // namespace ombra::cli
