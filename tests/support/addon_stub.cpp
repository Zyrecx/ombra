// ombra-addon-stub.exe: the add-on the tests install (addon_tests.cpp). Never shipped. Built on
// sdk/ombra.h, so the tests run the SDK against the real engine and exporter.
//
// It does what `stub.txt` beside it says, one word on the first line, with optional arguments on
// the next lines:
//   probe <pipe name> <file path>   reports, as one JSON line on its connection, what its sandbox
//                                   allowed: opening Ombra's pipe by name and reading a user file
//                                   (the Win32 error of each, 0 for success); whether it can copy
//                                   the screen, has the variables OMBRA_TEST_SECRET and SystemRoot,
//                                   and holds the internet and the media capability
//   window                          opens a window; one JSON line with where it is and which messages
//                                   reached it from itself, then, sent a byte, one with those since
//   reach <window> <thread>         sends them to another add-on's window, then one line on what it sees
//   desktop <station\name>          one line: whether a process it starts gets onto that desktop
//   exit                            exits 0 at once (a clip action that finished)
//   crash                          exits at once with an access-violation exit code (no real
//                                   fault: a fault would raise a crash dialog on a test machine)
//   wait                            reads until the connection closes, then exits 0
//   hello <action> <clip path>      says hello and exits 0 if the reply's "run" is that clip
//                                   action on that clip, 3 if it names another, 4 if no good reply
//   saved <clip path>               the same for a saved clip's run, which names no action
//   hello-late <ms>                 waits <ms> (a breakpoint), then says hello: 0 if it is answered
// The rest say hello first (4 when that fails) and exit 0 when all went as described, else the
// step's number (10 and up):
//   read                            clip_read: reads "ftyp" through the handle; the path itself
//                                   won't open
//   refused <type>                  <type> is refused with not_allowed
//   write <label>                   clip_write: can't unhide or delete the file; copies its clip
//                                   through the handles; finishing with
//                                   the handle open is still_open; finishing after closing it works
//   junk                            clip_write of something that isn't a clip: finishing is
//                                   not_a_clip
//   abandon                         clip_write: writes its clip in, then exits without finishing
//   progress                        progress 0.5 "Blurring", then as wait
//   frames <fps>                    frame_pass at <fps> (the clip's when empty): keeps the frames
//                                   that rate needs, painted solid blue
//   frames-late <n>                 frame_pass: hands back nothing for the first <n> frames, then
//                                   every frame unchanged
//   frames-hang                     frame_pass, takes the frames, then never answers one
//   frames-crash                    frame_pass, answers 3 frames, then crashes (as crash)
//   frames-slow <ms>                as frames, holding its first frame <ms> first (a breakpoint)
//   game <exe>                      says hello and marks a kill; 3 when the run isn't for that game,
//                                   5 when the marker is refused, 7 when a clip request isn't.
//                                   Then polls for events: 0 on "stopping", 6 when closed first
//   game-deaf                       says hello, then sleeps through "stopping"
//   game-crash                      says hello, then exits as crash
//   cs2                             cs2_data: a second ask is refused; then takes states whose
//                                   round_kills are 1, 2, 3, 4 until "stopping"
//   cs2-refused, cs2-failed         cs2_data is refused with not_allowed, or failed
//   cs2-off                         cs2_data is refused: the user switched CS2 off for it
//   cs2-broken <message>            cs2_data is answered, but Open is "failed", its message starting so
//   numbers                         numbers: an unknown name is refused; then gpu_temp 61 and dropped 3
//                                   come until "stopping"
//   numbers-refused                 numbers is refused with not_allowed
//   cs2-crash                       cs2_data, then exits as crash
//   log <code>                      log "first\r\nsecond\x07line  " and "third", then exits <code>
// Windows subsystem, so it never opens a console window.

#include "ombra.h"
#include "ombra_cs2.h"

#include <sddl.h>

#include <clocale>
#include <cmath>
#include <cstring>
#include <cwchar>
#include <string>

