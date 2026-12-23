// ombra-addon-stub.exe: the add-on the tests install (addon_tests.cpp). Never shipped. Built on
// sdk/ombra.h, so the tests run the SDK against the real engine and exporter.
//
// It does what `stub.txt` beside it says, one word on the first line, with optional arguments on
// the next lines:
//   probe <pipe name> <file path>   reports, as one JSON line on its connection, what its sandbox
//                                   allowed: opening Ombra's pipe by name and reading a user file
//                                   (the Win32 error of each, 0 for success)
//   exit                            exits 0 at once (a clip action that finished)
//   crash                          exits at once with an access-violation exit code (no real
//                                   fault: a fault would raise a crash dialog on a test machine)
//   wait                            reads until the connection closes, then exits 0
//   hello <action> <clip path>      says hello and exits 0 if the reply's "run" is that clip
//                                   action on that clip, 3 if it names another, 4 if no good reply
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
//   cs2-crash                       cs2_data, then exits as crash
//   log <code>                      log "first\r\nsecond\x07line  " and "third", then exits <code>
// Windows subsystem, so it never opens a console window.

#include "ombra.h"
#include "ombra_cs2.h"

#include <clocale>
#include <cmath>
#include <cstring>
#include <cwchar>
#include <string>

namespace {

constexpr int kCrashExit = static_cast<int>(0xC0000005);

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

int Cs2Mode(const std::wstring& mode) {
    if (!g_ombra.Hello()) return 4;
    ombra::Cs2Data cs2;
    const bool     open = cs2.Open(g_ombra);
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
                                 ",\"user_file\":" + std::to_string(OpenError(lines[2], GENERIC_READ)) + "}\n";
        DWORD wrote = 0;
        WriteFile(pipe, line.data(), static_cast<DWORD>(line.size()), &wrote, nullptr);
    }
    if (!g_ombra.Open()) return 2;

    if (mode == L"exit") return 0;
    if (mode.rfind(L"cs2", 0) == 0) return Cs2Mode(mode);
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
    Drain();
    return 0;
}
