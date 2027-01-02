// RunEngine: startup, mode dispatch, the resident engine's wiring and its message loop.

#include "ombra/engine.h"
#include "ombra/brand.h"
#include "ombra/engine_pipe.h"

#include "ombra/audio.h"
#include "ombra/capture.h"
#include "ombra/capturebench.h"
#include "ombra/cli.h"
#include "ombra/clip_ops.h"
#include "ombra/clip_reencode.h"
#include "ombra/frame_pass.h"
#include "ombra/config.h"
#include "ombra/controller.h"
#include "ombra/crash.h"
#include "ombra/crash_upload.h"
#include "ombra/diagnostics.h"
#include "ombra/die.h"
#include "ombra/version.h"
#include "ombra/addon_catalog.h"
#include "ombra/addon_host.h"
#include "ombra/addon_launch.h"
#include "ombra/amf_probe.h"
#include "ombra/qsv_probe.h"
#include "ombra/encode_target.h"
#include "ombra/engine_loop.h"
#include "ombra/exit_watchdog.h"
#include "ombra/encoder.h"
#include "ombra/encoder_health.h"
#include "ombra/gputopo.h"
#include "ombra/hotkeys_win.h"
#include "ombra/i18n.h"
#include "ombra/json.h"
#include "ombra/log.h"
#include "ombra/mux.h"
#include "ombra/notice_log.h"
#include "ombra/pacer.h"
#include "ombra/paths.h"
#include "ombra/audio_tracks.h"
#include "ombra/pipe.h"
#include "ombra/resource.h"
#include "ombra/tray.h"
#include "ombra/protocol.h"
#include "ombra/screenshot.h"
#include "ombra/ring.h"
#include "ombra/supervisor.h"
#include "ombra/reconfig.h"
#include "ombra/open_recording.h"
#include "ombra/recording.h"
#include "ombra/clip.h"
#include "ombra/save.h"
#include "ombra/save_toast.h"
#include "ombra/toast_events.h"
#include "ombra/util.h"
#include "ombra/telemetry.h"
#include "ombra/update.h"

#include <winrt/base.h>
#include <winrt/Windows.Foundation.h>

#include <knownfolders.h>
#include <psapi.h>
#include <shellapi.h>
#include <shlobj.h>
#include <tlhelp32.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <functional>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <cwctype>
#include <deque>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace ombra;

namespace {

// A labelled memory snapshot at each stage of startup, so the startup cost is attributed rather
// than a single number. GetProcessRssMb (telemetry.h) is shared with get_status and the
// periodic sampler.
void LogRssStage(const char* stage) {
    double ws_mb = 0, private_mb = 0;
    if (!GetProcessRssMb(ws_mb, private_mb)) return;
    std::printf("  rss            %-28s  WS %7.1f MB  private %7.1f MB\n", stage, ws_mb, private_mb);
    Log::Info("rss stage=%-28s ws_mb=%.1f private_mb=%.1f", stage, ws_mb, private_mb);
}

// Previews are keyed by monitor and by HWND, so window ones pile up as windows come and go. Runs at
// engine start: drops anything not grabbed for a week, leftover temp files, and the older
// nonce-named files (every grab used to get a new name, and nothing ever deleted them).
void PruneThumbs() {
    const std::wstring dir = ThumbsDir();
    if (dir.empty()) return;
    FILETIME now_ft;
    GetSystemTimeAsFileTime(&now_ft);
    const uint64_t now = (static_cast<uint64_t>(now_ft.dwHighDateTime) << 32) | now_ft.dwLowDateTime;
    constexpr uint64_t kMaxAge = 7ull * 24 * 3600 * 10'000'000;  // FILETIME ticks are 100 ns
    WIN32_FIND_DATAW fd;
    HANDLE find = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (find == INVALID_HANDLE_VALUE) return;
    int removed = 0;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        const std::wstring name = fd.cFileName;
        const uint64_t written =
            (static_cast<uint64_t>(fd.ftLastWriteTime.dwHighDateTime) << 32) | fd.ftLastWriteTime.dwLowDateTime;
        const bool current_name = (name.rfind(L"mon_", 0) == 0 || name.rfind(L"win_", 0) == 0) &&
                                  name.size() > 4 && name.compare(name.size() - 4, 4, L".png") == 0;
        if (!current_name || (now > written && now - written > kMaxAge)) {
            if (DeleteFileW((dir + L"\\" + name).c_str())) ++removed;
        }
    } while (FindNextFileW(find, &fd));
    FindClose(find);
    if (removed > 0) Log::Info("thumbs: removed %d old preview files", removed);
}

// GetVersionEx lies (app-manifest-gated compatibility shims) on anything past Win8; the registry
// value is what Settings > About shows and isn't subject to that. Missing outright only on
// pre-Win10 systems Ombra doesn't support anyway, so a fallback of 0 there is fine — it will show
// up as an obviously-wrong build number in a bug report, not a crash.
std::wstring OsBuildString() {
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", 0,
                       KEY_READ, &key) != ERROR_SUCCESS) {
        return L"unknown";
    }
    wchar_t build[32] = L"0";
    DWORD   build_size = sizeof(build);
    RegGetValueW(key, nullptr, L"CurrentBuildNumber", RRF_RT_REG_SZ, nullptr, build, &build_size);
    DWORD ubr = 0, ubr_size = sizeof(ubr);
    RegGetValueW(key, nullptr, L"UBR", RRF_RT_REG_DWORD, nullptr, &ubr, &ubr_size);
    RegCloseKey(key);
    return std::wstring(build) + L"." + std::to_wstring(ubr);
}

// The first line of every run, test modes included. Non-default settings follow once the config is
// loaded; adapters with their drivers, encoder, capture target and audio endpoints follow from their
// own Open/probe calls.
void LogStartupHeader() {
    Log::Info("ombra %s (%s) starting, pid %lu, OS build %s", AppVersion(), BuildCommit(),
              GetCurrentProcessId(), NarrowUtf8(OsBuildString()).c_str());
}

// Not a crash: another engine owns the single-instance lock (a UI spawn racing a starting engine
// lands here). No dump, no "previous run crashed"; TerminateProcess like the fatal path, since
// threads may be running.
[[noreturn]] void StopAsSecondInstance(const char* what) {
    std::printf("\n  %s\n", what);
    Log::Info("%s", what);
    Log::Shutdown();
    TerminateProcess(GetCurrentProcess(), 1);
    for (;;) Sleep(INFINITE);
}

// A self-restarted engine (EngineSelfRestart) waits here until the engine that spawned it has
// exited, so it never gives up on the lock while that one is still shutting down. The pid is only
// trusted while it names this same executable: a reused pid is not waited on.
void WaitForSelfRestartPredecessor() {
    wchar_t value[16]{};
    if (GetEnvironmentVariableW(kSelfRestartEnv, value, DWORD(std::size(value))) == 0) return;
    SetEnvironmentVariableW(kSelfRestartEnv, nullptr);  // not for its children
    const DWORD pid = wcstoul(value, nullptr, 10);
    HANDLE predecessor = pid ? OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid) : nullptr;
    if (!predecessor) return;  // already gone
    wchar_t mine[MAX_PATH]{}, theirs[MAX_PATH]{};
    DWORD   theirs_len = DWORD(std::size(theirs));
    const bool same = GetModuleFileNameW(nullptr, mine, DWORD(std::size(mine))) > 0 &&
                      QueryFullProcessImageNameW(predecessor, 0, theirs, &theirs_len) &&
                      CompareStringOrdinal(mine, -1, theirs, -1, TRUE) == CSTR_EQUAL;
    if (same) {
        const int64_t start = QpcNow();
        WaitForSingleObject(predecessor, INFINITE);
        Log::Info("engine            predecessor pid %lu exited after %lld ms", pid,
                  static_cast<long long>((QpcNow() - start) * 1000 / QpcFrequency()));
    }
    CloseHandle(predecessor);
}

// A leak restart's successor continues the hang schedule (encoder_health.h) and Auto's preset where
// they were. Of several pipelines, the one that asked for the restart hands over its preset.
int g_inherited_hang_strikes = 0;
std::string g_inherited_auto_preset;
void TakeInheritedEncoderState() {
    wchar_t preset[16]{};
    if (GetEnvironmentVariableW(kAutoPresetEnv, preset, DWORD(std::size(preset))) != 0) {
        SetEnvironmentVariableW(kAutoPresetEnv, nullptr);
        g_inherited_auto_preset = NarrowUtf8(preset);
    }
    wchar_t value[16]{};
    if (GetEnvironmentVariableW(kHangStrikesEnv, value, DWORD(std::size(value))) == 0) return;
    SetEnvironmentVariableW(kHangStrikesEnv, nullptr);
    g_inherited_hang_strikes = static_cast<int>((std::min)(wcstoul(value, nullptr, 10), 100ul));
    Log::Info("engine            restarted after encoder hangs (strike %d) -- probes keep their spacing",
              g_inherited_hang_strikes);
}

// A real (not message-only) hidden top-level window on the pump thread. Needed
// now, because Shell_NotifyIconW's callback and a tray context menu's WM_COMMAND
// both route to an HWND, so the tray shares this window rather than creating a second one. Never shown (no WS_VISIBLE) — this process has
// no UI surface of its own until ombra-ui connects over the pipe.
constexpr wchar_t kEngineWindowClassName[] = L"OmbraEngineWindow";

// The tray is constructed after the window (it needs the HWND to attach
// Shell_NotifyIconW to), so EngineWndProc reaches it through a global rather than GWLP_USERDATA —
// there is exactly one engine window per process, same single-instance precedent as
// g_hotkeys_for_engine (engine_pipe.h).
Tray* g_tray_for_wndproc = nullptr;
// WM_APP-based, not a raw application-defined constant, per the standard Shell_NotifyIconW
// callback-message guidance — avoids colliding with any other message this window might someday
// need to handle.
constexpr UINT kTrayCallbackMessage = WM_APP + 1;

// True while Windows reports every display off (GUID_CONSOLE_DISPLAY_STATE: 0 off, 1 on, 2 dimmed;
// dimmed counts as on). Written by EngineWndProc on the pump thread, read by the audio target
// watcher, which closes every capture while it holds (AudioStandbyGate), and handed to the
// BufferController, which stops recording. Display-off is what the engine can observe ahead of
// Modern Standby; it is a proxy, not "the system is asleep".
std::atomic<bool> g_display_off{false};
std::atomic<BufferController*> g_controller_for_display{nullptr};
HPOWERNOTIFY      g_display_notify = nullptr;

// The focused game, from the controller's worker to the hotkeys (HotkeyRegistry::SetForegroundGame).
// The controller starts before the hotkeys exist and stops after they are gone, so the last name
// waits here for them.
struct ForegroundGameRelay {
    std::mutex      mutex;
    std::wstring    name;
    HotkeyRegistry* hotkeys = nullptr;

    void Publish(const std::wstring& game) {
        std::lock_guard<std::mutex> lock(mutex);
        name = game;
        if (hotkeys) hotkeys->SetForegroundGame(name);
    }
    void Attach(HotkeyRegistry* registry) {
        std::lock_guard<std::mutex> lock(mutex);
        hotkeys = registry;
        if (hotkeys) hotkeys->SetForegroundGame(name);
    }
    // The combo `key` is bound to now; empty while it is bound to none (another program has it).
    std::wstring BoundTo(std::string_view key) {
        std::lock_guard<std::mutex> lock(mutex);
        if (!hotkeys) return {};
        for (const HotkeyBindingStatus& b : hotkeys->Status().bindings)
            if (b.ok && b.key == key) return WideFromUtf8(b.spec);
        return {};
    }
};
ForegroundGameRelay g_foreground_game;

// g_hotkeys_for_engine's, for the window. Pump thread only.
WindowHotkeys* g_hotkeys_for_wndproc = nullptr;

// The same for the add-ons a game starts (AddonHost::SetGame), which need its process, and those a
// saved clip starts.
struct AddonTriggerRelay {
    std::mutex   mutex;
    std::wstring exe;
    std::string  name;
    DWORD        pid  = 0;
    AddonHost*   host = nullptr;

    void Publish(const std::wstring& game_exe, const std::string& game_name, DWORD game_pid) {
        std::lock_guard<std::mutex> lock(mutex);
        exe  = game_exe;
        name = game_name;
        pid  = game_pid;
        if (host) host->SetGame(exe, name, pid);
    }
    void ClipSaved(const std::vector<std::wstring>& clips) {
        std::lock_guard<std::mutex> lock(mutex);
        if (host) host->ClipSaved(clips);
    }
    void Attach(AddonHost* addons) {
        std::lock_guard<std::mutex> lock(mutex);
        host = addons;
        if (host) host->SetGame(exe, name, pid);
    }
};
AddonTriggerRelay g_addon_triggers;
// {6FE69556-704A-47A0-8F24-C28D936FDA47}; spelled out so this file doesn't need INITGUID.
constexpr GUID kConsoleDisplayStateGuid = {0x6fe69556, 0x704a, 0x47a0,
                                           {0x8f, 0x24, 0xc2, 0x8d, 0x93, 0x6f, 0xda, 0x47}};

// Recording went down or came back (supervisor.h SetOutageCallback); while it's down, a timer runs
// the same step each second. Pump thread only: set before the pump starts, cleared once it ends.
constexpr UINT        kOutageMessage = WM_APP + 60;
constexpr UINT_PTR    kOutageTimerId = 0x4F55;
std::function<void()> g_outage_step;

LRESULT CALLBACK EngineWndProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    // Windows is shutting down, restarting or signing out and may end the process once this returns.
    // First, so no other handler can swallow it.
    if (msg == WM_ENDSESSION && wparam) {
        crash_upload::EndRun();
        return 0;
    }
    if (msg == WM_POWERBROADCAST && wparam == PBT_POWERSETTINGCHANGE && lparam) {
        const auto* s = reinterpret_cast<const POWERBROADCAST_SETTING*>(lparam);
        if (s->PowerSetting == kConsoleDisplayStateGuid && s->DataLength == sizeof(DWORD)) {
            const bool off = *reinterpret_cast<const DWORD*>(s->Data) == 0;
            g_display_off.store(off, std::memory_order_relaxed);
            if (BufferController* controller = g_controller_for_display.load(std::memory_order_acquire))
                controller->SetDisplayOff(off);
        }
        return TRUE;
    }
    if (msg == kOutageMessage || (msg == WM_TIMER && wparam == kOutageTimerId)) {
        if (g_outage_step) g_outage_step();
        return 0;
    }
    if (g_hotkeys_for_wndproc && g_hotkeys_for_wndproc->HandleWindowMessage(hwnd, msg, wparam, lparam)) {
        return 0;
    }
    if (g_tray_for_wndproc && g_tray_for_wndproc->HandleWindowMessage(hwnd, msg, wparam, lparam)) {
        return 0;
    }
    if (msg == WM_DESTROY) {
        if (g_display_notify) UnregisterPowerSettingNotification(g_display_notify);
        g_display_notify = nullptr;
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wparam, lparam);
}

// Another Ombra process besides this engine: the overlay or a toast (ombra-ui), or an ombra.exe
// child such as a trim export. An update waits for them, since setup would close them.
bool OtherOmbraProcessRunning() {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return true;  // can't tell: assume busy
    const DWORD    self = GetCurrentProcessId();
    PROCESSENTRY32W pe{sizeof(pe)};
    bool            found = false;
    for (BOOL ok = Process32FirstW(snap, &pe); ok && !found; ok = Process32NextW(snap, &pe)) {
        if (pe.th32ProcessID == self) continue;
        found = _wcsicmp(pe.szExeFile, L"" OMBRA_UI_EXE) == 0 || _wcsicmp(pe.szExeFile, L"" OMBRA_ENGINE_EXE) == 0;
    }
    CloseHandle(snap);
    return found;
}

HWND CreateEngineWindow(HINSTANCE hinst) {
    WNDCLASSW wc{};
    wc.lpfnWndProc   = EngineWndProc;
    wc.hInstance     = hinst;
    wc.hIcon         = LoadIconW(hinst, MAKEINTRESOURCEW(IDI_APP_ICON));
    wc.lpszClassName = kEngineWindowClassName;
    if (!RegisterClassW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        Log::Error("RegisterClassW failed for the resident engine window (err=%lu)", GetLastError());
        return nullptr;
    }
    HWND hwnd = CreateWindowW(kEngineWindowClassName, L"" OMBRA_PRODUCT_NAME, WS_OVERLAPPED, 0, 0, 0, 0, nullptr,
                              nullptr, hinst, nullptr);
    if (!hwnd) {
        Log::Error("CreateWindowW failed for the resident engine window (err=%lu)", GetLastError());
        return hwnd;
    }
    // Delivers the current state at once, then each change. Failing is not fatal: without it the
    // audio captures stay open through standby (the old behaviour).
    g_display_notify = RegisterPowerSettingNotification(hwnd, &kConsoleDisplayStateGuid,
                                                        DEVICE_NOTIFY_WINDOW_HANDLE);
    if (!g_display_notify)
        Log::Warn("RegisterPowerSettingNotification(display state) failed (err=%lu); audio stays open while the display is off",
                  GetLastError());
    return hwnd;
}

// CTRL_CLOSE_EVENT deliberately excluded: Windows gives that handler only ~5 seconds before
// force-terminating the process, and is conventionally expected to block until cleanup is done —
// returning TRUE immediately (as this handler does, since teardown happens back on the pump
// thread on its own schedule) risks the process being killed mid-teardown (supervisor.Stop(),
// audio_capture.Stop(), the screenshot worker join). CTRL_C_EVENT/CTRL_BREAK_EVENT carry no such
// deadline, so they're what a dev session at a terminal actually needs; closing the console window
// outright is not a supported way to stop the resident engine (use the tray's future "Exit", or
// just close ombra normally).
BOOL WINAPI EngineConsoleCtrlHandler(DWORD ctrl_type) {
    switch (ctrl_type) {
        case CTRL_C_EVENT:
        case CTRL_BREAK_EVENT:
            QuitEngineLoop();
            return TRUE;
        default:
            return FALSE;
    }
}