namespace {

constexpr int   kCrashExit     = static_cast<int>(0xC0000005);
constexpr DWORD kOnDesktopExit = 42;

ombra::Connection g_ombra;

std::wstring Trim(std::wstring s) {
    while (!s.empty() && (s.back() == L'\r' || s.back() == L'\n' || s.back() == L' ')) s.pop_back();
    return s;
}

// stub.txt beside this exe, as lines (UTF-8).
std::wstring ReadInstructions() {
    wchar_t self[MAX_PATH]{};
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    std::wstring path(self);
    path.erase(path.find_last_of(L'\\') + 1);
    path += L"stub.txt";
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return {};
    char  buf[4096];
    DWORD got = 0;
    ReadFile(f, buf, sizeof(buf), &got, nullptr);
    CloseHandle(f);
    return ombra::Widen(std::string_view(buf, got));
}

DWORD OpenError(const std::wstring& path, DWORD access) {
    HANDLE h = CreateFileW(path.c_str(), access, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return GetLastError();
    CloseHandle(h);
    return 0;
}

// Whether one pixel of the screen can be copied, from this desktop or after trying to move to the
// user's (on a new thread: one that has used a window can't move).
bool CopiesScreen() {
    HDC           screen = GetDC(nullptr);
    HDC           memory = CreateCompatibleDC(screen);
    HBITMAP       bitmap = CreateCompatibleBitmap(screen, 1, 1);
    const HGDIOBJ before = SelectObject(memory, bitmap);
    const bool    copied = screen && BitBlt(memory, 0, 0, 1, 1, screen, 0, 0, SRCCOPY);
    SelectObject(memory, before);
    DeleteObject(bitmap);
    DeleteDC(memory);
    ReleaseDC(nullptr, screen);
    return copied;
}
DWORD WINAPI CopiesScreenElsewhere(void*) {
    if (const HWINSTA station = OpenWindowStationW(L"WinSta0", FALSE, MAXIMUM_ALLOWED)) SetProcessWindowStation(station);
    const HDESK desktop = OpenDesktopW(L"Default", 0, FALSE, MAXIMUM_ALLOWED);
    return desktop && SetThreadDesktop(desktop) && CopiesScreen();
}
bool SeesScreen() {
    if (CopiesScreen()) return true;
    const HANDLE thread = CreateThread(nullptr, 0, CopiesScreenElsewhere, nullptr, 0, nullptr);
    DWORD        copied = 1;
    WaitForSingleObject(thread, 5000);
    GetExitCodeThread(thread, &copied);
    CloseHandle(thread);
    return copied != 0;
}

bool HasVariable(const wchar_t* name) { return GetEnvironmentVariableW(name, nullptr, 0) != 0; }

// Whether this process holds this capability: "S-1-15-3-1", the internet's, or globalMediaControl's.
constexpr wchar_t kInternetSid[] = L"S-1-15-3-1";
constexpr wchar_t kMediaSid[] =
    L"S-1-15-3-1024-2090636495-3766770698-2683492325-2447499578-598008548-570169362-643700305-4067185823";
bool HasCapability(const wchar_t* name) {
    PSID   sid = nullptr;
    BYTE   buffer[4096];
    HANDLE token = nullptr;
    if (!ConvertStringSidToSidW(name, &sid) ||
        !OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token))
        return false;
    DWORD      got  = 0;
    const BOOL read = GetTokenInformation(token, TokenCapabilities, buffer, sizeof(buffer), &got);
    CloseHandle(token);
    if (!read) return false;
    bool        has    = false;
    const auto* groups = reinterpret_cast<const TOKEN_GROUPS*>(buffer);
    for (DWORD i = 0; i < groups->GroupCount; ++i)
        has = has || EqualSid(groups->Groups[i].Sid, sid);
    LocalFree(sid);
    return has;
}

void Say(HANDLE pipe, const std::string& line) {
    DWORD wrote = 0;
    WriteFile(pipe, line.data(), static_cast<DWORD>(line.size()), &wrote, nullptr);
}

std::string ObjectName(HANDLE object) {
    wchar_t name[128] = L"";
    DWORD   needed    = 0;
    GetUserObjectInformationW(object, UOI_NAME, name, sizeof(name), &needed);
    return ombra::Narrow(name);
}

// What reached the "window" mode's window and thread, one letter each.
std::string g_received;

LRESULT CALLBACK ReceivingProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_CLOSE: g_received += 'c'; return 0;
        case WM_COPYDATA: g_received += 'd'; return TRUE;
        case WM_APP: g_received += 'a'; return 0;
        case WM_SETTEXT: g_received += 's'; break;
        default: break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// Sends window `hwnd` of thread `thread` one of each message ReceivingProc and WindowMode note.
void SendEach(HWND hwnd, DWORD thread) {
    DWORD_PTR      result = 0;
    char           byte   = 1;
    COPYDATASTRUCT data{1, 1, &byte};
    SendMessageTimeoutW(hwnd, WM_COPYDATA, 0, reinterpret_cast<LPARAM>(&data), SMTO_ABORTIFHUNG, 2000, &result);
    SendMessageTimeoutW(hwnd, WM_SETTEXT, 0, reinterpret_cast<LPARAM>(L"changed"), SMTO_ABORTIFHUNG, 2000, &result);
    PostMessageW(hwnd, WM_APP, 0, 0);
    PostMessageW(hwnd, WM_CLOSE, 0, 0);
    PostThreadMessageW(thread, WM_APP + 1, 0, 0);
}

// Opens a window and says where it is and what reached it from itself; once the test sends a byte,
// says what reached it from others.
int WindowMode(HANDLE pipe) {
    WNDCLASSW wc{};
    wc.lpfnWndProc   = ReceivingProc;
    wc.hInstance     = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"OmbraStubWindow";
    RegisterClassW(&wc);
    const HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"private title", WS_OVERLAPPED, 0, 0, 10, 10, nullptr,
                                      nullptr, wc.hInstance, nullptr);
    const auto pump = [](DWORD ms) {
        const ULONGLONG until = GetTickCount64() + ms;
        for (ULONGLONG now = GetTickCount64(); now < until; now = GetTickCount64()) {
            MsgWaitForMultipleObjects(0, nullptr, FALSE, static_cast<DWORD>(until - now), QS_ALLINPUT);
            MSG msg;
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                if (!msg.hwnd && msg.message == WM_APP + 1) g_received += 't';
                DispatchMessageW(&msg);
            }
        }
    };
    SendEach(hwnd, GetCurrentThreadId());
    pump(100);
    Say(pipe, "{\"self\":\"" + g_received + "\",\"hwnd\":" +
                  std::to_string(static_cast<unsigned long>(reinterpret_cast<uintptr_t>(hwnd))) +
                  ",\"thread\":" + std::to_string(GetCurrentThreadId()) + ",\"station\":\"" +
                  ObjectName(GetProcessWindowStation()) + "\",\"desktop\":\"" +
                  ObjectName(GetThreadDesktop(GetCurrentThreadId())) + "\"}\n");
    g_received.clear();
    DWORD waiting = 0;
    while (PeekNamedPipe(pipe, nullptr, 0, nullptr, &waiting, nullptr) && !waiting) pump(20);
    pump(100);
    Say(pipe, "{\"others\":\"" + g_received + "\"}\n");
    return 0;
}

// Tries to reach another add-on's window, then says how much of it can be seen.
int ReachMode(HANDLE pipe, HWND hwnd, DWORD thread) {
    SendEach(hwnd, thread);
    wchar_t title[64] = L"";
    GetWindowTextW(hwnd, title, 64);
    const HWND found = FindWindowW(L"OmbraStubWindow", nullptr);
    Say(pipe, "{\"exists\":" + std::string(IsWindow(hwnd) ? "true" : "false") + ",\"found\":" +
                  (found ? "true" : "false") + ",\"title\":\"" + ombra::Narrow(title) + "\",\"desktop\":\"" +
                  ObjectName(GetThreadDesktop(GetCurrentThreadId())) + "\"}\n");
    return 0;
}

// Whether a process this one starts gets onto `desktop` ("station\desktop").
int DesktopMode(HANDLE pipe, std::wstring desktop) {
    SetErrorMode(SEM_FAILCRITICALERRORS);  // the child inherits it: refused, it ends without a dialog
    wchar_t self[MAX_PATH]{};
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    std::wstring cmd = L"\"" + std::wstring(self) + L"\" --on-desktop=" + desktop.substr(desktop.find(L'\\') + 1);
    STARTUPINFOW si{};
    si.cb        = sizeof(si);
    si.lpDesktop = desktop.data();
    PROCESS_INFORMATION pi{};
    DWORD               code = 0;
    const bool started = CreateProcessW(self, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi);
    if (started) {
        if (WaitForSingleObject(pi.hProcess, 10000) != WAIT_OBJECT_0) TerminateProcess(pi.hProcess, 1);
        WaitForSingleObject(pi.hProcess, 1000);
        GetExitCodeProcess(pi.hProcess, &code);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
    Say(pipe, "{\"started\":" + std::string(started ? "true" : "false") + ",\"there\":" +
                  (code == kOnDesktopExit ? "true" : "false") + ",\"code\":" + std::to_string(code) + "}\n");
    return 0;
}

// Copies all of `from` (from its start) into `to`.
bool Copy(HANDLE from, HANDLE to) {
    SetFilePointer(from, 0, nullptr, FILE_BEGIN);
    char  buf[64 * 1024];
    DWORD got = 0;
    while (ReadFile(from, buf, sizeof(buf), &got, nullptr) && got) {
        DWORD wrote = 0;
        if (!WriteFile(to, buf, got, &wrote, nullptr) || wrote != got) return false;
    }
    return true;
}

// Reads until the connection closes.
void Drain() {
    ombra::Json event;
    while (g_ombra.NextEvent(event)) {
    }
}

int FramesMode(const std::wstring& mode, const std::wstring& arg) {
    ombra::FramePass pass;
    ombra::FramePassOptions options{"Frames"};
    if (mode == L"frames" && !arg.empty()) options.fps = _wtoi(arg.c_str());
    if (!pass.Start(g_ombra, options)) return 10;

    ID3D11RenderTargetView* target = nullptr;
    const int               late   = mode == L"frames-late" ? _wtoi(arg.c_str()) : 0;
    const double            fps = pass.SourceFps(), out_fps = pass.Fps();
    int                     answered = 0;
    using ombra::FrameAnswer;
    const bool ok = pass.Run([&](const ombra::Frame& f) {
        if (mode == L"frames-hang") {
            Drain();
            ExitProcess(0);
        }
        if (mode == L"frames-crash" && answered == 3) ExitProcess(static_cast<UINT>(kCrashExit));
        if (mode == L"frames-slow" && answered == 0) Sleep(static_cast<DWORD>(_wtoi(arg.c_str())));  // a breakpoint
        ++answered;
        if (mode == L"frames-late") {
            if (f.index < late) return FrameAnswer::kSkip;
            pass.Context()->CopyResource(f.output, f.input);
            return FrameAnswer::kHandBack;
        }
        // Input frame i is kept when it is the first at or past the next output tick.
        const double i = f.index;
        if (std::ceil(i * out_fps / fps) >= std::ceil((i + 1) * out_fps / fps)) return FrameAnswer::kSkip;
        if (!target && FAILED(pass.Device()->CreateRenderTargetView(f.output, nullptr, &target))) return FrameAnswer::kStop;
        const float blue[4] = {0.f, 0.f, 1.f, 1.f};
        pass.Context()->ClearRenderTargetView(target, blue);
        return FrameAnswer::kHandBack;
    });
    if (target) target->Release();
    return ok ? 0 : 11;
}

int ClipMode(const std::wstring& mode, const std::wstring& arg) {
    if (!g_ombra.Hello()) return 4;
    if (mode.rfind(L"frames", 0) == 0) return FramesMode(mode, arg);
    if (mode == L"refused") {
        const ombra::Json reply = g_ombra.Request(ombra::Narrow(arg));
        return !ombra::Connection::Ok(reply) && g_ombra.ErrorCode() == "not_allowed" ? 0 : 10;
    }
    if (mode == L"log") {  // two lines, then exits with the code `arg` names
        if (!g_ombra.Log("first\r\nsecond\x07line  ")) return 20;
        if (!g_ombra.Log("third")) return 21;
        return _wtoi(arg.c_str());
    }
    if (mode == L"fail") {  // a refused sentence, two accepted (the last stands), then exits with `arg`
        if (g_ombra.Fail(std::string(121, 'x')) || g_ombra.ErrorCode() != "bad_request") return 20;
        if (g_ombra.Fail("line\nbreak") || g_ombra.ErrorCode() != "bad_request") return 21;
        if (!g_ombra.Fail("first")) return 22;
        if (!g_ombra.Fail("Este clipe tem 60 fps; o desfoque precisa de 120.")) return 23;
        return _wtoi(arg.c_str());
    }
    if (mode == L"long_log") {  // `arg` lines of 1000 bytes, more than one status reply carries
        for (int i = 0; i < _wtoi(arg.c_str()); ++i)
            if (!g_ombra.Log(std::to_string(i) + std::string(996, 'x'))) return 20;
        return 0;
    }
    if (mode == L"progress") {
        if (!g_ombra.Progress(0.5, "Blurring")) return 10;
        Drain();
        return 0;
    }
    ombra::ClipInfo clip;
    if (!g_ombra.ReadClip(clip)) return 10;
    if (mode == L"read") {
        char  head[8]{};
        DWORD got = 0;
        if (!ReadFile(clip.file, head, sizeof(head), &got, nullptr) || got != 8 || std::memcmp(head + 4, "ftyp", 4) != 0)
            return 11;
        CloseHandle(clip.file);
        return OpenError(ombra::Widen(clip.path), GENERIC_READ) == ERROR_ACCESS_DENIED ? 0 : 12;
    }
    const HANDLE out = g_ombra.WriteClip(mode == L"write" ? ombra::Narrow(arg) : std::string());
    if (!out) return 13;
    if (mode == L"junk") {
        DWORD wrote = 0;
        WriteFile(out, "not a clip", 10, &wrote, nullptr);
        CloseHandle(out);
        return !g_ombra.FinishClip() && g_ombra.ErrorCode() == "not_a_clip" ? 0 : 14;
    }
    FILE_BASIC_INFO basic{};
    basic.FileAttributes = FILE_ATTRIBUTE_NORMAL;
    if (SetFileInformationByHandle(out, FileBasicInfo, &basic, sizeof(basic))) return 18;  // unhid it
    FILE_DISPOSITION_INFO gone{TRUE};
    if (SetFileInformationByHandle(out, FileDispositionInfo, &gone, sizeof(gone))) return 19;  // deleted it
    if (!Copy(clip.file, out)) return 15;
    CloseHandle(clip.file);
    if (mode == L"abandon") return 0;
    if (g_ombra.FinishClip() || g_ombra.ErrorCode() != "still_open") return 16;
    CloseHandle(out);
    return g_ombra.FinishClip() ? 0 : 17;
}

int Cs2Mode(const std::wstring& mode, const std::wstring& message) {
    if (!g_ombra.Hello()) return 4;
    ombra::Cs2Data cs2;
    const bool     open = cs2.Open(g_ombra);
    if (mode == L"cs2-broken") {
        if (open) return 10;
        if (g_ombra.ErrorCode() != "failed") return 11;
        return g_ombra.ErrorMessage().rfind(ombra::Narrow(message), 0) == 0 ? 0 : 12;  // it starts with it
    }
    if (mode == L"cs2-refused") return !open && g_ombra.ErrorCode() == "not_allowed" ? 0 : 10;
    if (mode == L"cs2-failed") return !open && g_ombra.ErrorCode() == "failed" ? 0 : 10;
    if (mode == L"cs2-off")
        return !open && g_ombra.ErrorMessage() == "Counter-Strike 2 is switched off in this add-on's settings" ? 0 : 10;
    if (!open) return 11;
    if (mode == L"cs2-crash") return kCrashExit;
    ombra::Cs2Data second;
    if (second.Open(g_ombra) || g_ombra.ErrorCode() != "bad_request") return 12;
    ombra::Json state, event;
    int         kills = 0;
    for (;;) {
        if (cs2.Next(state, 50)) {  // every state once, in order
            if (state["player"]["state"]["round_kills"].Number() != ++kills) return 13;
        }
        while (g_ombra.PollEvent(event))
            if (event["event"].String() == "stopping") return kills == 4 ? 0 : 14;
        if (!g_ombra.ErrorCode().empty()) return 6;
    }
}

// `--json-selftest`: the SDK's JSON (the test exe can't include ombra.h: its names would clash
// with the engine's). 0 when all hold, else the failing check's number.
int JsonSelfTest() {
    using ombra::Json;
    Json j;
    const char* text = R"( {"a":[1,2.5,-3e2,true,false,null],"s":"q\"\\\/\b\f\n\r\t\u00e9\ud83d\ude00","big":4294967296,)"
                       R"("o":{},"e":[] } )";
    if (!Json::Parse(text, j)) return 1;
    if (j["a"].size() != 6 || j["a"][0].Number() != 1 || j["a"][1].Number() != 2.5 || j["a"][2].Number() != -300) return 2;
    if (!j["a"][3].Bool() || j["a"][4].Bool(true) || !j["a"][5].IsNull() || !j["a"][6].IsNull()) return 3;
    if (j["s"].String() != "q\"\\/\b\f\n\r\t\xC3\xA9\xF0\x9F\x98\x80") return 4;
    if (j["missing"]["deeper"][3].Number(7) != 7 || j["s"].Number(-1) != -1) return 5;
    const std::string dump = j.Dump();
    if (dump != R"({"a":[1,2.5,-300,true,false,null],"s":"q\"\\/\u0008\u000c\n\r\t)"
                "\xC3\xA9\xF0\x9F\x98\x80"
                R"(","big":4294967296,"o":{},"e":[]})")
        return 6;
    Json again;
    if (!Json::Parse(dump, again) || again.Dump() != dump) return 7;
    for (const char* bad : {"{", "{\"a\":1}x", "\"\\u12\"", "[1,]", "{\"a\" 1}", "\"a\x01\"", "tru", "-", "\"\\q\""})
        if (Json::Parse(bad, j)) return 8;
    std::string deep(100, '[');
    if (Json::Parse(deep + std::string(100, ']'), j)) return 9;  // nested too deep
    Json built;
    built.Set("n", 3u).Set("x", 0.1).Set("t", "a\nb").Set("n", 4);  // Set replaces
    if (built.Dump() != R"({"n":4,"x":0.1,"t":"a\nb"})") return 10;
    // A locale with a decimal comma (an add-on's GUI framework may set one) changes nothing.
    if (!std::setlocale(LC_ALL, "de-DE")) return 11;
    const bool same = Json(0.5).Dump() == "0.5" && Json::Parse("2.5", j) && j.Number() == 2.5;
    std::setlocale(LC_ALL, "C");
    return same ? 0 : 12;
}

}  // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR cmdline, int) {
    if (std::wcsstr(cmdline, L"--json-selftest")) return JsonSelfTest();
    if (std::wcsstr(cmdline, L"--play")) {  // stands in for a game's process
        Sleep(60000);
        return 0;
    }
    if (const wchar_t* feed = std::wcsstr(cmdline, L"--panels ")) {  // stands in for ombra-ui --panels
        wchar_t*          end  = nullptr;
        const HANDLE      pipe = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(_wcstoui64(feed + 9, &end, 10)));
        const std::wstring how = Trim(*end ? end + 1 : end);  // "deaf": never reads; "once": dies at the first line; else the file it copies to
        if (how == L"deaf") {
            Sleep(60000);
            return 0;
        }
        const HANDLE out = how == L"once" ? nullptr
                                          : CreateFileW(how.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                                        OPEN_ALWAYS, 0, nullptr);
        char  buf[4096];
        DWORD got = 0;
        while (ReadFile(pipe, buf, sizeof(buf), &got, nullptr) && got) {
            if (!out) return 7;
            DWORD put = 0;
            WriteFile(out, buf, got, &put, nullptr);
        }
        return 0;
    }
    if (const wchar_t* name = std::wcsstr(cmdline, L"--on-desktop=")) {  // DesktopMode's child
        const std::string at = ObjectName(GetThreadDesktop(GetCurrentThreadId()));
        return at == ombra::Narrow(Trim(name + 13)) ? static_cast<int>(kOnDesktopExit) : 0;
    }
    const wchar_t* arg = std::wcsstr(cmdline, L"--ombra-pipe=");
    if (!arg) return 2;
    const HANDLE pipe = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(_wcstoui64(arg + 13, nullptr, 10)));

    std::wstring lines[4];
    {
        const std::wstring text = ReadInstructions();
        size_t start = 0;
        for (std::wstring& l : lines) {
            const size_t end = text.find(L'\n', start);
            l = Trim(text.substr(start, end == std::wstring::npos ? std::wstring::npos : end - start));
            if (end == std::wstring::npos) break;
            start = end + 1;
        }
    }
    const std::wstring& mode = lines[0];

    if (mode == L"crash") return kCrashExit;

    if (mode == L"probe") {  // raw: no hello, one line the test reads on Ombra's side
        const std::string line = "{\"type\":\"probe\",\"pipe_by_name\":" +
                                 std::to_string(OpenError(lines[1], GENERIC_READ | GENERIC_WRITE)) +
                                 ",\"user_file\":" + std::to_string(OpenError(lines[2], GENERIC_READ)) +
                                 ",\"screen\":" + (SeesScreen() ? "true" : "false") +
                                 ",\"secret\":" + (HasVariable(L"OMBRA_TEST_SECRET") ? "true" : "false") +
                                 ",\"system_root\":" + (HasVariable(L"SystemRoot") ? "true" : "false") +
                                 ",\"internet\":" + (HasCapability(kInternetSid) ? "true" : "false") +
                                 ",\"media\":" + (HasCapability(kMediaSid) ? "true" : "false") + "}\n";
        DWORD wrote = 0;
        WriteFile(pipe, line.data(), static_cast<DWORD>(line.size()), &wrote, nullptr);
    }
    if (mode == L"window") return WindowMode(pipe);
    if (mode == L"reach")
        return ReachMode(pipe, reinterpret_cast<HWND>(static_cast<uintptr_t>(std::wcstoul(lines[1].c_str(), nullptr, 10))),
                         std::wcstoul(lines[2].c_str(), nullptr, 10));
    if (mode == L"desktop") return DesktopMode(pipe, lines[1]);
    if (!g_ombra.Open()) return 2;

    if (mode == L"exit") return 0;
    if (mode.rfind(L"cs2", 0) == 0) return Cs2Mode(mode, lines[1]);
    if (mode == L"numbers-refused") {
        if (!g_ombra.Hello()) return 4;
        return !g_ombra.WatchNumbers({"fps"}) && g_ombra.ErrorCode() == "not_allowed" ? 0 : 10;
    }
    if (mode == L"numbers") {
        if (!g_ombra.Hello()) return 4;
        std::vector<std::string> unreadable;
        if (g_ombra.WatchNumbers({"fps", "moon_phase"}) || g_ombra.ErrorCode() != "bad_request") return 10;
        if (!g_ombra.WatchNumbers({"gpu_temp", "dropped"}, &unreadable) || !unreadable.empty()) return 11;
        ombra::Json event;
        while (g_ombra.NextEvent(event)) {
            if (event["event"].String() == "stopping") return 0;
            if (event["event"].String() != "numbers") continue;
            const ombra::Json& now = event["numbers"];
            if (now.Has("fps") || now["dropped"].Number() != 3) return 12;
            if (now.Has("gpu_temp") && now["gpu_temp"].Number() != 61) return 13;
            if (now.Has("gpu_temp") && !g_ombra.Log("got the temperature")) return 14;
        }
        return 6;
    }
    if (mode == L"panels-refused") {
        if (!g_ombra.Hello()) return 4;
        return !g_ombra.ShowPanel("stats", ombra::Json::Object().Set("text", "1")) && g_ombra.ErrorCode() == "not_allowed" ? 0
                                                                                                                             : 10;
    }
    if (mode == L"panels" || mode == L"panels-quit") {  // quit: ends by itself once its panels aren't shown any more
        bool       seen = false;
        ombra::Run run;
        if (!g_ombra.Hello(&run)) return 4;
        const std::string where = run.trigger == "desktop" ? "desktop " : "";
        const auto        text  = [&](const char* t) { return ombra::Json::Object().Set("text", where + t); };
        if (g_ombra.ShowPanel("stats", ombra::Json::Object().Set("txt", "a")) || g_ombra.ErrorCode() != "bad_request") return 10;
        if (!g_ombra.ShowPanel("extra", text("extra")) || !g_ombra.HidePanel("extra")) return 11;
        if (!g_ombra.ShowPanel("stats", text("first"), ombra::Json::Object().Set("opacity", 0.5))) return 12;
        ombra::Json event;
        while (g_ombra.NextEvent(event)) {
            if (event["event"].String() == "stopping") return 0;
            if (event["event"].String() != "panels") continue;
            if (mode == L"panels-quit" && seen && !event["shown"].Bool()) return 0;
            seen = event["shown"].Bool();
            // Refused once the run was asked to end: "stopping" is the next event then.
            if (!g_ombra.ShowPanel("stats", text(seen ? "seen" : "unseen")) && g_ombra.ErrorCode() != "not_allowed") return 13;
        }
        return 6;
    }
    if (mode == L"panel-picture") {  // hands over a 1 x 1 PNG and shows it
        static constexpr unsigned char kPng[] = {
            0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a, 0, 0, 0, 0x0d, 'I', 'H', 'D', 'R', 0, 0, 0, 1, 0, 0, 0, 1, 8, 6, 0, 0, 0,
            0x1f, 0x15, 0xc4, 0x89, 0, 0, 0, 0x0d, 'I', 'D', 'A', 'T', 0x78, 0xda, 0x63, 0x64, 0xf8, 0xcf, 0x50, 0x0f, 0, 0x03, 0x86,
            0x01, 0x80, 0x5a, 0x34, 0x7d, 0x6b, 0, 0, 0, 0, 'I', 'E', 'N', 'D', 0xae, 0x42, 0x60, 0x82};
        if (!g_ombra.Hello()) return 4;
        if (!g_ombra.AddPicture("not a picture", 13).empty() || g_ombra.ErrorCode() != "bad_request") return 10;
        const auto show = [&](const std::string& name) { return g_ombra.ShowPanel("cover", ombra::Json::Object().Set("picture", name)); };
        // Far over a message's size: refused here, and the connection lives on.
        if (!g_ombra.AddPicture(std::string(200000, 'x').data(), 200000).empty() || g_ombra.ErrorCode() != "bad_request") return 13;
        if (show("@1-0123456789abcdef") || g_ombra.ErrorCode() != "bad_request") return 11;
        const std::string name = g_ombra.AddPicture(kPng, sizeof(kPng));
        if (name.empty() || g_ombra.AddPicture(kPng, sizeof(kPng)) != name || !show(name)) return 12;
        ombra::Json event;
        while (g_ombra.NextEvent(event))
            if (event["event"].String() == "stopping") return 0;
        return 6;
    }
    if (mode == L"panel-buttons") {  // writes each press into its panel; the button "last" can't be pressed
        if (!g_ombra.Hello()) return 4;
        std::string pressed;
        const auto  show = [&] {
            ombra::Json row = ombra::Json::Array();
            row.Push(ombra::Json::Object().Set("text", pressed));
            for (const char* id : {"previous", "next"})
                row.Push(ombra::Json::Object().Set("button", id).Set("icon", id));
            row.Push(ombra::Json::Object().Set("button", "last").Set("text", "Last").Set("enabled", false));
            return g_ombra.ShowPanel("player", ombra::Json::Object().Set("row", row));
        };
        if (!show()) return 12;
        ombra::Json event;
        while (g_ombra.NextEvent(event)) {
            if (event["event"].String() == "stopping") return 0;
            if (event["event"].String() != "panel_button") continue;
            pressed += event["panel"].String() + ":" + event["button"].String() + " ";
            if (!show()) return 13;
        }
        return 6;
    }
    if (mode.rfind(L"game", 0) == 0) {
        ombra::Run run;
        if (!g_ombra.Hello(&run)) return 4;
        if (mode == L"game-crash") return kCrashExit;
        if (mode == L"game-deaf") Sleep(60000);
        if (run.trigger != "game" || run.game != ombra::Narrow(lines[1]) || run.name != "Test Game") return 3;
        if (!g_ombra.Mark("kill", "Kill", 1.5)) return 5;
        if (g_ombra.WriteClip() || g_ombra.ErrorCode() != "not_allowed") return 7;
        ombra::Json event;
        for (;;) {
            if (g_ombra.PollEvent(event)) {
                if (event["event"].String() == "stopping") return 0;
            } else if (!g_ombra.ErrorCode().empty()) {
                return 6;
            } else {
                Sleep(20);
            }
        }
    }
    if (mode == L"read" || mode == L"refused" || mode == L"write" || mode == L"junk" || mode == L"abandon" ||
        mode == L"progress" || mode == L"log" || mode == L"fail" || mode == L"long_log" || mode.rfind(L"frames", 0) == 0)
        return ClipMode(mode, lines[1]);

    if (mode == L"hello-late") {  // a breakpoint before the hello
        Sleep(static_cast<DWORD>(std::wcstoul(lines[1].c_str(), nullptr, 10)));
        ombra::Run run;
        return g_ombra.Hello(&run) && run.trigger == "clip_action" ? 0 : 4;
    }
    if (mode == L"settings") {  // hello's settings and language, then a progress, then a "settings" event
        if (!g_ombra.Hello()) return 4;
        if (g_ombra.Settings().Dump() != ombra::Narrow(lines[1])) return 5;
        if (g_ombra.Language() != ombra::Narrow(lines[2])) return 6;
        if (!g_ombra.Progress(0.25)) return 7;
        ombra::Json event;
        while (g_ombra.NextEvent(event))
            if (event["event"].String() == "settings")
                return g_ombra.Settings().Dump() == ombra::Narrow(lines[3]) ? 0 : 8;
        return 9;
    }
    if (mode == L"hello") {
        ombra::Run run;
        if (!g_ombra.Hello(&run) || run.trigger.empty()) return 4;
        return run.trigger == "clip_action" && run.action == ombra::Narrow(lines[1]) && run.path == ombra::Narrow(lines[2])
                   ? 0
                   : 3;
    }
    if (mode == L"saved") {
        ombra::Run run;
        if (!g_ombra.Hello(&run) || run.trigger.empty()) return 4;
        return run.trigger == "clip_saved" && run.action.empty() && run.path == ombra::Narrow(lines[1]) ? 0 : 3;
    }
    Drain();
    return 0;
}