// Toast notifications: a short-lived `ombra-ui.exe --toast <event>` process, spawned
// fresh per event rather than a resident process, so a disabled setting costs literally nothing.
//
// Single-slot, newest-wins: a rapid run of hotkey presses would otherwise spawn overlapping toast
// processes (each standing up its own D3D11/DComp device), and a superseded toast could linger on
// screen showing stale state. Guarded by a mutex because this is called from two different threads
// — the buffer-toggle hotkey's pump thread and a detached save-completion thread.
std::mutex g_toast_mutex;
HANDLE     g_last_toast_process = nullptr;
bool       g_last_toast_is_outage = false;  // it says recording is down (CloseOutageToast)
bool       g_last_toast_is_save   = false;  // it waits for a save's result or shows it (SpawnSaveToast)

// Starts ombra-ui.exe with `args`. The `inherit` handles (already inheritable) pass to it and nothing
// else does: the explicit handle list keeps every other inheritable handle in the engine out of it.
// Its process handle, the caller's to close; null when it didn't start.
HANDLE StartUi(const std::wstring& ui_path, const std::wstring& args, const std::vector<HANDLE>& inherit) {
    std::wstring cmdline = L"\"" + ui_path + L"\" " + args;
    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof(si);
    // No "app starting" cursor while it starts: it takes no input.
    si.StartupInfo.dwFlags = STARTF_FORCEOFFFEEDBACK;
    std::vector<uint8_t> attr_storage;
    DWORD flags = 0;
    if (!inherit.empty()) {
        SIZE_T size = 0;
        InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
        attr_storage.resize(size);
        si.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attr_storage.data());
        if (!InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &size) ||
            !UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                       const_cast<HANDLE*>(inherit.data()),
                                       inherit.size() * sizeof(HANDLE), nullptr, nullptr)) {
            Log::Warn("StartUi: handle list setup failed (err=%lu)", GetLastError());
            return nullptr;
        }
        flags = EXTENDED_STARTUPINFO_PRESENT;
    }
    PROCESS_INFORMATION pi{};
    const BOOL created = CreateProcessW(ui_path.c_str(), cmdline.data(), nullptr, nullptr,
                                        inherit.empty() ? FALSE : TRUE, flags, nullptr, nullptr,
                                        &si.StartupInfo, &pi);
    if (si.lpAttributeList) DeleteProcThreadAttributeList(si.lpAttributeList);
    if (!created) {
        Log::Warn("StartUi: CreateProcessW failed for %ls (err=%lu)", ui_path.c_str(), GetLastError());
        return nullptr;
    }
    CloseHandle(pi.hThread);
    return pi.hProcess;
}

// `inherit`: as StartUi.
// A sound-only toast (`popup` false) has no window to replace: it neither kills the popup on
// screen nor takes its slot, so the next popup doesn't cut its sound short.
// Returns the process id, 0 when none started.
DWORD SpawnToastProcess(const std::wstring& args, const std::vector<HANDLE>& inherit, bool popup = true) {
    // An isolated instance (OMBRA_HOME: tests, ombra-ui --drive) puts nothing on the user's screen.
    if (Instance().isolated) return 0;
    const std::wstring ui_path = ResolveOmbraUiExePath();
    if (ui_path.empty()) return 0;

    std::lock_guard<std::mutex> lock(g_toast_mutex);
    if (popup && g_last_toast_process) {
        if (WaitForSingleObject(g_last_toast_process, 0) == WAIT_TIMEOUT) {
            // A save's answer matters more than word that a clip is being held.
            if (g_last_toast_is_save && args.starts_with(L"clip_held")) return 0;
            // Any toast matters more than word that a game opened.
            if (args.starts_with(L"buffer_ready")) return 0;
            // Still showing a previous toast — best-effort kill so it doesn't linger with stale
            // state once this newer one replaces it. Ignore failure: it may have just exited on
            // its own between the wait above and this call.
            TerminateProcess(g_last_toast_process, 0);
        }
        CloseHandle(g_last_toast_process);
        g_last_toast_process = nullptr;
    }

    const HANDLE process = StartUi(ui_path, L"--toast " + args, inherit);
    if (!process) return 0;
    const DWORD pid = GetProcessId(process);
    if (popup) {
        g_last_toast_process   = process;
        g_last_toast_is_outage = args.starts_with(L"recording_down");  // each of its events
        g_last_toast_is_save   = args.starts_with(L"save --wait");
    } else {
        CloseHandle(process);
    }
    return pid;
}

// Recording is back: the toast saying it's down goes. Drawn on the GPU that hung, it may only get
// its first frame out once that GPU answers again.
void CloseOutageToast() {
    std::lock_guard<std::mutex> lock(g_toast_mutex);
    if (!g_last_toast_process || !g_last_toast_is_outage) return;
    TerminateProcess(g_last_toast_process, 0);  // fails if it already exited, which is as good
    CloseHandle(g_last_toast_process);
    g_last_toast_process = nullptr;
}

// A Problems-row event goes into the Notifications panel's Earlier list (notice_log.h) before any
// toast setting decides whether it shows: with Problems toasts off it is still there. Every site
// that ends in a Problems event calls this, whatever toast it spawns or doesn't. A few ms of file
// I/O: never on the pacer.
void NoteIfProblem(const wchar_t* event, const NoticeParams& params = {}) {
    if (!event || ToastRowFor(event) != ToastRow::kProblems) return;
    RecordNotice(event, params, static_cast<int64_t>(std::time(nullptr)));
}

// kSoundOnly: a windowless toast process that plays the event's sound and exits.
void SpawnToast(const wchar_t* event, ToastShow show = ToastShow::kPopup) {
    if (show == ToastShow::kNothing) return;
    const bool popup = show == ToastShow::kPopup;
    SpawnToastProcess(popup ? std::wstring(event) : std::wstring(event) + L" --sound-only", {}, popup);
}

// The last-resort folder an action's files went to, over its monitors; an empty one: none needed it.
template <typename Results>
LastResort LastResortOf(const Results& monitors) {
    for (const auto& m : monitors)
        if (!m.last_resort.folder.empty()) return m.last_resort;
    return {};
}

// A save toast spawned at the press, not after the save: it waits on these events (inherited by
// the toast process), so it appears within its own startup time and resolves in place when the
// save ends. The engine's own process handle goes along too, so a crash mid-save still resolves it.
struct SaveToastSignal {
    HANDLE ok = nullptr, nothing_new = nullptr, failed = nullptr, engine = nullptr, elsewhere = nullptr;
    HANDLE changed = nullptr;  // auto-reset: the end or the names moved (Extend), not a result
    HANDLE info = nullptr;  // a SaveToastInfo (save_toast.h), written before the result's event
    DWORD  pid = 0;         // the toast's process; 0 when none started
    std::mutex                mutex;  // end_qpc, apps: an app's clip is extended from pipe threads
    int64_t                   end_qpc = 0;
    std::vector<std::wstring> apps;   // every app that asked for this clip, first first
    bool                      held = false;  // SaveToastInfo::held; set before Resolve
    ~SaveToastSignal() {
        for (HANDLE h : {ok, nothing_new, failed, engine, elsewhere, changed, info})
            if (h) CloseHandle(h);
    }
    // The clip's footage now runs to `until_qpc` (never earlier than before), asked for by `app`
    // too: the toast counts down to it and names every app that asked.
    void Extend(int64_t until_qpc, const std::wstring& app) {
        std::lock_guard<std::mutex> lock(mutex);
        end_qpc = (std::max)(end_qpc, until_qpc);
        if (!app.empty() && std::find(apps.begin(), apps.end(), app) == apps.end()) apps.push_back(app);
        if (void* view = MapViewOfFile(info, FILE_MAP_WRITE, 0, 0, sizeof(SaveToastInfo))) {
            SetToastLive(*static_cast<SaveToastInfo*>(view), end_qpc, ToastAppNames(apps));
            UnmapViewOfFile(view);
        } else {
            Log::Warn("SaveToastSignal: the clip's end couldn't be written (err=%lu)", GetLastError());
        }
        SetEvent(changed);
    }
    // The clip is held now, for minutes maybe: this toast leaves, and one with the result comes.
    void Withdraw() {
        std::lock_guard<std::mutex> lock(mutex);
        if (void* view = MapViewOfFile(info, FILE_MAP_WRITE, 0, 0, sizeof(SaveToastInfo))) {
            SetToastLive(*static_cast<SaveToastInfo*>(view), kToastWithdrawn, ToastAppNames(apps));
            UnmapViewOfFile(view);
        }
        SetEvent(changed);
        // No result will come of it: the held notice may take its place.
        std::lock_guard<std::mutex> toast_lock(g_toast_mutex);
        if (pid && g_last_toast_process && GetProcessId(g_last_toast_process) == pid) g_last_toast_is_save = false;
    }
    void Resolve(const ReplaySaveResults& r) {
        SaveToastInfo summary;
        bool fell_back = false;
        for (const auto& m : r.monitors) {
            fell_back |= m.fell_back;
            if (m.paths.empty()) continue;
            summary.clips += static_cast<uint32_t>(m.paths.size());
            summary.seconds = (std::max)(summary.seconds, static_cast<float>(m.seconds));
        }
        if (void* view = MapViewOfFile(info, FILE_MAP_WRITE, 0, 0, sizeof(SaveToastInfo))) {
            auto* out = static_cast<SaveToastInfo*>(view);  // its app was written at the spawn
            out->clips = summary.clips;
            out->seconds = summary.seconds;
            out->down_seconds = static_cast<float>(r.down_seconds);
            out->displays_down = r.displays_down;
            out->held = held;
            out->partly = PartlySavedOf(r);
            SetToastGame(*out, r.game);
            SetToastLastResort(*out, LastResortOf(r.monitors));
            UnmapViewOfFile(view);
        }
        // SetEvent orders the write above before the toast's wait returns.
        SetEvent(r.outcome == SaveOutcome::kSaved        ? (fell_back ? elsewhere : ok)
                 : r.outcome == SaveOutcome::kNothingNew ? nothing_new
                                                         : failed);
    }
};

// `app` names the app whose action this is (empty for the user's own): the toast shows it from the
// start, pending included. `end_qpc`: an app's clip still taking footage runs to it (0: none).
std::shared_ptr<SaveToastSignal> SpawnSaveToast(const std::vector<std::wstring>& apps, int64_t end_qpc = 0) {
    SECURITY_ATTRIBUTES inheritable{sizeof(inheritable), nullptr, TRUE};
    auto sig = std::make_shared<SaveToastSignal>();
    sig->ok          = CreateEventW(&inheritable, TRUE, FALSE, nullptr);
    sig->nothing_new = CreateEventW(&inheritable, TRUE, FALSE, nullptr);
    sig->failed      = CreateEventW(&inheritable, TRUE, FALSE, nullptr);
    sig->engine      = OpenProcess(SYNCHRONIZE, TRUE, GetCurrentProcessId());
    sig->elsewhere   = CreateEventW(&inheritable, TRUE, FALSE, nullptr);
    sig->changed     = CreateEventW(&inheritable, FALSE, FALSE, nullptr);
    sig->info        = CreateFileMappingW(INVALID_HANDLE_VALUE, &inheritable, PAGE_READWRITE, 0,
                                          sizeof(SaveToastInfo), nullptr);
    if (!sig->ok || !sig->nothing_new || !sig->failed || !sig->engine || !sig->elsewhere || !sig->changed ||
        !sig->info) {
        Log::Warn("SpawnSaveToast: handle setup failed (err=%lu)", GetLastError());
        return nullptr;
    }
    for (const std::wstring& app : apps) sig->Extend(end_qpc, app);  // before the spawn: every state shows it
    // The toast's argv: the five result handles (in WaitForMultipleObjects order), the change
    // event, then the info.
    const std::vector<HANDLE> handles = {sig->ok,        sig->nothing_new, sig->failed, sig->engine,
                                         sig->elsewhere, sig->changed,     sig->info};
    std::wstring args = L"save --wait";
    for (HANDLE h : handles)
        args += L" " + std::to_wstring(static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(h)));
    sig->pid = SpawnToastProcess(args, handles);
    return sig;
}

// A one-shot toast whose words come from `what`, through the inheritable mapping a save toast reads.
void SpawnInfoToast(const wchar_t* event, const SaveToastInfo& what) {
    SECURITY_ATTRIBUTES inheritable{sizeof(inheritable), nullptr, TRUE};
    HANDLE info = CreateFileMappingW(INVALID_HANDLE_VALUE, &inheritable, PAGE_READWRITE, 0,
                                     sizeof(SaveToastInfo), nullptr);
    if (!info) {
        Log::Warn("SpawnInfoToast: mapping failed (err=%lu)", GetLastError());
        return;
    }
    if (void* view = MapViewOfFile(info, FILE_MAP_WRITE, 0, 0, sizeof(SaveToastInfo))) {
        *static_cast<SaveToastInfo*>(view) = what;
        UnmapViewOfFile(view);
    }
    SpawnToastProcess(std::wstring(event) + L" --info " +
                          std::to_wstring(static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(info))),
                      {info});
    CloseHandle(info);  // the toast holds its own inherited handle
}

// A one-shot toast for an API app's action (`event` as ombra-ui's LookupToastInfo knows it), naming
// the app through the same inheritable SaveToastInfo mapping a save toast reads: the name is
// untrusted text, kept off the command line. `seconds`: the length the title names, if it names one.
// `reason`: an add-on's failure in its own words, shown under its name. `last_resort`: the folder
// the file went to when its usual ones refused it. `displays_down`: the displays a "recording is down"
// toast names. `icon`: an add-on's picture. `partly`: what a save that failed did write. `title`: a
// held or recovered clip's.
void SpawnAppToast(const wchar_t* event, const std::wstring& app, double seconds = 0, uint32_t count = 0,
                   const std::wstring& reason = {}, const LastResort& last_resort = {},
                   const DisplaysDown& displays_down = {}, const std::wstring& icon = {},
                   const PartlySaved& partly = {}, const std::wstring& title = {}) {
    SaveToastInfo info;
    SetToastApp(info, app);
    info.seconds       = static_cast<float>(seconds);
    info.clips         = count;
    info.displays_down = displays_down;
    info.partly        = partly;
    SetToastReason(info, reason);
    SetToastTitle(info, title);
    SetToastIcon(info, icon);
    SetToastLastResort(info, last_resort);
    SpawnInfoToast(event, info);
}

// A save that failed, went elsewhere or found recording down, into the Earlier list (NoteIfProblem).
void NoteSaveResult(const ReplaySaveResults& r, const std::wstring& app) {
    NoticeParams p;
    p.app         = app;
    p.game        = r.game;
    p.last_resort = LastResortOf(r.monitors);
    p.seconds     = r.down_seconds;
    p.partly      = PartlySavedOf(r);
    p.partly.retry = false;  // read later, when the footage may be gone: the row links the log instead
    NoteIfProblem(SaveResultToast(r), p);
}

// Both entry points use the same ring claims, timestamp, grouping and completion result.
// `app`: the API app asking (its hello name), empty for the user's own save. Read as each save
// starts: Clip saved's popup on spawns the pending toast at the press (it then says how the save
// ended, a failure too, since it is already on screen, and plays the result's sound if its row
// has it on); off, a problem pops up if Problems is on, and otherwise the result's row may still
// want its sound alone. A problem reaches the Earlier list whatever both rows say.
StartSaveFeedback ReplayFeedback(const Config& cfg, std::wstring app = {}) {
    return [&cfg, app = std::move(app)]() -> SaveFeedback {
        const auto [clip, problems] = ReadLiveConfig(cfg, [](const Config& c) {
            return std::pair(ToastShowFor(c, ToastRow::kClipSaved), ToastShowFor(c, ToastRow::kProblems));
        });
        if (clip == ToastShow::kPopup) {
            auto toast = SpawnSaveToast({app});
            return [toast, app](const ReplaySaveResults& r) {
                NoteSaveResult(r, app);
                if (toast) toast->Resolve(r);
            };
        }
        return [app, clip, problems](const ReplaySaveResults& r) {
            NoteSaveResult(r, app);
            const wchar_t* event = SaveResultToast(r);
            if (!event) return;
            const ToastShow show = ToastRowFor(event) == ToastRow::kProblems ? problems : clip;
            const LastResort last_resort = LastResortOf(r.monitors);
            const PartlySaved partly = PartlySavedOf(r);
            if (show == ToastShow::kPopup &&
                (!app.empty() || !last_resort.folder.empty() || r.down_seconds > 0 || partly.Any()))
                SpawnAppToast(event, app, r.down_seconds, 0, {}, last_resort, {}, {}, partly);
            else SpawnToast(event, show);
        };
    };
}

// Every running process's PID, parent PID and image name, for FindTargetRootPid (audio_targets.h).
std::vector<RunningProcess> SnapshotProcesses() {
    std::vector<RunningProcess> out;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return out;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    if (Process32FirstW(snap, &pe)) {
        do {
            out.push_back({pe.th32ProcessID, pe.th32ParentProcessID, pe.szExeFile});
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return out;
}

// `ombra.exe export SRC DST START END [--parts START:END,...] [--tracks 1,0,...]`: a frame-exact trim
// (clip_reencode.h), of the parts named if there are any,
// run by ombra-ui as a child so it outlives the overlay and a failure can't take the engine's
// buffer with it. Takes no instance lock, tray or hotkeys. Reports on stdout, one line each,
// flushed: "progress DONE TOTAL", then "done START END" or "error MESSAGE". Exit code 0 on success.
// `--overlay HANDLE` is the overlay's process: if it has exited by the end, nobody saw the result,
// so a toast says it (an isolated instance shows none, SpawnToastProcess).
int RunExport(const Config& cfg, int argc, wchar_t** argv) {
    if (argc < 6) {
        std::printf("error usage: export SRC DST START END [--parts START:END,...] [--tracks 1,0,...] [--gains 1.0,0.5,...] [--crop X,Y,W,H] [--max-bytes N] [--codec h264|av1] [--copy-video] [--replace] [--cancel HANDLE] [--overlay HANDLE] [--frame-pass HANDLE --frame-addon HANDLE --frame-fps N --output HANDLE [--frame-patient]]\n");
        return 2;
    }
    const std::wstring src = argv[2], dst = argv[3];
    const double start_s = _wtof(argv[4]), end_s = _wtof(argv[5]);
    std::vector<bool> tracks;
    std::vector<ClipRange> parts{{start_s, end_s}};
    ReencodeOptions options;
    bool replace = false;
    HANDLE cancel = nullptr;  // an inherited event: set means stop (closing the overlay doesn't)
    HANDLE overlay = nullptr;
    // An add-on's frame pass (AddonHost::FramePass starts this): inherited handles to the pipe to
    // the add-on, the add-on's process and the file to write; the rate the add-on asked for.
    HANDLE   frame_pipe = nullptr, frame_addon = nullptr, output = nullptr;
    uint32_t frame_fps  = 0;
    bool     frame_patient = false;  // a developer's add-on: no deadline on its answers
    const auto handle_arg = [](const wchar_t* text) {
        return reinterpret_cast<HANDLE>(static_cast<uintptr_t>(_wcstoui64(text, nullptr, 10)));
    };
    for (int i = 6; i < argc; ++i) {
        const std::wstring arg = argv[i];
        if (arg == L"--replace") replace = true;
        if (arg == L"--copy-video") options.copy_video = true;
        if (arg == L"--frame-patient") frame_patient = true;
        if (i + 1 >= argc) continue;
        if (arg == L"--frame-pass") {
            frame_pipe = handle_arg(argv[i + 1]);
        } else if (arg == L"--frame-addon") {
            frame_addon = handle_arg(argv[i + 1]);
        } else if (arg == L"--frame-fps") {
            frame_fps = static_cast<uint32_t>(_wtoi(argv[i + 1]));
        } else if (arg == L"--output") {
            output = handle_arg(argv[i + 1]);
        } else if (arg == L"--tracks") {
            for (const wchar_t* p = argv[i + 1]; *p; ++p)
                if (*p == L'0' || *p == L'1') tracks.push_back(*p == L'1');
        } else if (arg == L"--gains") {
            std::wistringstream list(argv[i + 1]);
            for (std::wstring gain; std::getline(list, gain, L',');)
                options.gains.push_back(std::clamp(static_cast<float>(_wtof(gain.c_str())), 0.0f, kMaxTrackGain));
        } else if (arg == L"--crop") {
            ClipCrop& c = options.crop;
            if (swscanf_s(argv[i + 1], L"%u,%u,%u,%u", &c.x, &c.y, &c.w, &c.h) != 4 || !c.w || !c.h) {
                std::printf("error --crop takes X,Y,W,H\n");
                return 2;
            }
            c.shape = CropShape::Free;  // the overlay already gave it its shape
        } else if (arg == L"--max-bytes") {
            options.max_bytes = _wcstoui64(argv[i + 1], nullptr, 10);
        } else if (arg == L"--codec") {
            const std::wstring codec = argv[i + 1];
            if (codec != L"h264" && codec != L"av1") {
                std::printf("error --codec takes h264 or av1\n");
                return 2;
            }
            options.codec = codec == L"av1" ? VideoCodec::AV1 : VideoCodec::H264;
        } else if (arg == L"--parts") {
            // Only these parts of START-END, joined: START:END,START:END...
            parts.clear();
            std::wistringstream list(argv[i + 1]);
            for (std::wstring part; std::getline(list, part, L',');) {
                const size_t colon = part.find(L':');
                if (colon == std::wstring::npos) {
                    std::printf("error --parts takes START:END,START:END...\n");
                    return 2;
                }
                parts.push_back({(std::max)(start_s, _wtof(part.c_str())), (std::min)(end_s, _wtof(part.c_str() + colon + 1))});
            }
        } else if (arg == L"--cancel") {
            cancel = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(_wcstoui64(argv[i + 1], nullptr, 10)));
        } else if (arg == L"--overlay") {
            overlay = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(_wcstoui64(argv[i + 1], nullptr, 10)));
        }
    }
    // The Earlier list keeps a problem even when the open overlay showed it.
    const auto toast_if_unseen = [&](const wchar_t* event) {
        NoteIfProblem(event);
        if (!overlay || WaitForSingleObject(overlay, 0) != WAIT_OBJECT_0) return;  // open: it shows the result
        const ToastShow show = ToastShowFor(cfg, event);
        if (show == ToastShow::kNothing) return;
        Log::Info("export: overlay closed, toast %ls", event);
        SpawnToast(event, show);
    };
    // An overlay opened meanwhile leaves the source alone while this holds it (clip_ops.h).
    const ClipBusyLock busy(src);
    std::printf("phase encode\n");
    std::fflush(stdout);
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ProbeEncoders(!crash_upload::RunMarkerPresent());  // as the engine: a crash proves it again
    options.adapter = cfg.encode_adapter;
    options.encoder = EncoderOptionsFor(cfg);
    options.keyframe_sec = static_cast<uint32_t>(cfg.encode_keyframe_sec);
    options.av1_unaligned = cfg.encode_amf_av1_unaligned;
    std::optional<AddonFramePass> pass;
    if (frame_pipe || frame_addon || frame_fps) {
        if (!frame_pipe || !frame_addon || !frame_fps || !output) {
            std::printf("error a frame pass needs --frame-pass, --frame-addon, --frame-fps and --output\n");
            return 2;
        }
        pass.emplace(frame_pipe, frame_addon, frame_fps, frame_patient ? INFINITE : kFramePassSyncTimeoutMs);
        options.pass = &*pass;
    }
    options.output = output;
    Log::Info("export: %ls %.3f-%.3f s -> %ls%s", src.c_str(), start_s, end_s, dst.c_str(),
              pass ? " through an add-on's frame pass" : "");
    // A progress line every ~2% is plenty for a bar; the reader may be gone (overlay closed), so
    // write failures are ignored.
    uint32_t last_pct = 101;
    const TrimResult r = ReencodeClip(src, dst, parts, tracks.empty() ? nullptr : &tracks, options,
                                      [&](uint32_t done, uint32_t total) {
                                          const uint32_t pct = done * 50 / (std::max)(total, 1u);
                                          if (pct != last_pct || done == total) {
                                              last_pct = pct;
                                              std::printf("progress %u %u\n", done, total);
                                              std::fflush(stdout);
                                          }
                                          // A frame pass may still hand frames back after the
                                          // last one (no overlay reads this then).
                                          if (done == total && !pass) {
                                              // The mux and the replace follow: too late to cancel.
                                              std::printf("phase finish\n");
                                              std::fflush(stdout);
                                          }
                                          return !cancel || WaitForSingleObject(cancel, 0) != WAIT_OBJECT_0;
                                      });
    if (pass) pass->Done(r.ok, r.error);
    if (!r.ok) {
        Log::Warn("export failed: %s", r.error.c_str());
        std::printf("error %s\n", r.error.c_str());
        std::fflush(stdout);
        if (r.error != "cancelled") toast_if_unseen(L"trim_failed");
        return 1;
    }
    // Replace: the source file is closed by now (the reader is gone with ReencodeClip).
    const char* outcome = "saved";
    if (replace) outcome = ReplaceWithEdited(src, dst) ? "replaced" : "kept";
    Log::Info("export: %s", outcome);
    std::printf("done %.6f %.6f %s\n", r.start_s, r.end_s, outcome);
    std::fflush(stdout);
    toast_if_unseen(!replace ? L"trim_saved" : std::strcmp(outcome, "replaced") == 0 ? L"trim_replaced" : L"trim_kept");
    return 0;
}

}  // namespace

int RunEngine(int argc, wchar_t** argv) {
    // The command line (cli.h): a client of the running engine, so it touches nothing of this one.
    if (argc > 1 && IsCliCommand(argv[1])) return RunCli(argc, argv);
    // Must return before any GPU/capture/audio setup below — the verify line
    // ("--help renders every key") has to work on a machine with no NVIDIA GPU at all.
    if (argc > 1 && std::wstring(argv[1]) == L"--help") {
        RenderConfigHelp(stdout);
        return 0;
    }
    // The AMF probe child (amf_probe.h): before logging and the instance lock, since it runs
    // alongside a starting engine and must touch nothing of the engine's.
    if (argc > 1 && std::wstring(argv[1]) == L"amfprobe") return RunAmfProbeChild();
    if (argc > 1 && std::wstring(argv[1]) == L"qsvprobe") return RunQsvProbeChild();  // qsv_probe.h, likewise
    if (argc > 1 && std::wstring(argv[1]) == L"encprobe") {  // encoder_health.h, likewise
        std::wstring args;
        for (int i = 2; i < argc; ++i) args.append(i > 2 ? L" " : L"").append(argv[i]);
        return RunEncoderHealthChild(args);
    }
    // The update check (update.h): same reasons, it runs beside the engine and owns nothing of it.
    if (argc > 1 && std::wstring(argv[1]) == L"update-check") return RunUpdateCheckChild(argc, argv);
    if (argc > 1 && std::wstring(argv[1]) == L"addon-fetch") return RunAddonFetchChild(argc, argv);
    // Crash reports (crash_upload.h): the same.
    if (argc > 1 && std::wstring(argv[1]) == L"crash-upload") return crash_upload::RunUploadChild();
    // Send logs (Settings > Diagnostics): the UI writes the zip and runs this, so it works without
    // the engine and keeps WinHTTP out of both resident processes.
    if (argc > 3 && std::wstring(argv[1]) == L"send-logs")
        return static_cast<int>(crash_upload::RunSendLogs(argv[2], NarrowUtf8(argv[3])));

    Log::SetThreadName("main");
    const std::wstring log_path = Log::Init();
    LogStartupHeader();
    crash::Install("ombra");
    if (!log_path.empty()) std::wprintf(L"  log            %s\n", log_path.c_str());

    // Loaded once here regardless of mode (ringtest etc. don't read it) so every invocation logs
    // the same config issues a real capture run would. defaults -> config.json -> positional CLI
    // args below is the precedence order applied here.
    const ConfigLoadResult cfg_result = LoadConfig();
    Config                 cfg        = cfg_result.config;
    // Mutable, process-lifetime copy — HandlePipeRequest's set_config writes
    // new values here (and to config.json via SaveRawConfigValues) so a later get_config in the
    // same run reflects what was actually set, not just what config.json held at startup.
    RawConfigMap raw_config = cfg_result.raw;
    // Only the engine prunes the shared logs directory (log.h).
    Log::EnablePruning(static_cast<size_t>(cfg.log_max_bytes));
    Log::SetLevel(ParseLogLevel(cfg.log_level));
    {
        const std::string changed = DescribeNonDefaultSettings(cfg, raw_config);
        Log::Info("settings: %s", changed.empty() ? "all defaults" : changed.c_str());
        crash::SetContext(crash::Context::Settings, changed.empty() ? "all defaults" : changed);
    }
    for (const ConfigIssue& issue : cfg_result.issues) {
        Log::Warn("config %s: %s", issue.key.empty() ? "(root)" : issue.key.c_str(),
                  issue.message.c_str());
        std::printf("  config warn    %s: %s\n", issue.key.empty() ? "(root)" : issue.key.c_str(),
                    issue.message.c_str());
    }

    if (argc > 1 && std::wstring(argv[1]) == L"gputest") {
        DWORD pid = 0;
        for (int i = 2; i + 1 < argc; ++i)
            if (std::wstring(argv[i]) == L"--pid") pid = static_cast<DWORD>(_wtoi(argv[i + 1]));
        return RunGpuTest(stdout, pid, ProbeEncoders(false).qsv);  // a diagnosis: the real probe
    }
    if (argc > 1 && std::wstring(argv[1]) == L"export") return RunExport(cfg, argc, argv);
    if (argc > 1 && std::wstring(argv[1]) == L"capturebench") {
        // Before the bench window exists: the probes are child processes.
        ProbeEncoders(!crash_upload::RunMarkerPresent());
        return RunCaptureBench(cfg, ResolveCaptureMonitors(cfg_result.raw.at("capture.monitors")).front().device);
    }

    const bool timedtest = argc > 1 && std::wstring(argv[1]) == L"timedtest";
    // No argv at all is the real default (resident forever). Any other unrecognized argv[1] (not
    // one of the dispatches above, not timedtest) is a usage error rather than being silently
    // interpreted as a total_seconds number.
    const bool resident = argc == 1;
    if (!resident && !timedtest) {
        std::fwprintf(stderr, L"unrecognized argument: %s (run with no arguments for the resident "
                               L"engine, or \"timedtest\" for the scriptable test harness)\n", argv[1]);
        return 1;
    }
    const double       total_seconds  = timedtest ? ((argc > 2) ? _wtof(argv[2]) : 15.0) : 15.0;
    const double       buffer_seconds = (timedtest && argc > 3) ? _wtof(argv[3]) : cfg.buffer_seconds;
    const std::wstring out_path       = (timedtest && argc > 4) ? argv[4] : L"out\\ombra.mp4";
    const uint32_t     fps            = EngineFps(cfg, ResolveCaptureMonitors(cfg_result.raw.at("capture.monitors")).front().device);
    uint32_t           bitrate_kbps   = static_cast<uint32_t>(cfg.encode_bitrate_kbps);  // re-derived below

    // The single-instance mutex, before anything a second `ombra.exe` must not do: take the last
    // run's crash, prune dumps, probe encoders (seconds, in children), re-save the bitrate, or set
    // up a GPU, capture or audio. Held from here, it also tells a UI launched during this startup
    // that an engine is coming (IsEngineInstanceRunning), so it waits instead of spawning another.
    // PipeServer::Start() adopts this handle (external_lock) instead of acquiring its own: a second
    // CreateMutexW from the same process wouldn't take ownership and would misreport "already
    // running" against ourselves.
    HANDLE instance_lock = nullptr;
    if (resident) {
        // A self-restarted engine (EngineSelfRestart) first waits for its predecessor to exit,
        // however long its shutdown takes (running saves finish, a hung encoder is closed). The
        // retry covers any other engine that is just exiting.
        WaitForSelfRestartPredecessor();
        TakeInheritedEncoderState();
        for (int attempt = 0; !instance_lock && attempt < 20; ++attempt) {
            instance_lock = AcquireEngineInstanceLock();
            if (!instance_lock) Sleep(250);
        }
        if (!instance_lock) {
            StopAsSecondInstance("another " OMBRA_PRODUCT_NAME " engine instance is already running (see the log "
                                 "for the exact reason)");
        }
        PrepareAddonDesktop();  // before the first thread; a failure is logged
    }
    // Read before BeginRun writes this run's marker. A kept encoder probe counts only after a run
    // that ended cleanly: one that crashed (perhaps in that driver) proves it again in a child. A
    // hang in teardown is reported as a crash after the marker is gone, hence the crash check too.
    bool last_run_clean = !crash_upload::RunMarkerPresent();

    Telemetry::SetEnabled(cfg.engine_telemetry && (resident || timedtest));
    if (const auto prev = crash::TakePreviousCrash("ombra")) {
        last_run_clean = false;
        // Also the log line (Telemetry::Event logs every event); the crash itself was the ERROR.
        Telemetry::Event("previous_crash", "dump=%s reason=\"%s\"",
                         prev->dump_name.empty() ? "none" : NarrowUtf8(prev->dump_name).c_str(), prev->reason.c_str());
    }
    crash::SetSharingEnabled(cfg.diagnostics_sharing != "off", cfg.diagnostics_sharing == "usage");
    crash::PruneDumps(5);
    // Only the instance holding the lock, after sharing is known (its unclean-exit report needs it).
    if (resident) crash_upload::BeginRun();

    std::printf("" OMBRA_PRODUCT_NAME " engine — WGC -> pacer -> NVENC -> ring -> MP4%s\n\n",
                resident ? " (resident)" : "");

    // Capability enumeration is milliseconds and belongs in every real
    // run's startup log, ahead of Capture::Open()/Encoder::Open() so a probe NVENC session can
    // never collide with the real one (gputopo.cpp tears its own probe session down before
    // returning). Skipped for the synthetic test modes above (ringtest etc.) the same way their
    // adapter-specific logging already is — they never touch a GPU. A machine with no hardware
    // encoder still starts: it records on the CPU (x264_encoder.h).
    // AMF and Quick Sync count as encoders only once a child process has shown their init doesn't
    // hang or crash (last_run_clean, above, decides whether a kept pass counts).
    const EncoderProbeResults encoder_probes = ProbeEncoders(last_run_clean);
    EnableEncoderReprobe();
    const StartupGpuSummary gpu_summary = LogGpuTopologyStartup(
        cfg.encode_adapter, {encoder_probes.amf.adapters, encoder_probes.qsv.adapters},
        MonitorForDevice(ResolveCaptureMonitors(cfg_result.raw.at("capture.monitors")).front().device));
    // The GPUs and drivers for a crash report. Once, here, where the topology log has just loaded
    // each driver anyway: asking again on a rebuild could wake a sleeping GPU.
    crash::SetContext(crash::Context::System, MachineInfo());

    // While the quality preset isn't custom it decides the bitrate: re-derive it for this monitor,
    // display rate and recording GPU, so a value stored under another monitor, codec or an older
    // table (AV1's kAv1BitrateFactor, 2026-10-31) matches what Settings shows before the ring is
    // sized below. Only for a monitor target: with "The game" or a window the source is that
    // window's size, which Settings and a Save derive from (PreviewConfig gets the pipeline's
    // source size) and which the monitor's mode can put in another kQualityRows row; re-deriving
    // here would undo every Save at the next start. Nor while no display is active (sign-in): a
    // guessed size would be saved over the value the last run derived, and that run's monitor is
    // most likely this one.
    const std::vector<MonitorInfo> monitors = EnumerateAllMonitors();
    const MonitorInfo* capture_mon =
        FindMonitor(monitors, ResolveCaptureMonitors(cfg_result.raw.at("capture.monitors")).front().device);
    const bool capture_mon_sized = capture_mon && capture_mon->width > 0 && capture_mon->height > 0;
    if (cfg.encode_quality_preset != "custom" && cfg.capture_target == "monitor") {
        if (!capture_mon_sized) {
            Log::Warn("quality preset %s: no active display to size it for -- keeping bitrate %lld kbps",
                      cfg.encode_quality_preset.c_str(), static_cast<long long>(cfg.encode_bitrate_kbps));
        } else {
            const int src_w   = static_cast<int>(capture_mon->width);
            const int src_h   = static_cast<int>(capture_mon->height);
            const int derived = PresetBitrateFor(cfg, src_w, src_h, DisplayRefreshHz(capture_mon->device),
                                                 RecordingGpuCapsOf(gpu_summary));
            if (derived > 0 && derived != cfg.encode_bitrate_kbps) {
                Log::Info("quality preset %s: bitrate %lld -> %d kbps for %dx%d on this GPU",
                          cfg.encode_quality_preset.c_str(), static_cast<long long>(cfg.encode_bitrate_kbps), derived,
                          src_w, src_h);
                cfg.encode_bitrate_kbps = derived;
                bitrate_kbps            = static_cast<uint32_t>(derived);
                if (resident) SaveConfig(cfg);
            }
        }
    }

    if (resident) {
        // After BeginRun, which starts this run's error queue. The resident engine only: the probe
        // ran above for every mode, but a test run's failure isn't a user's.
        for (const auto& f : QsvProbeFailures(encoder_probes.qsv))
            crash_upload::ReportError(crash_upload::ErrorKind::Encoder, f.code, "Quick Sync", f.detail, std::nullopt,
                                      f.context);
    }

    // The resident window exists for the whole run — created early since
    // nothing depends on pipeline state. Neither it nor the pipe server (started further down,
    // after the pipeline is actually up) exists for timedtest — it's an unmodified
    // scriptable test harness, not the always-resident engine this step introduces.
    HWND hwnd = nullptr;
    if (resident) {
        hwnd = CreateEngineWindow(GetModuleHandleW(nullptr));
        if (!hwnd) die("could not create the resident engine's window");
        PruneThumbs();
    }
    MemoryLayout memory_layout;  // declared before pipe_server so it outlives the handler reading it
    // Before what holds it: app_clips, the pipelines' saves, the controller's game markers.
    MarkerTimeline markers(static_cast<int64_t>(kMarkerTrailSeconds * static_cast<double>(QpcFrequency())));
    AppClips     app_clips;      // the API's clips, likewise
    Recordings   recordings;     // the API's recordings
    PipeApi      pipe_api;
    pipe_api.clips        = &app_clips;
    pipe_api.recordings   = &recordings;
    pipe_api.replay_toast = [](const std::string& app, bool on) {
        SpawnAppToast(on ? L"buffer_on" : L"buffer_off", WideFromUtf8(app));
    };
    // A tool's clip is never silent: its toast follows no toast setting, counts down while the clip
    // takes footage and names every app whose request joined it. A held clip gets
    // a short one as the hold starts, so nobody saves by hand what is on its way, and another with the
    // result: when it ends isn't known, and a toast up for minutes would cover the game.
    pipe_api.clip_feedback = [](int64_t until_qpc, const ClipRequest& request) {
        struct State {
            std::mutex                       mutex;  // requests join on pipe threads, the clip ends on its own
            std::vector<std::wstring>        apps;
            std::wstring                     title;  // the last one given, as the file's
            std::shared_ptr<SaveToastSignal> toast;  // null while held
            bool                             held = false;
            void Hold() {
                held = true;
                if (toast) toast->Withdraw();
                toast.reset();
                SpawnAppToast(L"clip_held", ToastAppNames(apps), 0, 0, {}, {}, {}, {}, {}, title);
            }
        };
        auto state  = std::make_shared<State>();
        state->apps  = {WideFromUtf8(request.app)};
        if (!ClipTitleForName(request.title).empty()) state->title = request.title;
        if (request.hold) state->Hold();
        else state->toast = SpawnSaveToast(state->apps, until_qpc);
        ClipFeedback feedback;
        feedback.done = [state](const ReplaySaveResults& r) {
            std::lock_guard<std::mutex> lock(state->mutex);
            NoteSaveResult(r, state->apps.front());
            if (state->held) state->toast = SpawnSaveToast(state->apps);
            if (!state->toast) return;
            state->toast->held = state->held;
            state->toast->Resolve(r);
        };
        feedback.extended = [state](int64_t until, const ClipRequest& by) {
            std::lock_guard<std::mutex> lock(state->mutex);
            const std::wstring name = WideFromUtf8(by.app);
            if (std::find(state->apps.begin(), state->apps.end(), name) == state->apps.end()) state->apps.push_back(name);
            if (!ClipTitleForName(by.title).empty()) state->title = by.title;
            if (by.hold && !state->held) state->Hold();
            if (state->toast) state->toast->Extend(until, name);
        };
        return feedback;
    };
    // A tool's recording is never silent, as its clip isn't: these follow no toast setting.
    pipe_api.record_feedback = [](const std::string& app) {
        RecordFeedback feedback;
        feedback.started = [name = WideFromUtf8(app)] { SpawnAppToast(L"record_started", name); };
        feedback.waiting = [name = WideFromUtf8(app)] { SpawnAppToast(L"record_waiting", name); };
        feedback.ended   = [name = WideFromUtf8(app)](const RecordingResults& r) {
            NoticeParams p;
            p.app         = name;
            p.seconds     = r.Seconds();
            p.last_resort = LastResortOf(r.monitors);
            NoteIfProblem(RecordEndToast(r), p);
            SpawnAppToast(RecordEndToast(r), name, r.Seconds(), 0, {}, p.last_resort);
        };
        return feedback;
    };
    // The user's own recording follows its toast rows (toast_events.h), as the user's saves do.
    pipe_api.user_record_feedback = [&cfg] {
        const auto toast = [&cfg](const wchar_t* event, double seconds, const LastResort& last_resort = {}) {
            NoticeParams p;
            p.seconds     = seconds;
            p.last_resort = last_resort;
            NoteIfProblem(event, p);
            const ToastShow show = ReadLiveConfig(cfg, [event](const Config& c) { return ToastShowFor(c, event); });
            if (show == ToastShow::kPopup) SpawnAppToast(event, {}, seconds, 0, {}, last_resort);  // the mapping carries these
            else SpawnToast(event, show);
        };
        RecordFeedback feedback;
        feedback.started = [toast] { toast(L"record_started", 0); };
        feedback.waiting = [toast] { toast(L"record_waiting", 0); };
        feedback.ended   = [toast](const RecordingResults& r) {
            toast(RecordEndToast(r), r.Seconds(), LastResortOf(r.monitors));
        };
        return feedback;
    };
    // The pipe's events: before the pipe server, the saves and the controller (whose destructor
    // can still end a game), so every source outlives nothing it publishes into.
    EventHub     events;
    // Clips and recordings a crash or a power cut left fragmented become plain (open_recording.h).
    // Listed here, before anything can start one whose record would join the list; recovered on
    // their own thread, which the exit joins.
    std::jthread recover_left;
    if (resident) {
        std::vector<LeftRecording> left = ListLeftRecordings(OpenRecordingsDir());
        if (!left.empty()) {
            Log::Info("recording: %zu left by an earlier run", left.size());
            recover_left = std::jthread([left = std::move(left), &events, &cfg, &recordings](std::stop_token stop) {
                std::vector<RecoveredRecording> done = RecoverLeftRecordings(left, stop);
                // The event and `status` are for recordings: a clip only gets its toast.
                std::vector<RecoveredRecording> clips;
                for (const RecoveredRecording& r : done)
                    if (r.clip) clips.push_back(r);
                std::erase_if(done, [](const RecoveredRecording& r) { return r.clip; });
                // Kept before it's raised: an app subscribes, then asks `status`, and so misses
                // neither a recovery that ends between the two nor one that ended before.
                const std::vector<Recordings::Recovered> recovered = recordings.AddRecovered(done);
                double   seconds = 0;
                std::string app  = recovered.empty() ? std::string{} : recovered.front().name;
                for (const Recordings::Recovered& r : recovered) {
                    seconds += r.seconds;
                    if (r.name != app) app.clear();  // apps differ: the toast names none
                    events.PublishIfActive("recording_recovered", [&](JsonValue& f, JsonValue& private_fields) {
                        // null: the user's own, as recording_started has it
                        f.Set("app", r.app == kUserRecordingApp ? JsonValue{} : JsonValue::MakeStr(r.name));
                        f.Set("recording", JsonValue::MakeNum(static_cast<double>(r.id)));
                        f.Set("seconds", JsonValue::MakeNum(std::round(r.seconds * 100) / 100));
                        JsonValue paths = JsonValue::MakeArray();
                        for (const std::wstring& p : r.paths) paths.arr.push_back(JsonValue::MakeStr(NarrowUtf8(p)));
                        private_fields.Set("paths", std::move(paths));
                    });
                }
                // One toast shows at a time: the recording's, unless its settings show less than the clip's.
                const auto [record_show, clip_show] = ReadLiveConfig(cfg, [](const Config& c) {
                    return std::pair(ToastShowFor(c, L"record_recovered"), ToastShowFor(c, L"clip_recovered"));
                });
                const bool clip_toast = !clips.empty() && (recovered.empty() || clip_show > record_show);
                if (clip_toast && clip_show == ToastShow::kPopup) {
                    const RecoveredRecording& first = clips.front();
                    const bool one_app = std::ranges::all_of(clips, [&](const auto& c) { return c.app == first.app; });
                    SpawnAppToast(L"clip_recovered", one_app ? WideFromUtf8(first.app) : std::wstring{}, first.seconds,
                                  static_cast<uint32_t>(clips.size()), {}, {}, {}, {}, {}, WideFromUtf8(first.title));
                } else if (clip_toast) {
                    SpawnToast(L"clip_recovered", clip_show);
                } else if (!recovered.empty() && record_show == ToastShow::kPopup) {
                    SpawnAppToast(L"record_recovered", WideFromUtf8(app), seconds, static_cast<uint32_t>(recovered.size()));
                } else if (!recovered.empty()) {
                    SpawnToast(L"record_recovered", record_show);
                }
            });
        }
    }
    std::unique_ptr<AddonHost>  addon_host;  // before pipe_server: handlers reach it via pipe_api
    std::unique_ptr<AddonCatalogService> addon_catalog;  // the same
    std::unique_ptr<PipeServer> pipe_server;
    LogRssStage("process start");

    winrt::init_apartment(winrt::apartment_type::multi_threaded);
    LogRssStage("after init_apartment");

    // Budget in bytes, not seconds, since bitrate is variable (ComputeRingSizing: seconds *
    // max_bitrate * 1.3, plus pin-time overshoot). Shared with PreviewConfig so the projected and
    // actual memory numbers agree.
    const RingSizing ring_sizing    = ComputeRingSizing(cfg, buffer_seconds);
    const size_t     ring_capacity  = static_cast<size_t>(ring_sizing.video_capacity);
    const size_t     overshoot_bytes = static_cast<size_t>(ring_sizing.video_overshoot);

    // One MonitorPipeline per capture.monitors entry (or the sole "primary"
    // entry ResolveCaptureMonitors() returns for an empty/absent key — today's only behavior,
    // unchanged). This loop only ever runs at startup — capture.monitors is now implemented=true
    // (Settings' per-monitor toggle list) but a change made through the panel doesn't
    // reach here live; it persists to config.json and triggers EngineSelfRestart (see
    // HandlePipeRequest), so this loop picks it up fresh on the next launch, same as a hand-edit
    // always could. Every pipeline's ring is sized identically (ring size doesn't vary
    // by monitor).
    std::vector<std::unique_ptr<MonitorPipeline>> pipelines;
    for (MonitorSpec& spec : ResolveCaptureMonitors(cfg_result.raw.at("capture.monitors"))) {
        auto mp = std::make_unique<MonitorPipeline>();
        // buffer.storage=file maps a real file per pipeline (ResolveRingFilePath
        // inserts spec.suffix before the extension, "" for the sole/first pipeline -- same file
        // path today's only, single-pipeline behavior already used before this key existed).
        if (cfg.buffer_storage == "file") {
            // A path that stopped working (a removed drive) falls back to RAM inside Init: dying
            // here would stop the engine at every boot until someone edited the config by hand.
            mp->ring.Init(ring_capacity, overshoot_bytes, ResolveRingFilePath(cfg, spec.suffix));
        } else {
            mp->ring.Init(ring_capacity, overshoot_bytes);
        }
        mp->ring.SetMaxAge(RingMaxAgeQpc(cfg.buffer_seconds));
        mp->spec = std::move(spec);
        pipelines.push_back(std::move(mp));
    }
    std::printf("  ring capacity  %.1f MB per monitor for a %.1fs buffer (+%.1f MB pin-overshoot "
                "headroom)\n",
                static_cast<double>(ring_capacity) / (1024.0 * 1024.0), buffer_seconds,
                static_cast<double>(overshoot_bytes) / (1024.0 * 1024.0));
    if (pipelines.size() > 1) {
        std::printf("  monitors       %zu pipelines:", pipelines.size());
        for (const auto& mp : pipelines) std::printf(" %s", mp->spec.device.c_str());
        std::printf("\n");
        // (Advisor review): capture.target=game/window resolves
        // one HWND independent of which monitor a pipeline was built for — with N>1
        // capture.monitors entries, every pipeline resolves the *same* window and writes the same
        // content to N differently-suffixed files. No collapse-to-one-pipeline logic exists for
        // this combination, so it's logged once here rather than silently producing duplicate
        // files — reachable from the panel now that both keys are implemented=true,
        // not just via a hand-edited config.json.
        if (cfg.capture_target != "monitor") {
            Log::Warn("capture.target=%s with %zu capture.monitors entries -- every pipeline "
                      "resolves the same window; expect duplicate output files",
                      cfg.capture_target.c_str(), pipelines.size());
        }
    }

    // Audio: one AudioTrackHub (audio_tracks.h) for every source and every pipeline — there is one
    // set of audio devices whatever the monitor count. Captures hand it PCM; it mixes and
    // AAC-encodes each track continuously; a save takes the finished frames.
    const auto all_sources = RecordableAudioSources(ResolveAudioSources(cfg_result.raw.at("audio.sources")),
                                                    cfg.audio_per_app_mode);
    AudioTrackHub audio_hub(QpcNow(), QpcFrequency(), static_cast<uint32_t>(cfg.audio_bitrate_kbps),
                            AudioTrackHub::SizeFor(buffer_seconds, static_cast<uint32_t>(cfg.audio_bitrate_kbps),
                                                   AudioRingMaxAgeQpc(buffer_seconds)));
    audio_hub.SetSources(TrackSourcesFrom(all_sources), cfg.audio_full_mix_track);
    audio_hub.Start();
    Log::Info("audio: %zu sources, %zu enabled", all_sources.size(),
              static_cast<size_t>(std::count_if(all_sources.begin(), all_sources.end(),
                                                [](const AudioSourceSpec& s) { return s.enabled; })));
    std::printf("  audio          %zu sources -> %zu tracks, %.1f MB encoded ring per track\n",
                all_sources.size(), audio_hub.TrackCount(),
                static_cast<double>(ring_sizing.audio_capacity - static_cast<int64_t>(AudioTrackHub::StageBytes())) /
                    (1024.0 * 1024.0));
    LogRssStage("after rings allocate");

    // Every source is started, stopped and retargeted by the audio target watcher (after
    // controller.Start() below), so nothing captures before its first poll and no audio.sources
    // edit needs a restart. `device` is a specific
    // endpoint's IMMDevice id (audio.h's AudioDeviceInfo::id, chosen in the Settings device picker:
    // a render endpoint for Desktop, a capture endpoint for Mic) or "default", which follows the
    // system default as it changes. An id that no longer exists falls back to the default
    // (OpenStream).
    auto start_audio_source = [](AudioCapture& capture, const AudioSourceSpec& spec,
                                  const AudioCapture::PcmCallback& cb) {
        const bool is_mic = spec.kind == "input";
        const std::wstring device_id =
            (spec.device.empty() || spec.device == "default") ? L"" : WideFromUtf8(spec.device);
        capture.Start(cb, AudioEndpoint{is_mic ? AudioEndpointKind::kMicrophone
                                               : AudioEndpointKind::kDesktopLoopback,
                                        device_id});
        const auto& fmt = capture.Negotiated();
        if (fmt.sample_rate_hz == 0) return;  // no endpoint yet: AudioCapture keeps retrying the open
        Log::Info("audio source \"%s\" (%s) negotiated %u Hz/%u ch/%u-bit %s -> 48000 Hz stereo s16%s",
                  spec.id.c_str(), spec.kind.c_str(), fmt.sample_rate_hz, fmt.channels,
                  fmt.bits_per_sample, fmt.is_float ? "float" : "int", fmt.was_resampled ? " (resampled)" : "");
    };

    // One running source. Its callback hands PCM to the hub under the slot SetSources gave it; a
    // source keeps its slot (and runtime) for as long as its id stays in audio.sources.
    struct AudioSourceRuntime {
        AudioSourceSpec           spec;      // watcher thread only
        std::string               id;        // fixed at creation; the callback reads it
        size_t                    slot = 0;  // fixed at creation
        AudioCapture              capture;
        AudioCapture::PcmCallback cb;
        TargetWatcherState        watch;        // watcher thread only
        DWORD                     exe_pid = 0;  // watcher thread only
        std::atomic<uint64_t>     packets{0};
        int64_t                   last_cb_qpc = 0;  // capture thread only
        struct {
            int64_t frames = 0, gap_ms = 0, age_ms = 0;
            int     packets = 0;
            bool    discontinuity = false;
        } late_burst;
    };
    auto make_audio_runtime = [&audio_hub](const AudioSourceSpec& spec, size_t slot) {
        auto owned = std::make_unique<AudioSourceRuntime>();
        AudioSourceRuntime& rt = *owned;
        rt.spec = spec;
        rt.id   = spec.id;
        rt.slot = slot;
        rt.cb = [&audio_hub, &rt](const PcmPacket& p) {
            const int64_t late = audio_hub.Append(rt.slot, p.samples.data(), p.samples.size(), p.qpc_ticks);
            rt.packets.fetch_add(1, std::memory_order_relaxed);
            // audio_late_ms steps by ~200 ms (the WASAPI buffer) a few times a day. One line per
            // burst of late packets says which source, how long the callbacks stopped before it
            // and how stale its timestamps were. Capture thread only, so plain fields are fine.
            const int64_t now = QpcNow();
            auto& b = rt.late_burst;
            if (late > 0) {
                if (b.frames == 0) {
                    b.gap_ms = rt.last_cb_qpc ? (now - rt.last_cb_qpc) * 1000 / QpcFrequency() : -1;
                    b.age_ms = (now - p.qpc_ticks) * 1000 / QpcFrequency();
                }
                b.frames += late;
                b.packets += 1;
                b.discontinuity |= p.discontinuity;
            } else if (b.frames > 0) {
                Log::Warn("audio source \"%s\": %lld ms arrived behind the encoder in %d packets "
                          "(callback gap before it %lld ms, first packet %lld ms old, discontinuity=%d)",
                          rt.id.c_str(), static_cast<long long>(b.frames * 1000 / 48000), b.packets,
                          static_cast<long long>(b.gap_ms), static_cast<long long>(b.age_ms),
                          b.discontinuity ? 1 : 0);
                b = {};
            }
            rt.last_cb_qpc = now;
        };
        return owned;
    };
    // The audio target watcher's alone while it runs (it creates, reopens and drops them as
    // audio.sources changes); shutdown reads them only after joining it. unique_ptr: each callback
    // holds its runtime's address.
    std::vector<std::unique_ptr<AudioSourceRuntime>> audio_sources;
    // What the watcher runs (audio_status) and the next list for it to apply (set_config). The
    // startup list goes through the same path: the watcher's first poll creates every runtime.
    AudioSourceControl audio_control;
    audio_control.Post(all_sources);
    // Both timelines are absolute QPC, so a different start-of-capture instant between them is
    // harmless for the pin math — but printed once here rather than left to be inferred later
    // (advisor review): a large unexpected gap between these two numbers would be the first thing
    // to check if a save's audio/video windows come out oddly misaligned.
    std::printf("  audio origin   qpc=%lld (video pacer's first tick timestamps itself independently)\n",
                static_cast<long long>(QpcNow()));
    // Media Foundation (MFStartup, aac_encoder_win.cpp) is not part of this stack — it's opened lazily
    // inside DoSave, not at startup, so it never shows up in this attribution at all until the
    // first save happens. Worth stating explicitly: an earlier design assumed an "after Media Foundation
    // initialises" startup stage that this architecture doesn't have.
    LogRssStage("after audio hub starts");

    std::printf("\n  capturing up to %.1fs at %u fps into a %.1fs ring — WGC only delivers on\n"
                "  change; the pacer duplicates the last frame when nothing new has arrived...\n\n",
                total_seconds, fps, buffer_seconds);

    // Counters are atomics, not plain locals: the pacer thread writes them from inside the
    // callback, and the main thread polls them below to print progress. Printing (or any syscall)
    // from inside the callback was the actual source of the pacing jitter measured in an early
    // idle test — a console write can take hundreds of ms when the host is busy, which the
    // synchronous pacer loop has no slack to absorb. Progress reporting now happens entirely on
    // the main thread, off the pacer's critical path.
    std::atomic<size_t>   total_bytes{0};
    std::atomic<uint32_t> frames{0};
    std::atomic<uint32_t> keyframes{0};
    // At most one pacer thread is ever alive at a time — PipelineSupervisor's TeardownGeneration
    // always joins the current generation's Pacer before a rebuild starts the next one — so this
    // stays effectively single-writer across the whole run, rebuilds included,
    // and reading it after the final Stop() below is still safe without a mutex.
    std::vector<std::chrono::steady_clock::time_point> tick_times;
    tick_times.reserve(static_cast<size_t>(total_seconds * fps) + 64);

    // PipelineSupervisor owns capture+encoder+pacer from
    // here on and is the only thing allowed to construct or destroy them — a recoverable fault
    // (device removed, WGC item closed, NVENC session lost) tears the generation down, drops a
    // barrier on both rings, backs off, and rebuilds, instead of die()ing this thread the way
    // main.cpp used to.
    EncoderOptions enc_opts = EncoderOptionsFor(cfg);
    {
        // 1080p when the monitor isn't found (no display active yet): this is only kept in memory.
        const int src_w = capture_mon_sized ? static_cast<int>(capture_mon->width) : 1920;
        const int src_h = capture_mon_sized ? static_cast<int>(capture_mon->height) : 1080;
        enc_opts.preset_bitrate_codec = PresetBitrateCodec(cfg, src_w, src_h, RecordingGpuCapsOf(gpu_summary));
    }
    // The Games list: launcher scans + games.list, shared by the controller (Game mode) and every
    // pipeline ("The game" target). Scanned once here, then again by Game mode as it runs.
    GameLibrary games(DefaultLauncherRoots(),
                      Instance().data_dir.empty() ? std::wstring{} : Instance().data_dir + L"\\games_seen.json");
    games.SetDecisions(ParseGamesList(cfg_result.raw.at("games.list")));
    SetTrayUserThemes(ParseUserThemes(cfg_result.raw.at("ui.themes")));
    games.Rescan();
    g_games_for_engine.store(&games, std::memory_order_release);

    for (size_t i = 0; i < pipelines.size(); ++i) {
        MonitorPipeline& mp = *pipelines[i];

        // monitor_device comes from this pipeline's own MonitorSpec (fixed at
        // construction, per RequestReconfigure's comment); mode/window_match come from
        // the global capture.target/capture.target_window keys, same for every pipeline.
        CaptureTarget capture_target;
        capture_target.monitor_device = mp.spec.device;
        capture_target.window.match = WideFromUtf8(cfg.capture_target_window);
        capture_target.mode         = CaptureTarget::ParseMode(cfg.capture_target);

        mp.supervisor = std::make_unique<PipelineSupervisor>(
            fps, bitrate_kbps, static_cast<uint32_t>(cfg.encode_keyframe_sec), &mp.ring, enc_opts,
            cfg.capture_capture_cursor, capture_target);
        mp.supervisor->SetGameFilter([&games] { return games.GameFilter(); });
        mp.supervisor->SetCaptureResolution(cfg.capture_resolution);
        mp.supervisor->InheritHangStrikes(g_inherited_hang_strikes);
        mp.supervisor->InheritAutoPreset(g_inherited_auto_preset);

        mp.save_ctx.ring             = &mp.ring;
        mp.save_ctx.audio            = &audio_hub;
        mp.save_ctx.markers          = &markers;
        mp.save_ctx.events           = &events;
        mp.save_ctx.on_clip_saved    = [](const std::vector<std::wstring>& clips) { g_addon_triggers.ClipSaved(clips); };
        mp.save_ctx.open_records_dir = OpenRecordingsDir();
        mp.save_ctx.buffer_seconds   = buffer_seconds;
        // Every pipeline gets the same literal out_path — harmless for resident mode, where this
        // is always the sentinel "out\ombra.mp4" that makes DoSave take the templated
        // root/output_filename branch (monitor_suffix differentiates the real filename there). It
        // is NOT harmless for a caller that passes an explicit non-sentinel path (e.g. `timedtest
        // total buffer out.mp4` with N>1 pipelines, not possible today since no test harness feeds
        // capture.monitors) — DoSave's `path == sentinel` gate would be false for every pipeline,
        // the suffix would never apply, and all N would race the same output file. Not fixed here:
        // no caller can hit it yet, and guessing at the right non-sentinel per-pipeline naming
        // scheme without a real use case would be speculative.
        mp.save_ctx.out_path         = out_path;
        mp.save_ctx.fps              = fps;
        mp.save_ctx.bitrate_kbps     = bitrate_kbps;
        mp.save_ctx.supervisor       = mp.supervisor.get();
        mp.save_ctx.per_game_folders   = cfg.output_per_game_folders;
        mp.save_ctx.output_root        = cfg.output_root;
        mp.save_ctx.fallback_root      = FallbackClipsDir();
        mp.save_ctx.last_resorts       = LastResortClipsDirs;
        mp.save_ctx.output_filename    = cfg.output_filename;
        mp.save_ctx.save_overlap_policy = cfg.save_overlap_policy;
        mp.save_ctx.monitor_suffix      = WideFromUtf8(mp.spec.suffix);
        mp.save_ctx.monitor_label       = WideFromUtf8(mp.spec.label);
        mp.save_ctx.monitor_device      = mp.spec.device;
    }

    // Everything below this point was written, and stays written, in terms of one pipeline's
    // ring/supervisor/save_ctx — these three aliases are pipeline[0]'s (screenshots, the tray
    // tooltip, and the pipe's get_config/set_config stay scoped to pipeline[0].
    // See HandlePipeRequest's all_pipelines parameter.
    // Only the handful of call sites that must fan out to every monitor (BufferController's
    // supervisor list, the save hotkey, toggle_buffer, and shutdown) reach into `pipelines`
    // directly instead of through these aliases.
    Ring&               ring       = pipelines[0]->ring;
    PipelineSupervisor& supervisor = *pipelines[0]->supervisor;
    SaveContext&        save_ctx   = pipelines[0]->save_ctx;

    if (resident) {
        SetAutostart(cfg.engine_autostart);
    }

    // The screenshot worker starts before the pipeline so it's ready the
    // instant a PreEncodeCallback can fire, and the callback itself is installed before
    // supervisor.Start() — SetPreEncodeCallback's contract (supervisor.h) is that it must be set
    // before the first generation exists, and it then survives every later rebuild/reopen since
    // StartSegment() (the one place a Pacer is constructed) reads it fresh each time.
    ScreenshotContext screenshot_ctx;
    screenshot_ctx.fallback_root = FallbackClipsDir();
    screenshot_ctx.last_resorts  = LastResortClipsDirs;
    screenshot_ctx.notify = [&cfg](const wchar_t* event, const LastResort& last_resort) {
        NoticeParams p;
        p.last_resort = last_resort;
        NoteIfProblem(event, p);
        const ToastShow show = ReadLiveConfig(cfg, [event](const Config& c) { return ToastShowFor(c, event); });
        if (show == ToastShow::kPopup && !last_resort.folder.empty()) SpawnAppToast(event, {}, 0, 0, {}, last_resort);
        else SpawnToast(event, show);
    };
    screenshot_ctx.worker = std::thread([&screenshot_ctx] {
        Log::SetThreadName("screenshot");
        ScreenshotWorkerLoop(&screenshot_ctx);
    });
    AutotuneContext autotune_ctx;
    supervisor.SetPreEncodeCallback([&](ICaptureSource& capture, uint32_t slot, const Tick&) {
        if (!screenshot_ctx.requested.exchange(false, std::memory_order_acq_rel)) return;
        ScreenshotPaths paths;
        {
            std::lock_guard<std::mutex> lock(screenshot_ctx.request_mutex);
            paths = screenshot_ctx.pending_paths;
        }
        std::vector<uint8_t> bgra;
        uint32_t              pitch = 0;
        capture.ReadSlotRegionBGRA(slot, 0, 0, capture.Width(), capture.Height(), bgra, pitch);
        capture.ReleaseReadbackStaging();
        // An empty readback goes on to the worker, which reports it: this is the pacer's thread.
        {
            std::lock_guard<std::mutex> lock(screenshot_ctx.job_mutex);
            screenshot_ctx.job_paths     = std::move(paths);
            screenshot_ctx.job_width     = capture.Width();
            screenshot_ctx.job_height    = capture.Height();
            screenshot_ctx.job_row_pitch = pitch;
            screenshot_ctx.job_bgra      = std::move(bgra);
            screenshot_ctx.job_ready     = true;
        }
        screenshot_ctx.job_cv.notify_one();
    });

    // "game" boots the pipeline disarmed (arms once a fullscreen game is in the foreground);
    // Start()'s first build runs either way (supervisor.h). "desktop" is always armed. The "off"
    // mode was removed as redundant with the Instant Replay toggle / set_armed pipe command.
    const bool initial_armed = BufferController::InitialArmed(cfg.capture_mode, cfg.capture_target);

    // The audio hub is shared, so it sleeps only once every pipeline has released its ring (disarmed
    // a whole buffer length: nothing it holds is saveable) and wakes on the first arm. One mutex
    // orders the two: SetArmed sets the armed flag before on_arm takes it, so a suspend that runs
    // after an arm sees that pipeline armed, and one that ran before it is undone by the resume.
    struct AudioSleepGate {
        std::mutex                       mutex;
        AudioTrackHub*                   hub = nullptr;
        std::vector<PipelineSupervisor*> supervisors;
    };
    auto audio_gate = std::make_shared<AudioSleepGate>();
    audio_gate->hub = &audio_hub;
    for (auto& mp : pipelines) audio_gate->supervisors.push_back(mp->supervisor.get());
    auto runtime_restart = std::make_shared<SharedRestart>();
    for (auto& mp : pipelines) {
        if (resident && hwnd)
            mp->supervisor->SetOutageCallback([hwnd] { PostMessageW(hwnd, kOutageMessage, 0, 0); });
        if (resident) {
            const auto problem = [&cfg](const wchar_t* event) {
                NoteIfProblem(event);
                SpawnToast(event, ReadLiveConfig(cfg, [](const Config& c) { return ToastShowFor(c, ToastRow::kProblems); }));
            };
            mp->supervisor->SetEncoderFallbackCallback([problem](const std::string& code) {
                problem(code == IVideoEncoder::kFaultDriverTooOld   ? L"cpu_encoder_old_driver"
                        : IVideoEncoder::NoHardwareEncoder(code) ? L"cpu_encoder_no_encoder"
                                                                 : L"cpu_encoder");
            });
            mp->supervisor->SetRingStorageLostCallback([problem] { problem(L"buffer_storage_lost"); });
            // Quick and non-blocking (spawn, then WM_QUIT to the pump), so the watchdog can call it.
            mp->supervisor->SetEncoderLeakCallback([problem](uint32_t leaked, int strikes, const std::string& auto_preset) {
                Log::Warn("engine            %u encoder sessions leaked after GPU hangs: restarting to free them", leaked);
                EnvironmentValues schedule{{kHangStrikesEnv, std::to_wstring(strikes)}};
                if (!auto_preset.empty()) schedule.emplace_back(kAutoPresetEnv, WideFromUtf8(auto_preset));
                // Its toast comes from the exit path, before those of the recordings the exit ends.
                return EngineSelfRestart("encoder_leaks", std::move(schedule));
            });
            // Every pipeline on the AMD GPU meets a replaced driver at once.
            mp->supervisor->SetRuntimeReplacedCallback([runtime_restart](int strikes) {
                return runtime_restart->Request([strikes] {
                    Log::Warn("engine            the AMD driver was replaced while running: restarting to load its runtime");
                    EnvironmentValues schedule;
                    if (strikes > 0) schedule.emplace_back(kHangStrikesEnv, std::to_wstring(strikes));
                    return EngineSelfRestart("amf_runtime_replaced", std::move(schedule));
                });
            });
        }
        // Rare (a preset change, a verdict held for windows), so the watchdog may raise it.
        mp->supervisor->SetEncoderStateCallback([&events](int preset, bool is_auto, bool overloaded) {
            events.PublishIfActive("encoder", [&](JsonValue& f, JsonValue&) {
                f.Set("preset", preset > 0 ? JsonValue::MakeStr(PresetName(preset)) : JsonValue{});
                f.Set("auto", JsonValue::MakeBool(is_auto));
                f.Set("keeping_up", JsonValue::MakeBool(!overloaded));
            });
        });
        mp->supervisor->SetRingReleaseCallbacks(
            [audio_gate] {
                std::lock_guard<std::mutex> lock(audio_gate->mutex);
                for (PipelineSupervisor* s : audio_gate->supervisors)
                    if (s->Armed() || !s->RingReleased()) return;
                if (!audio_gate->hub->Suspended()) Log::Info("audio  every pipeline released -- audio encoding suspended");
                audio_gate->hub->SetSuspended(true);
            },
            [audio_gate] {
                std::lock_guard<std::mutex> lock(audio_gate->mutex);
                audio_gate->hub->SetSuspended(false);
            });
    }

    supervisor.Start(
        [&](const IVideoEncoder::AccessUnit& au, const Tick& tick) {
            // timedtest only: the resident engine never stops, so recording every tick there grew
            // without bound and reallocated on the tick thread.
            if (timedtest) tick_times.push_back(std::chrono::steady_clock::now());
            ring.Append(au.data, au.size, tick.qpc, tick.index, au.is_keyframe, tick.repeated);  // before UnlockLast
            total_bytes.fetch_add(au.size, std::memory_order_relaxed);
            if (au.is_keyframe) keyframes.fetch_add(1, std::memory_order_relaxed);
            frames.fetch_add(1, std::memory_order_relaxed);
        },
        initial_armed);
    // Every other monitor's pipeline runs the same first build (PipelineSupervisor::
    // Start's own contract) but isn't part of the tick_times/total_bytes/frames/keyframes
    // diagnostics above — those are pipeline[0]-only counters printed at shutdown, not a per-run
    // correctness signal (advisor review).
    for (size_t i = 1; i < pipelines.size(); ++i) {
        MonitorPipeline& mp = *pipelines[i];
        mp.supervisor->Start(
            [&mp](const IVideoEncoder::AccessUnit& au, const Tick& tick) {
                mp.ring.Append(au.data, au.size, tick.qpc, tick.index, au.is_keyframe, tick.repeated);
            },
            initial_armed);
    }

    // Game-mode arming is process-scoped, not monitor-scoped — one
    // BufferController fans SetArmed() out to every pipeline's supervisor together.
    std::vector<PipelineSupervisor*> all_supervisors;
    all_supervisors.reserve(pipelines.size());
    for (auto& mp : pipelines) all_supervisors.push_back(mp->supervisor.get());

    // Usage Logs (crash_upload.h): a game session from the game being named to its end. The
    // controller's worker calls this; the first pipeline says how it was recorded. Declared before
    // the controller, whose destructor can still end a session.
    struct OpenGame {
        std::string exe, group;
        int64_t     start = 0;
        int         saves = 0;
    } open_game;
    const auto total_saves = [&pipelines] {
        int n = 0;
        for (const auto& mp : pipelines) n += mp->save_ctx.save_count.load();
        return n;
    };
    // Ombra's game start and end markers, from the same changes. Before the controller, likewise.
    GameMarkers game_markers(markers, QpcFrequency());
    std::string event_game;  // the game game_start last named; the controller's worker only
    std::vector<SaveContext*> marker_ctxs;
    for (auto& mp : pipelines) marker_ctxs.push_back(&mp->save_ctx);
    // The reach sink's state: under the controller's lock, so it needs none of its own. Before the
    // controller, so a recording hold dropped while it's torn down still finds it.
    ReplayReachState replay_reach;
    BufferController controller(cfg.capture_mode, cfg.capture_target, cfg.capture_target_window,
                                all_supervisors, &games);
    // Events as status reports them (no debounce: an event, unlike a marker, can't be taken back).
    controller.SetReplaySink([&events](bool on) {
        events.PublishIfActive("replay", [on](JsonValue& f, JsonValue&) { f.Set("replay", JsonValue::MakeBool(on)); });
    });
    controller.SetReachSink([&replay_reach, marker_ctxs](bool replay_on, bool recording) {
        ApplyReplayReach(marker_ctxs, replay_reach, replay_on, recording, QpcNow());
    });
    controller.SetBufferingSink([&events](bool on) {
        events.PublishIfActive("buffering", [on](JsonValue& f, JsonValue&) { f.Set("buffering", JsonValue::MakeBool(on)); });
    });
    controller.SetGameSessionSink(
        [&, total_saves](const std::wstring& exe_path, const std::wstring& game_name, int64_t at) {
            // An empty name means "no game", so a game whose name cleans to nothing still gets one.
            const std::string label =
                exe_path.empty() ? std::string() : CleanMarkerLabel(NarrowUtf8(game_name)).value_or("Game");
            game_markers.Update(label, at, MarkerReachAt(marker_ctxs, at).oldest_qpc);
            const auto game_event = [&events](const char* name, const std::string& game) {
                events.PublishIfActive(name, [&game](JsonValue& f, JsonValue&) { f.Set("game", JsonValue::MakeStr(game)); });
            };
            if (!event_game.empty()) game_event("game_end", event_game);
            event_game = exe_path.empty() ? std::string() : game_name.empty() ? "Game" : NarrowUtf8(game_name);
            if (!event_game.empty()) game_event("game_start", event_game);
            if (!resident) return;
            const int64_t now = static_cast<int64_t>(std::time(nullptr));
            if (!open_game.exe.empty()) {
                crash_upload::GameSession s;
                s.start = open_game.start;
                s.end   = now;
                s.saves = total_saves() - open_game.saves;
                s.exe   = open_game.exe;
                s.group = open_game.group;
                const PipelineParams p = supervisor.CurrentParams();
                if (p.fps) {  // built at least once
                    s.encoder = BackendName(supervisor.CurrentEncodeAdapter().backend);
                    s.codec   = VideoCodecName(p.codec);
                    s.width   = p.picture_width;
                    s.height  = p.picture_height;
                    s.fps     = p.fps;
                }
                crash_upload::RecordGameSession(s);
            }
            const size_t slash = exe_path.find_last_of(L"\\/");
            std::wstring entry_key;
            if (!exe_path.empty()) games.Classify(exe_path, nullptr, &entry_key);
            open_game = {exe_path.empty() ? std::string() : NarrowUtf8(exe_path.substr(slash == std::wstring::npos ? 0 : slash + 1)),
                         crash_upload::GameSessionGroup(entry_key), now, total_saves()};
        });
    controller.SetGameReadySink([&cfg](const std::wstring& game) {
        const ToastShow show = ReadLiveConfig(cfg, [](const Config& c) { return ToastShowFor(c, L"buffer_ready"); });
        if (show != ToastShow::kPopup) return SpawnToast(L"buffer_ready", show);
        SaveToastInfo what;
        SetToastGame(what, game);
        SetToastHotkey(what, g_foreground_game.BoundTo("hotkeys.save_replay"));
        SpawnInfoToast(L"buffer_ready", what);
    });
    controller.SetForegroundGameSink([](const std::wstring& name) { g_foreground_game.Publish(name); });
    controller.SetGameProcessSink([](const std::wstring& exe, const std::wstring& name, DWORD pid) {
        g_addon_triggers.Publish(exe, NarrowUtf8(name), pid);
    });
    controller.Start();
    // On the pump thread, the one the window procedure runs on, so no change is missed between these.
    controller.SetDisplayOff(g_display_off.load(std::memory_order_relaxed));
    g_controller_for_display.store(&controller, std::memory_order_release);
    for (auto& mp : pipelines) mp->save_ctx.controller = &controller;

    // Audio target watcher: the only thread that starts, stops or retargets any source's
    // AudioCapture, so a WASAPI client is never torn down from another thread (the cross-thread
    // audio teardown shape of the concurrent-audio-pin crash). It also applies a
    // new audio.sources list (set_config posts it to audio_control): DiffAudioSources says which
    // captures close, reopen or open; the rest keep running and the hub keeps their tracks. It polls
    // rather than subscribing to BufferController or process events. Each poll a source's wanted
    // capture is WantedSourceCapture (audio_targets.h): nothing while switched off, its own endpoint for
    // plain Desktop and the mic, and for a target source whatever its target allows. The detected
    // game is checked every second; a process snapshot for exe targets is taken every 3 s (OBS's
    // application-audio capture retries on the same RECONNECT_INTERVAL). A target that isn't
    // running records nothing (only/game_only) or the whole desktop (all_except), never a
    // duplicate desktop mix. The holes this leaves stay in sync because the hub places audio by QPC
    // (AudioTrackHub::Append).
    std::atomic<bool> audio_target_watcher_running{true};
    std::thread audio_target_watcher([&audio_sources, &audio_hub, &audio_control, &controller,
                                      &audio_target_watcher_running, start_audio_source,
                                      make_audio_runtime]() {
            Log::SetThreadName("audio-watch");
            using C = AudioTargetCapture;
            // The decision/next-state logic itself (WantedSourceCapture, DecideTargetWatcherAction,
            // NextTargetWatcherState, DiffAudioSources) is pure and unit-tested headless
            // (tests/audio_tests.cpp, config_tests.cpp) -- this loop only owns the actual WASAPI
            // Stop()/Start()/StartProcessLoopback() I/O and logging around it.
            auto exe_targeted = [](const AudioSourceSpec& spec) {
                return AudioSourceHasTarget(spec.kind, spec.mode) && spec.mode != "game_only";
            };
            auto publish = [&] {
                std::vector<AudioSourceBoard::Entry> entries;
                std::vector<TargetWatcherState>      watch;
                for (const auto& rt : audio_sources) {
                    entries.push_back({rt->spec.id, rt->spec.mode, AudioSourceHasTarget(rt->spec.kind, rt->spec.mode),
                                       rt->spec.enabled, rt->slot});
                    watch.push_back(rt->watch);
                }
                audio_control.board.Init(std::move(entries), std::move(watch));
            };
            // A new list: close what went away or changed target, tell the hub, open what's new.
            // Returns whether a process snapshot is needed now (an exe target with no pid yet).
            auto apply_sources = [&](std::vector<AudioSourceSpec> next) {
                std::vector<AudioSourceSpec> before;
                for (const auto& rt : audio_sources) before.push_back(rt->spec);
                const AudioSourcesDiff diff = DiffAudioSources(before, next);
                for (size_t i : diff.removed) audio_sources[i]->capture.Stop();
                for (size_t k = 0; k < next.size(); ++k) {
                    if (!diff.reopen[k]) continue;
                    AudioSourceRuntime& rt = *audio_sources[static_cast<size_t>(diff.old_index[k])];
                    rt.capture.Stop();
                    rt.watch   = {};  // as at startup: the next poll opens it fresh
                    rt.exe_pid = 0;
                }
                const std::vector<size_t> slots = audio_hub.SetSources(TrackSourcesFrom(next));
                std::vector<std::unique_ptr<AudioSourceRuntime>> runtimes;
                size_t added = 0, reopened = 0;
                for (size_t k = 0; k < next.size(); ++k) {
                    if (diff.old_index[k] < 0) {
                        runtimes.push_back(make_audio_runtime(next[k], slots[k]));
                        ++added;
                    } else {
                        runtimes.push_back(std::move(audio_sources[static_cast<size_t>(diff.old_index[k])]));
                        runtimes.back()->spec = next[k];
                        reopened += diff.reopen[k] ? 1 : 0;
                    }
                }
                const bool first = audio_sources.empty();
                audio_sources = std::move(runtimes);  // removed runtimes die here, their captures stopped
                publish();
                if (!first) {
                    Log::Info("audio  sources applied live: %zu running, %zu added, %zu removed, %zu reopened, %zu tracks",
                              audio_sources.size(), added, diff.removed.size(), reopened, audio_hub.TrackCount());
                }
                return std::any_of(audio_sources.begin(), audio_sources.end(),
                                   [&](const auto& rt) { return exe_targeted(rt->spec) && rt->exe_pid == 0; });
            };

            constexpr int  kSnapshotEveryPolls = 3;
            constexpr auto kPollInterval       = std::chrono::milliseconds(1000);
            // Every capture is closed while the display is off and every output silent
            // (AudioStandbyGate): an open WASAPI stream blocks Modern Standby's low-power idle. The
            // peak-meter probe needs COM on this thread and opens no stream, so it can tell when sound
            // returns while nothing is captured. Audio is placed by QPC, so the hole this leaves is the
            // same kind a missing target leaves.
            struct ComScope {
                ComScope() { hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED); }
                ~ComScope() { if (SUCCEEDED(hr)) CoUninitialize(); }
                HRESULT hr;
            } com;
            AudioStandbyGate    standby_gate;
            OutputActivityProbe output_probe;
            bool                standby = false;
            for (int poll = 0; audio_target_watcher_running.load(std::memory_order_acquire); ++poll) {
                bool snapshot_now = poll % kSnapshotEveryPolls == 0;
                if (auto next = audio_control.Take()) snapshot_now = apply_sources(std::move(*next)) || snapshot_now;
                // Every ring released (Game mode waiting, or a long time disarmed): nothing keeps this audio, so
                // no stream stays open, the mic's in-use indicator included. Arming clears it and the wait
                // below notices, so capture is back about when the first video frame is.
                const bool unwanted = audio_hub.Suspended();
                audio_control.board.SetPaused(unwanted);
                // Only read the meters when the answer matters (display off, captures wanted): the probe walks
                // every audio session. Otherwise the gate resets.
                const bool may_hold = !unwanted && g_display_off.load(std::memory_order_relaxed);
                standby = standby_gate.Update(may_hold, may_hold && (FAILED(com.hr) || output_probe.Audible()));
                const bool any_exe_target = std::any_of(audio_sources.begin(), audio_sources.end(),
                                                        [&](const auto& rt) { return exe_targeted(rt->spec); });
                if (any_exe_target && snapshot_now) {
                    const std::vector<RunningProcess> processes = SnapshotProcesses();
                    for (auto& rt : audio_sources) {
                        if (exe_targeted(rt->spec)) rt->exe_pid = FindTargetRootPid(processes, WideFromUtf8(rt->spec.target));
                    }
                }

                for (size_t i = 0; i < audio_sources.size(); ++i) {
                    AudioSourceRuntime&    rt   = *audio_sources[i];
                    const AudioSourceSpec& spec = rt.spec;
                    const bool  enabled = spec.enabled;
                    const DWORD pid = !AudioSourceHasTarget(spec.kind, spec.mode) ? 0
                                      : spec.mode == "game_only"                   ? controller.CurrentGamePid()
                                                                                   : rt.exe_pid;
                    const C     want = WantedSourceCapture(enabled && !standby && !unwanted, spec.kind, spec.mode, pid);
                    const DWORD want_pid = (want == C::kTargetOnly || want == C::kAllExceptTarget) ? pid : 0;
                    TargetWatcherState& cur = rt.watch;
                    if (cur.started && rt.capture.StreamLost()) {
                        Log::Info("audio source \"%s\": process-loopback stream lost, starting it again", spec.id.c_str());
                        cur.started = false;  // Decide acts; a failed restart falls into its usual retry
                    }
                    const TargetWatcherDecision decision =
                        DecideTargetWatcherAction(cur, want, want_pid, poll, kSnapshotEveryPolls);
                    if (!decision.act) continue;

                    rt.capture.Stop();
                    bool activation_failed = false;
                    if (want == C::kTargetOnly || want == C::kAllExceptTarget) {
                        const bool exclude = want == C::kAllExceptTarget;
                        activation_failed = !rt.capture.StartProcessLoopback(rt.cb, ProcessLoopbackTarget{pid, exclude});
                        if (activation_failed && !decision.retrying) {
                            Log::Warn("audio source \"%s\": process-loopback activation failed for pid "
                                      "%lu, retrying every 3 s", spec.id.c_str(),
                                      static_cast<unsigned long>(pid));
                        }
                    }
                    const TargetWatcherState next = NextTargetWatcherState(want, want_pid, activation_failed);
                    // kAllDesktop is the source's own endpoint: its configured render device's
                    // loopback, or the microphone (start_audio_source).
                    if (next.capture == C::kAllDesktop) start_audio_source(rt.capture, spec, rt.cb);
                    audio_control.board.SetWatch(i, next);
                    if (decision.retrying && next.failed_pid != 0) {
                        // Still failing: the fallback is already what's running, so don't log it again.
                        cur = next;
                        continue;
                    }
                    const char* capturing = (spec.kind == "input" && next.capture == C::kAllDesktop)
                                                ? "microphone" : AudioTargetCaptureName(next.capture);
                    Telemetry::Event("audio_source", "id=%s kind=%s mode=%s target=%s pid=%lu enabled=%d display_off=%d rings_released=%d capturing=%s",
                                     spec.id.c_str(), spec.kind.c_str(), spec.mode.c_str(),
                                     spec.target.c_str(), static_cast<unsigned long>(pid), enabled ? 1 : 0,
                                     standby ? 1 : 0, unwanted ? 1 : 0, capturing);
                    cur = next;
                }

                // Short slices so shutdown and a new source list are picked up promptly (same
                // pattern as GpuLoadWatcher).
                auto slept = std::chrono::milliseconds(0);
                while (slept < kPollInterval && audio_target_watcher_running.load(std::memory_order_acquire) &&
                       !audio_control.HasPending()) {
                    auto slice = (std::min)(std::chrono::milliseconds(200), kPollInterval - slept);
                    std::this_thread::sleep_for(slice);
                    slept += slice;
                    // Held: sound or the display coming back reopens the captures now, not up to a second
                    // later, so the start of what you put your earphones on to hear is still recorded.
                    if (standby && (!g_display_off.load(std::memory_order_relaxed) ||
                                    (FAILED(com.hr) || output_probe.Audible())))
                        break;
                    if (audio_hub.Suspended() != unwanted) break;
                }
            }
        });

    // Declared after everything the probe reads, so it is destroyed first on any exit path.
    std::unique_ptr<TelemetrySampler> telemetry_sampler;
    if (resident || timedtest) {
        telemetry_sampler = std::make_unique<TelemetrySampler>([&]() {
            EngineSample s;
            s.armed     = supervisor.Armed();
            // Only while armed for a game: the controller keeps the name after a disarm for saves,
            // but a sample naming a game for hours after it closed would mislead every reader.
            s.game_pid  = controller.CurrentGamePid();
            s.game      = s.game_pid ? NarrowUtf8(controller.CurrentGameFolder()) : std::string{};
            s.pipelines = static_cast<uint32_t>(pipelines.size());
            for (const auto& mp : pipelines) {
                s.video_ring_bytes    += mp->ring.LiveBytes();
                s.video_ring_committed += mp->ring.CommittedBytes();
                s.video_ring_capacity += mp->ring.Capacity();
                s.ticks.Add(mp->supervisor->LifetimeCounters());
                s.rebuilds           += mp->supervisor->RebuildCount();
                s.resolution_changes += mp->supervisor->ResolutionChangeCount();
                s.saves              += static_cast<uint64_t>(mp->save_ctx.save_count.load());
            }
            s.audio_sources    = static_cast<uint32_t>(audio_hub.SourceCount());
            s.audio_ring_bytes = audio_hub.LiveBytes();
            const AudioTrackHub::Losses lost = audio_hub.GetLosses();
            s.audio_dropped_frames = lost.overrun_frames + lost.failed_frames;
            s.audio_late_frames    = lost.late_frames;
            s.audio_encoder_errors = lost.encoder_errors;
            return s;
        });
    }
    Telemetry::Event("engine_start",
                     "mode=%s monitors=%zu audio_sources=%zu fps=%u bitrate_kbps=%u buffer_s=%.0f "
                     "storage=%s codec=%s resident=%d",
                     cfg.capture_mode.c_str(), pipelines.size(), all_sources.size(), fps,
                     bitrate_kbps, buffer_seconds, cfg.buffer_storage.c_str(),
                     cfg.encode_video_codec.c_str(), resident ? 1 : 0);

    if (initial_armed) {
        const auto params = supervisor.CurrentParams();
        std::printf("  seq params     %zu bytes, %ux%u\n", params.codec_header.size(), params.width,
                    params.height);
    } else {
        std::printf("  capture        when=%s what=%s — booted disarmed, waiting for the target\n",
                    cfg.capture_mode.c_str(), cfg.capture_target.c_str());
    }

    // Tray icon + "Open Settings"/"Exit" menu, resident mode only (timedtest
    // has no window to host Shell_NotifyIconW on). Built after the controller so the
    // startup tooltip can report the real initial armed state rather than a guess.
    std::unique_ptr<Tray> tray;
    if (resident) {
        SetUiLanguage(cfg.ui_language);  // the tooltip below; the menu follows changes on each open
        tray = std::make_unique<Tray>(hwnd, kTrayCallbackMessage, [] { PostQuitMessage(0); },
                                      cfg.ui_accent, cfg.ui_theme);
        g_tray_for_wndproc = tray.get();
        tray->SetTooltip(TrayTooltip(controller.UserEnabled()));
    }

    // Started only now, after supervisor/controller are up: an earlier get_status request would
    // have been answered against a PipelineSupervisor that doesn't exist yet. A client that races
    // ombra.exe startup (ombra-ui spawning it) already has to retry ERROR_FILE_NOT_FOUND —
    // pipetest proved that path — so starting the pipe later doesn't add a new failure mode, only
    // narrows the "listening but pipeline not ready" window to nothing.
    if (resident) {
        // get_schema/get_config/set_config/get_status/save_now — the actual
        // logic lives in HandlePipeRequest (engine_pipe.h), which tests/engine_pipe_tests.cpp drives
        // directly. cfg/supervisor/controller/save_ctx all outlive the pipe server (it's stopped
        // before any of them starts tearing down, see the shutdown sequence below).
        memory_layout.sizing          = ring_sizing;
        memory_layout.video_pipelines = pipelines.size();
        memory_layout.audio_sources   = all_sources.size();
        memory_layout.file_backed     = (cfg.buffer_storage == "file");
        auto handle = [&](const JsonValue& req, PipeSurface surface, const PipeCaller* caller) {
            return HandlePipeRequest(req, cfg, supervisor, controller, save_ctx, gpu_summary,
                                      tray.get(), &screenshot_ctx, &autotune_ctx, &pipelines,
                                      &raw_config, &memory_layout, &audio_control,
                                      ReplayFeedback(cfg, surface == PipeSurface::kApi ? WideFromUtf8(caller->app) : std::wstring{}),
                                      surface, &pipe_api, caller);
        };
        pipe_server = std::make_unique<PipeServer>(
            [handle](const JsonValue& req, const PipeCaller& caller) {
                return handle(req, PipeSurface::kInternal, &caller);
            },
            [handle](const JsonValue& req, const PipeCaller& caller) {
                return handle(req, PipeSurface::kApi, &caller);
            },
            nullptr, &events);
        // Installed add-ons cost nothing until one runs: no thread, no handle (addon_host.h).
        addon_host = std::make_unique<AddonHost>(
            [server = pipe_server.get()](HANDLE pipe, PipeCaller caller) { return server->ServeAddon(pipe, std::move(caller)); },
            [&cfg] { return ResolveOutputRoot(ReadLiveConfig(cfg, [](const Config& c) { return c.output_root; })); },
            // The run's end, named after the add-on like an app's toast; a cancel was the user's own.
            // A run the user didn't pick (a game's, a saved clip's) tells only of a failure.
            [&cfg](const std::string&, const AddonRunEnd& end) {
                if (end.cancelled || ((end.game || end.on_save) && end.exit_code == 0)) return;
                const wchar_t* event = !end.written.empty() ? L"addon_saved"
                                       : end.exit_code == 0 ? L"addon_done"
                                                            : L"addon_failed";
                NoticeParams p;
                p.app    = WideFromUtf8(end.name);
                p.reason = WideFromUtf8(end.reason);
                NoteIfProblem(event, p);
                const ToastShow show = ReadLiveConfig(cfg, [event](const Config& c) { return ToastShowFor(c, event); });
                if (show == ToastShow::kPopup)
                    SpawnAppToast(event, WideFromUtf8(end.name), 0, 0, WideFromUtf8(end.reason), {}, {}, end.icon);
                else SpawnToast(event, show);
            });
        addon_host->SetDevEnabled([&cfg] { return ReadLiveConfig(cfg, [](const Config& c) { return c.developer_addons; }); });
        addon_host->SetLanguage([&cfg] { return ResolveUiLanguage(ReadLiveConfig(cfg, [](const Config& c) { return c.ui_language; })); });
        addon_host->SetEvents(&events);
        addon_host->SetStoredSettings(raw_config.at("addons"));
        addon_host->SetDroppedFrames([&pipelines]() -> std::optional<double> {
            const int64_t from = QpcNow() - static_cast<int64_t>(kDroppedSeconds * static_cast<double>(QpcFrequency()));
            std::optional<double> dropped;  // a ring that isn't recorded into has nothing that new
            for (const auto& mp : pipelines)
                if (const FrameHealth h = mp->ring.GetFrameHealth(from); h.frames > 0)
                    dropped = dropped.value_or(0) + static_cast<double>(h.dropped);
            return dropped;
        });
        pipe_server->SetConnectionEnded([&app_clips, host = addon_host.get()](uint64_t connection) {
            app_clips.Release(connection);
            host->HoldPanels(connection, false);
        });
        pipe_server->SetAddonHello([host = addon_host.get()](const PipeCaller& caller, JsonValue& resp) {
            host->AddHelloFields(caller, resp);
        });
        // An isolated instance (OMBRA_HOME) puts nothing on the user's screen.
        if (!Instance().isolated) {
            addon_host->SetPanelProcess(
                [](HANDLE feed) -> HANDLE {
                    const std::wstring ui_path = ResolveOmbraUiExePath();
                    if (ui_path.empty()) return nullptr;
                    return StartUi(ui_path, L"--panels " + std::to_wstring(reinterpret_cast<uintptr_t>(feed)), {feed});
                },
                // Those the user hasn't placed go in a corner the toasts don't use.
                [&cfg](PanelFeed& feed) {
                    const std::string toasts = ReadLiveConfig(cfg, [](const Config& c) { return c.ui_toast_position; });
                    for (PanelFeed::Item& item : feed.panels)
                        if (item.spot.empty()) item.spot = toasts == "top_left" ? "top_right" : "top_left";
                });
        }
        addon_host->SetBundledRoot(BundledAddonsRoot());
        addon_host->Scan();
        // After Scan: it may queue a sync, which mustn't find no add-ons yet.
        addon_host->SetHudLayout(ParseHudLayout(cfg_result.raw.at("ui.hud_layout")));
        addon_host->SetPanelsOn(ReadLiveConfig(cfg, [](const Config& c) { return c.ui_panels; }));
        g_addon_triggers.Attach(addon_host.get());
        controller.SetFrontChangedSink([host = addon_host.get()] { host->FrontChanged(); });
        pipe_api.addons = addon_host.get();
        addon_catalog   = std::make_unique<AddonCatalogService>(*addon_host);
        pipe_api.addon_catalog = addon_catalog.get();
        // A failed Start() here means another ombra.exe instance already owns the pipe's single-
        // instance mutex (pipe.cpp) — i.e. this IS the "Ombra is already running" case, not merely
        // "no pipe available". The message says so explicitly rather than the more generic wording
        // a first read might expect.
        if (!pipe_server->Start(instance_lock)) {
            StopAsSecondInstance("could not start the pipe server — another " OMBRA_PRODUCT_NAME
                                 " engine instance is very likely already running (see the log for the exact reason)");
        }
        // GPU drivers and anything injected have loaded by now: make sure the crash filter is still ours.
        crash::RecheckFilter();
        std::printf("  pipe           listening on %ls\n", Instance().pipe_name.c_str());
        Log::Info("pipe listening on %ls%s", Instance().pipe_name.c_str(),
                  Instance().isolated ? " (isolated instance, OMBRA_HOME)" : "");
    }

    // Every hotkey goes through one HotkeyRegistry so Settings can rebind them, change the backend
    // and suspend them live (hotkeys.h). An unknown backend or an unparseable spec falls back to
    // the default with a warning: a config typo shouldn't take down an always-resident recorder.
    // Alt+F10 is also ShadowPlay's save hotkey and Alt+Z the NVIDIA overlay's, so under auto
    // RegisterHotKey losing those combos and the binding falling back to polling is the common
    // case, not a failure. A binding that registers under no backend is logged and reported in
    // get_status ("hotkeys"), never fatal: the recorder still works without it.
    bool backend_known = true;
    const HotkeyPolicy backend_policy = ParseHotkeyPolicy(cfg.hotkeys_backend, &backend_known);
    if (!backend_known) {
        Log::Warn("config hotkeys.backend: unknown value \"%s\" — falling back to auto",
                  cfg.hotkeys_backend.c_str());
    }
    // One press saves every monitor's buffer (N entries, N files).
    std::vector<SaveContext*> all_save_ctxs;
    all_save_ctxs.reserve(pipelines.size());
    for (auto& mp : pipelines) all_save_ctxs.push_back(&mp->save_ctx);

    // Shared by the hotkeys and the tray menu.
    const auto save_clip = [&] {
        SaveReplay(all_save_ctxs, ReplayFeedback(cfg));
    };
    const auto toggle_replay = [&] {
        // The Instant Replay switch, not the pipelines' armed state: while waiting for a game the
        // pipelines are disarmed but the switch is on, and this must turn it off.
        const bool next_armed = controller.ToggleUserEnabled();
        if (tray) tray->SetTooltip(TrayTooltip(next_armed));
        SpawnToast(next_armed ? L"buffer_on" : L"buffer_off",
                   ReadLiveConfig(cfg, [](const Config& c) { return ToastShowFor(c, ToastRow::kBuffer); }));
    };
    if (tray) {
        TrayMenuActions menu;
        menu.state = [&, menu_language = cfg.ui_language]() mutable {
            TrayMenuState s;
            std::string language;
            s.replay_on = controller.UserEnabled();
            s.recording = supervisor.Armed();
            const RecordingDown down = RecordingDownNow(all_save_ctxs);
            s.down     = down.displays;
            s.down_gpu = down.gpu;
            s.game    = s.recording ? controller.CurrentGameFolder() : std::wstring();
            if (Updater* u = g_updater_for_engine.load()) {
                const Updater::Status us = u->GetStatus();
                if (us.state == "ready") s.update_ready = WideFromUtf8(us.latest);
            }
            ReadLiveConfig(cfg, [&](const Config& c) {
                s.buffer_seconds = c.buffer_seconds;
                s.theme          = c.ui_theme;
                s.save_hotkey    = WideFromUtf8(c.hotkeys_save_replay);
                s.toggle_hotkey  = WideFromUtf8(c.hotkeys_toggle_buffer);
                s.overlay_hotkey = WideFromUtf8(c.hotkeys_overlay);
                language         = c.ui_language;
                return 0;
            });
            // The menu is built right after, in this language. Loaded only when the setting
            // changed: a switch maps ombra-ui.exe for a moment and parses one file.
            if (language != menu_language) {
                SetUiLanguage(language);
                menu_language = language;
            }
            return s;
        };
        menu.install_update = [] {
            if (Updater* u = g_updater_for_engine.load()) u->RequestInstall(nullptr);
        };
        menu.save_clip     = save_clip;
        menu.toggle_replay = toggle_replay;
        menu.clips_folder  = [&] {
            return ResolveOutputRoot(ReadLiveConfig(cfg, [](const Config& c) { return c.output_root; }));
        };
        tray->SetMenuActions(std::move(menu));
    }

    crash_upload::Worker crash_uploader;
    // The daily usage Log's counts (crash_upload.h), from the same sources as the telemetry probe
    // but kept whether or not resource tracking is on.
    crash_uploader.SetUsageProbe({[&] {
                                      crash_upload::UsageCounters c;
                                      c.armed = supervisor.Armed();
                                      for (const auto& mp : pipelines) {
                                          c.ticks.Add(mp->supervisor->LifetimeCounters());
                                          c.rebuilds += mp->supervisor->RebuildCount();
                                          c.faults += mp->supervisor->FaultCount();
                                          c.resolution_changes += mp->supervisor->ResolutionChangeCount();
                                          c.saves += static_cast<uint64_t>(mp->save_ctx.save_count.load());
                                          c.ring_committed += mp->ring.CommittedBytes();
                                      }
                                      const AudioTrackHub::Losses lost = audio_hub.GetLosses();
                                      c.audio_dropped_frames = lost.overrun_frames + lost.failed_frames;
                                      c.audio_late_frames    = lost.late_frames;
                                      c.audio_encoder_errors = lost.encoder_errors;
                                      double ws_mb = 0;
                                      GetProcessRssMb(ws_mb, c.private_mb);
                                      return c;
                                  },
                                  [&](crash_upload::DayRun& r) {
                                      r.settings = crash_upload::UsageSettings(
                                          ReadLiveConfig(cfg, [](const Config& c) { return SerializeConfigFlat(c); }));
                                      r.monitors      = static_cast<uint32_t>(pipelines.size());
                                      r.audio_sources = static_cast<uint32_t>(audio_hub.SourceCount());
                                  }});
    if (resident && hwnd) crash_uploader.Start();  // refuses an isolated instance

    // The controller's PID covers a game it records; Instant Replay off or a One-window target
    // records none, so the open windows are also checked against the Games list.
    const auto game_running = [&controller, &games] {
        if (controller.CurrentGamePid() != 0) return true;
        const auto is_game = games.GameFilter();
        for (const WindowCandidate& w : SnapshotTargetWindows())
            if (!w.image_path.empty() && is_game(w.image_path)) return true;
        return false;
    };

    // What says that recording is down (conditions.h OutageNotices). The hourly limit is this run's:
    // the restart that frees leaked encoders starts it over.
    if (resident && hwnd) {
        g_outage_step = [&, notices = OutageNotices(), all_down = false]() mutable {
            const RecordingDown down = RecordingDownNow(all_save_ctxs);
            // A display is back: a toast still saying nothing records is wrong now.
            if (all_down && !down.displays.All()) CloseOutageToast();
            all_down = down.displays.All();
            const auto step = notices.Tick(down, std::chrono::steady_clock::now(), game_running);
            if (!down.displays.Any() && !down.settling) {
                KillTimer(hwnd, kOutageTimerId);
                CloseOutageToast();
                return;
            }
            // Past the threshold a step only waits for a game to start, which lists every window.
            SetTimer(hwnd, kOutageTimerId, down.settling || down.Seconds() < 12 ? 1000 : 5000, nullptr);
            const bool some = down.displays.Partial();
            const wchar_t* event = some ? (down.gpu ? L"recording_down_some_gpu" : L"recording_down_some")
                                        : (down.gpu ? L"recording_down_gpu" : L"recording_down");
            NoticeParams params;
            if (some) params.displays_down = down.displays;
            if (step.note) NoteIfProblem(event, params);
            if (!step.popup) return;
            const ToastShow show = ReadLiveConfig(cfg, [](const Config& c) { return ToastShowFor(c, ToastRow::kProblems); });
            if (some && show == ToastShow::kPopup) SpawnAppToast(event, {}, 0, 0, {}, {}, down.displays);
            else SpawnToast(event, show);
        };
        PostMessageW(hwnd, kOutageMessage, 0, 0);  // an outage that began before the step existed
    }

    // Updates (update.h): resident, non-isolated engines only; Start() refuses an isolated one.
    std::unique_ptr<Updater> updater;
    if (resident && hwnd && !Instance().isolated) {
        Updater::Hooks hooks;
        hooks.check_enabled = [&] { return ReadLiveConfig(cfg, [](const Config& c) { return c.updates_check; }); };
        hooks.auto_install  = [&] { return ReadLiveConfig(cfg, [](const Config& c) { return c.updates_auto_install; }); };
        hooks.gate          = [&] {
            ApplyGate g;
            LASTINPUTINFO lii{sizeof(lii)};
            if (GetLastInputInfo(&lii)) g.idle_ms = GetTickCount() - lii.dwTime;
            QUERY_USER_NOTIFICATION_STATE quns{};
            if (SUCCEEDED(SHQueryUserNotificationState(&quns)))
                g.busy_fullscreen = quns == QUNS_BUSY || quns == QUNS_RUNNING_D3D_FULL_SCREEN ||
                                    quns == QUNS_PRESENTATION_MODE;
            g.game_running = game_running();
            for (const auto& mp : pipelines)
                if (mp->save_ctx.save_in_flight.load() || ClipsOpen(&mp->save_ctx)) g.save_in_flight = true;
            g.other_ombra_processes = OtherOmbraProcessRunning();
            return g;
        };
        // The shutdown command's path: quit the pump, then the normal teardown (pipe, tray, hotkeys).
        hooks.request_exit = [hwnd] {
            if (!QuitEngineLoop()) PostMessageW(hwnd, WM_CLOSE, 0, 0);
        };
        // Add-on updates, only as often as Ombra's own: catalog add-ons that may update by
        // themselves do, and link add-ons' latest releases are looked up (the Add-ons tab's "Update").
        if (AddonCatalogService* catalog = addon_catalog.get())
            hooks.after_check = [catalog, &cfg] {
                catalog->CheckUpdates(ReadLiveConfig(cfg, [](const Config& c) { return c.updates_addons; }));
                catalog->CheckLinkReleases();
            };
        updater = std::make_unique<Updater>(std::move(hooks));
        g_updater_for_engine = updater.get();
        updater->Start();
    }

    std::vector<HotkeyActionSpec> hotkey_actions;
    hotkey_actions.push_back({1, "hotkeys.save_replay", "Alt+F10", save_clip});
    hotkey_actions.push_back({2, "hotkeys.screenshot", "Alt+F1", [&] {
        const auto [root, per_game] = ReadLiveConfig(cfg, [](const Config& c) {
            return std::pair(c.output_root, c.output_per_game_folders);
        });
        RequestScreenshot(&screenshot_ctx, &supervisor, &controller, root, per_game, L"out\\ombra_shot.png");
    }});
    // No default_spec for the buffer toggle and Record: an unparseable one binds nothing rather than a
    // combo that another action may hold.
    hotkey_actions.push_back({3, "hotkeys.toggle_buffer", "", toggle_replay});
    // The user's own recording, from now or from the Record card's last "N s ago" pick
    // (record.start_back); pressed again, it stops. Never waits: this is the pump.
    hotkey_actions.push_back({5, "hotkeys.toggle_record", "", [&] {
        if (!recordings.List(kUserRecordingApp).empty()) {
            recordings.Stop(kUserRecordingApp, 0);
            return;
        }
        RecordRequest request;
        request.start_qpc = QpcNow();
        if (ReadLiveConfig(cfg, [](const Config& c) { return c.record_start_back; }))
            request.before_seconds = kRecordStartBackSeconds;
        StartHeldRecording(recordings, controller, all_save_ctxs, kUserRecordingApp, std::move(request),
                           pipe_api.user_record_feedback());
    }});
    // A bookmark: a chapter at this moment in whatever file covers it (save.h PlaceBookmark).
    hotkey_actions.push_back({6, "hotkeys.bookmark", "", [&] {
        const BookmarkResult r = PlaceBookmark(all_save_ctxs, QpcNow());
        const wchar_t* event = r == BookmarkResult::kAdded     ? L"bookmark_added"
                               : r == BookmarkResult::kNoFootage ? L"bookmark_nothing"
                                                                 : L"bookmark_full";
        NoteIfProblem(event);
        const ToastShow show = ReadLiveConfig(cfg, [event](const Config& c) { return ToastShowFor(c, event); });
        if (show != ToastShow::kNothing) SpawnToast(event, show);
    }});
    // Opens ombra-ui's overlay (spawning ombra-ui.exe if it isn't running) or closes it.
    hotkey_actions.push_back({4, "hotkeys.overlay", "Alt+Z", [&] {
        if (tray) tray->ToggleOverlay();
    }});
    WindowHotkeys hotkeys(std::move(hotkey_actions), backend_policy);
    // Before registering: WM_HOTKEY goes to this window, so a press during the tray menu isn't lost.
    if (hwnd && !Instance().isolated) hotkeys.SetNotifyWindow(hwnd);
    // An isolated instance (OMBRA_HOME) binds no global hotkeys: it would answer
    // Alt+Z/Alt+F10 alongside the real engine. Unpublished below, so set_config can't bind them either.
    if (!Instance().isolated) {
        hotkeys.RequestBindings(backend_policy, HotkeySpecsFromConfig(cfg));
        hotkeys.ApplyPending();
    }
    for (const auto& b : hotkeys.Status().bindings) {
        if (b.ok) std::printf("  hotkey         %-22s %s via %s\n", b.key.c_str(), b.spec.c_str(), b.backend.c_str());
        else      std::printf("  hotkey         %-22s %s FAILED to register\n", b.key.c_str(), b.spec.c_str());
    }
    if (hwnd && !Instance().isolated) {
        g_hotkeys_for_wndproc = &hotkeys;
        g_hotkeys_for_engine  = &hotkeys;
    }
    g_foreground_game.Attach(&hotkeys);

    // timedtest only: a timer thread ends the run after total_seconds, keeping [total_seconds]
    // usable as a scriptable test harness even though the pump thread is blocked in GetMessage
    // rather than polling. PostQuitMessage only affects the calling thread's own queue, so from
    // this separate thread the quit has to be posted explicitly at the pump thread's id.
    // resident's equivalent is EngineConsoleCtrlHandler (Ctrl+C) and the tray's
    // "Exit" — both eventually funnel into the same PostThreadMessage(..., WM_QUIT, ...)/
    // DestroyWindow -> WM_DESTROY -> PostQuitMessage path.
    const DWORD pump_tid = GetCurrentThreadId();
    std::thread timeout_thread;
    if (timedtest) {
        timeout_thread = std::thread([&] {
            std::this_thread::sleep_for(std::chrono::duration<double>(total_seconds));
            PostThreadMessage(pump_tid, WM_QUIT, 0, 0);
        });
    }
    if (resident) {
        SetEngineLoopThread();
        SetConsoleCtrlHandler(EngineConsoleCtrlHandler, TRUE);
    }

    // 250ms progress print (timedtest only), moved off the pacer thread (see the comment on the
    // atomics above) and now off a polling sleep loop too, onto a timer delivered through the same
    // pump.
    if (timedtest) SetTimer(nullptr, 0, 250, nullptr);

    MSG msg;
    // A new install: the setup is how anyone learns this is running. ombra-ui writes the marker.
    if (tray && !Instance().isolated && !Instance().config_dir.empty() &&
        GetFileAttributesW((Instance().config_dir + L"\\first_run_done").c_str()) == INVALID_FILE_ATTRIBUTES) {
        tray->OpenOverlay();
    }
    while (GetMessage(&msg, nullptr, 0, 0)) {
        if (msg.message == WM_HOTKEY) {
            hotkeys.DispatchWmHotkey(msg.wParam, msg.lParam, msg.time);
        } else if (msg.message == WM_TIMER && msg.hwnd == nullptr) {
            // Only timedtest's thread timer; window timers (the hotkey lease) go to their window.
            std::printf("\r  %u frames, %.1f MB", frames.load(),
                        static_cast<double>(total_bytes.load()) / (1024.0 * 1024.0));
            std::fflush(stdout);
        } else {
            // Only reached in resident mode (timedtest has no window, hwnd is NULL
            // throughout its run) — routes WM_DESTROY etc. to EngineWndProc.
            TranslateMessage(&msg);
            DispatchMessage(&msg);
        }
    }
    // From here a GPU fault must not restart the engine: files may take long to finish, and the user
    // who chose Exit would get it back.
    EngineLoopEnded();
    g_outage_step = nullptr;  // it reaches what teardown destroys
    if (timeout_thread.joinable()) timeout_thread.join();
    // A step of teardown stuck this long is a hang, reported as a crash (exit_watchdog.h), well
    // inside the 2 minutes an update's setup waits. Never deleted, so it also watches the destructors that run
    // after RunEngine returns.
    ExitWatchdog* const exit_watch = new ExitWatchdog(20000, [](const char* step) {
        char reason[96];
        std::snprintf(reason, sizeof(reason), "exit hung for 20 s at %s", step);
        crash::Fatal(reason);
    });
    // A clean exit from here on, and before the pipe server releases the instance lock a
    // self-restarted successor is waiting for. A hung step below still reports itself as a crash.
    if (resident) crash_upload::EndRun();
    exit_watch->Step(nullptr);  // clips and recordings finish their files: as long as that takes
    // Apps' open clips end here with what they took, their files written and feedback given,
    // while the pipe still runs: a client waiting on its clip gets its answer, and the pipe's Stop
    // below never waits out a clip. No clip opens after this. Recordings likewise: each stops now
    // and finishes its files before the wait below returns.
    const RestartCut restart_cut = RestartCutFor(SelfRestartReason());
    if (restart_cut == RestartCut::kGpuHang) {
        // Before the closes: a new popup replaces the last, and a recording's own end must stay.
        constexpr const wchar_t* kEvent = L"engine_restart_gpu_hang";
        NoteIfProblem(kEvent);
        SpawnToast(kEvent, ReadLiveConfig(cfg, [](const Config& c) { return ToastShowFor(c, kEvent); }));
    }
    app_clips.Close();
    recordings.Close(restart_cut);
    for (auto& mp : pipelines) StopClipsAndWait(&mp->save_ctx);
    // Every pipeline's save slot is held from here until the pipe server has stopped: a save already
    // writing finishes first, as long as that takes, and one asked for over the pipe after this is
    // busy at once. So no pipe worker still waits on a save when the pipe's Stop joins them under
    // its step limit. A save reads the pipelines a moment longer than it holds its slot (its marker,
    // clip_saved and toast), so with no new one able to start, those finish too. Subscribers hear the
    // exit after that save's clip_saved (best effort: the pipe's Stop cancels a write still pending).
    for (auto& mp : pipelines)
        for (bool idle = false; !mp->save_ctx.save_in_flight.compare_exchange_weak(idle, true); idle = false)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
    exit_watch->Step("save finishing");  // no file left to write, so a wait here is a hang
    for (auto& mp : pipelines)
        while (mp->save_ctx.saves_finishing.load(std::memory_order_acquire) > 0)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
    exit_watch->Step("exit event");
    events.PublishIfActive("exiting", [](JsonValue&, JsonValue&) {});
    events.Close();
    events.WaitDrained(500);
    // Pipe server first: stops accepting requests and joins every client worker before anything a
    // handler can reach (the tray, the hotkeys, then the supervisor's accessors) starts tearing down.
    // Running add-ons before it: their connections are its clients.
    exit_watch->Step("add-ons stop");
    if (addon_catalog) addon_catalog->Stop();  // a download holds its request's connection
    g_addon_triggers.Attach(nullptr);
    controller.SetFrontChangedSink(nullptr);
    if (addon_host) addon_host->Stop();
    exit_watch->Step("pipe server stop");
    if (pipe_server) pipe_server->Stop();
    for (auto& mp : pipelines) mp->save_ctx.save_in_flight.store(false, std::memory_order_release);
    exit_watch->Step("updater stop");
    g_updater_for_engine = nullptr;
    if (updater) updater->Stop();
    exit_watch->Step("hotkeys and tray");
    g_hotkeys_for_engine  = nullptr;
    g_hotkeys_for_wndproc = nullptr;
    g_foreground_game.Attach(nullptr);
    hotkeys.Shutdown();
    if (resident) SetConsoleCtrlHandler(EngineConsoleCtrlHandler, FALSE);
    // Dropped here, not left to tray's own destructor further down: the message pump has already
    // exited by this point, but clearing the global before tearing anything else down removes any
    // chance of EngineWndProc reaching a half-destroyed Tray if a stray message is still in flight.
    g_tray_for_wndproc = nullptr;
    tray.reset();

    // If the hotkey was never pressed, save once now so timedtest remains a scriptable end-to-end
    // test — every pipeline, same as a real hotkey press would.
    // Resident mode has no such auto-save-on-exit — a user closing the app is not a request to
    // save. If a save is already running, let it finish rather than racing Ring::Pin against it.
    exit_watch->Step(nullptr);  // a save still writing its file
    if (timedtest && save_ctx.save_count.load() == 0) {
        const int64_t t_end = QpcNow();
        for (auto& mp : pipelines) {
            bool expected = false;
            if (mp->save_ctx.save_in_flight.compare_exchange_strong(expected, true)) {
                DoSave(&mp->save_ctx, t_end);
            }
        }
    }
    for (auto& mp : pipelines) {
        while (mp->save_ctx.save_in_flight.load(std::memory_order_acquire))
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    exit_watch->Step("usage and crash uploader stop");
    LogRssStage("end of run, before shutdown");
    telemetry_sampler.reset();
    crash_uploader.Stop();  // writes the run's last usage line while everything it reads still runs
    Telemetry::Event("engine_stop", "saves=%d rebuilds=%llu", save_ctx.save_count.load(),
                     static_cast<unsigned long long>(supervisor.RebuildCount()));

    g_games_for_engine.store(nullptr, std::memory_order_release);

    // Controller first: joins its worker thread so nothing can call supervisor.SetArmed() after
    // supervisor.Stop() starts tearing the final generation down. PipelineSupervisor::Stop()
    // itself handles ordering internally (pacer joined, then encoder, then capture) — see
    // supervisor.cpp's TeardownGeneration comment for why that's not the same ordering wmain used
    // pre-step-8.
    // Audio target watcher first: it calls controller.CurrentGamePid() and is the only thread
    // touching its sources' AudioCaptures, so it must be joined before anything below does.
    exit_watch->Step("audio watcher stop");
    audio_target_watcher_running.store(false, std::memory_order_release);
    if (audio_target_watcher.joinable()) audio_target_watcher.join();

    exit_watch->Step("controller stop");
    g_controller_for_display.store(nullptr, std::memory_order_release);
    controller.Stop();
    exit_watch->Step("pipeline stop");
    for (auto& mp : pipelines) mp->supervisor->Stop();
    // AudioCapture has no destructor that calls Stop(), and std::thread's destructor terminates on a
    // still-joinable thread: every capture stops here, before the hub it feeds.
    exit_watch->Step("audio stop");
    for (auto& rt : audio_sources) rt->capture.Stop();
    audio_hub.Stop();
    exit_watch->Step("screenshot worker stop");

    // supervisor.Stop() has joined every pacer thread, so no new screenshot job can be queued from
    // here on — safe to drain and stop the worker now rather than at process exit. `running` is
    // set under job_mutex, not as a bare atomic store (advisor review): the worker's wait predicate
    // reads both `job_ready` and `running`, and setting `running` outside the lock leaves a window
    // between the worker evaluating the predicate false and actually going to sleep where this
    // notify can be missed entirely — a lost wakeup that hangs the join forever, exactly the wrong
    // failure shape for an always-resident process's shutdown path.
    {
        std::lock_guard<std::mutex> lock(screenshot_ctx.job_mutex);
        screenshot_ctx.running.store(false, std::memory_order_release);
    }
    screenshot_ctx.job_cv.notify_one();
    screenshot_ctx.worker.join();

    // WaitForAutotuneCompletion runs detached (AutotuneContext's own comment: it only touches
    // autotune_ctx and a process handle it exclusively owns, so letting the OS reclaim it at process exit
    // is fine) -- but autotune_ctx is a *local* here, not heap-owned, so if it's still running when
    // this function returns and the stack unwinds, that thread would go on writing through a
    // dangling pointer. capturebench.cpp's kMaxSeconds+kControlSeconds wall-clock cap (~14s) bounds
    // this to a short, rare stall on shutdown rather than an unbounded one.
    exit_watch->Step(nullptr);  // its own ~14 s cap bounds it
    while (autotune_ctx.state.load(std::memory_order_acquire) == AutotuneContext::State::Running) {
        Sleep(100);
    }

    exit_watch->Step("run summary and process exit");
    const PipelineSupervisor::RunStats pacer_stats = supervisor.LastStats();

    double avg_ms = 0.0, max_ms = 0.0, var_ms2 = 0.0;
    if (tick_times.size() > 1) {
        std::vector<double> gaps_ms;
        gaps_ms.reserve(tick_times.size() - 1);
        for (size_t i = 1; i < tick_times.size(); ++i)
            gaps_ms.push_back(
                std::chrono::duration<double, std::milli>(tick_times[i] - tick_times[i - 1]).count());
        for (double g : gaps_ms) { avg_ms += g; max_ms = (std::max)(max_ms, g); }
        avg_ms /= gaps_ms.size();
        for (double g : gaps_ms) var_ms2 += (g - avg_ms) * (g - avg_ms);
        var_ms2 /= gaps_ms.size();
    }

    std::printf("\n  --- capture ---\n");
    std::printf("  frames           %u  (target %.0f)\n", frames.load(), total_seconds * fps);
    std::printf("  bytes            %.2f MB\n",
                static_cast<double>(total_bytes.load()) / (1024.0 * 1024.0));
    std::printf("  keyframes        %u (NV_ENC_PIC_TYPE_IDR)\n", keyframes.load());
    std::printf("  pacer ticks      %llu  duplicates %llu  late %llu  resyncs %llu"
                "  (last generation only — %llu rebuild%s)\n",
                static_cast<unsigned long long>(pacer_stats.ticks_submitted),
                static_cast<unsigned long long>(pacer_stats.duplicate_ticks),
                static_cast<unsigned long long>(pacer_stats.late_ticks),
                static_cast<unsigned long long>(pacer_stats.resync_count),
                static_cast<unsigned long long>(supervisor.RebuildCount()),
                supervisor.RebuildCount() == 1 ? "" : "s");
    std::printf("  tick spacing     avg %.3f ms (target %.3f)  max %.3f ms  stdev %.3f ms\n",
                avg_ms, 1000.0 / fps, max_ms, std::sqrt(var_ms2));
    const PacerLatencyStats& lat = pacer_stats.latency;
    const char* timer_backend_str = PacerTimerBackendName(pacer_stats.timer_backend);
    std::printf("  pacer timer      %s\n", timer_backend_str);
    std::printf("  wait overshoot   p50 %.3f ms  p99 %.3f ms\n", lat.wait_overshoot_p50_ms,
                lat.wait_overshoot_p99_ms);
    std::printf("  encode duration  p50 %.3f ms  p99 %.3f ms\n", lat.encode_p50_ms,
                lat.encode_p99_ms);
    std::printf("  saves            %d\n", save_ctx.save_count.load());
    Log::Info("pacer summary     ticks=%llu duplicates=%llu late=%llu resyncs=%llu rebuilds=%llu "
              "spacing_avg_ms=%.3f spacing_max_ms=%.3f spacing_stdev_ms=%.3f "
              "timer_backend=%s wait_overshoot_p50_ms=%.3f wait_overshoot_p99_ms=%.3f "
              "encode_p50_ms=%.3f encode_p99_ms=%.3f saves=%d",
              static_cast<unsigned long long>(pacer_stats.ticks_submitted),
              static_cast<unsigned long long>(pacer_stats.duplicate_ticks),
              static_cast<unsigned long long>(pacer_stats.late_ticks),
              static_cast<unsigned long long>(pacer_stats.resync_count),
              static_cast<unsigned long long>(supervisor.RebuildCount()),
              avg_ms, max_ms, std::sqrt(var_ms2), timer_backend_str,
              lat.wait_overshoot_p50_ms, lat.wait_overshoot_p99_ms,
              lat.encode_p50_ms, lat.encode_p99_ms, save_ctx.save_count.load());
    std::printf("\n  --- audio ---\n");
    for (const auto& rt : audio_sources) {
        std::printf("  %-16s %llu packets\n", rt->id.c_str(),
                    static_cast<unsigned long long>(rt->packets.load()));
    }

    if (hwnd) DestroyWindow(hwnd);
    Log::Shutdown();  // prints pending repeat-suppression counts

    // Resident mode exiting cleanly (a closed window / Ctrl+C) is success regardless of whether a
    // save ever happened during the session — timedtest's "0 saves is exit code 2" convention is
    // specific to it being a scriptable end-to-end test that's supposed to produce a file.
    if (resident) return 0;
    return save_ctx.save_count.load() > 0 ? 0 : 2;
}
