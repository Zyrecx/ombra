#include "ombra-ui/overlay_window.h"
#include "ombra-ui/desktop.h"
#include "ombra-ui/monitor_adapter.h"
#include "ombra-ui/open_timing.h"
#include "ombra-ui/panel_buttons.h"
#include "ombra-ui/popup_window.h"
#include "ombra-ui/ui/canvas_d2d.h"
#include "ombra-ui/ui/controls.h"
#include "ombra-ui/ui/system.h"
#include "ombra/brand.h"
#include "ombra/log.h"
#include "ombra/protocol.h"
#include "ombra/resource.h"
#include "ombra/util.h"
#include "ombra/version.h"

#include <dwmapi.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <utility>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d2d1.lib")
#pragma comment(lib, "dcomp.lib")

namespace ombra_ui {

namespace {

const wchar_t* kOverlayWindowClass = ombra::kOverlayWindowClassW;

// WindowPoster's: a heap std::function in lParam, run and freed by OverlayWindow::Translate. Below kWmFrameTick, which FrameClock::RunOtherMessages takes messages around.
constexpr UINT kWmRunOnUi = WM_APP + 11;

constexpr wchar_t kSideWindowClass[] = L"OmbraOverlaySide";
constexpr UINT_PTR kStatusTimerId = 1;
constexpr UINT_PTR kMeterTimerId = 2;  // the Audio page's level meters
constexpr UINT kMeterTimerMs = 33;
constexpr UINT_PTR kForegroundTimerId = 3;  // DecideForegroundChanges, one shot
constexpr UINT kWmFrameTick = WM_APP + 12;  // FrameClock's
constexpr UINT kEngineEventMessage = WM_APP + 13;  // EventPoster's: the EngineEvent in wParam

bool g_software_rendering = false;
}  // namespace

void SetSoftwareRendering(bool on) { g_software_rendering = on; }
bool SoftwareRendering() { return g_software_rendering; }

// ---------------------------------------------------------------------------------------------
// The window: created on show, destroyed on hide, and the foreground it takes and gives back
// ---------------------------------------------------------------------------------------------

// The shown overlay, for OnForegroundChanged (a WINEVENTPROC carries no user data). UI thread only.
static OverlayWindow* g_foreground_window = nullptr;
// How long after the show a foreground change can still be the game's minimize handoff.
constexpr ULONGLONG kRetakeWindowMs = 1000;

namespace {
LPCWSTR CursorResource(CursorKind c) {
    switch (c) {
        case CursorKind::Hand:  return IDC_HAND;
        case CursorKind::Move:  return IDC_SIZEALL;
        case CursorKind::IBeam: return IDC_IBEAM;
        case CursorKind::SizeWe: return IDC_SIZEWE;
        case CursorKind::SizeNs: return IDC_SIZENS;
        case CursorKind::SizeNwse: return IDC_SIZENWSE;
        case CursorKind::SizeNesw: return IDC_SIZENESW;
        default:                return IDC_ARROW;
    }
}

void ShowCursorKind(CursorKind c) {
    SetCursor(c == CursorKind::Hidden ? nullptr : LoadCursorW(nullptr, CursorResource(c)));
}
}  // namespace

void WindowPoster::operator()(std::function<void()> fn) const {
    if (!Open()) return;
    auto* heap = new std::function<void()>(std::move(fn));
    // Fails on a full queue, or a window gone since the check.
    if (!PostMessageW(hwnd_, kWmRunOnUi, 0, reinterpret_cast<LPARAM>(heap))) delete heap;
}

std::function<void(EngineEvent)> OverlayWindow::EventPoster() const {
    return [hwnd = hwnd_](EngineEvent e) { PostMessageW(hwnd, kEngineEventMessage, static_cast<WPARAM>(e), 0); };
}

OverlayWindow::OverlayWindow(WindowEvents& owner) : owner_(owner), frame_clock_(kWmFrameTick) {}

void OverlayWindow::PickMonitor() {
    prev_foreground_ = GetForegroundWindow();
    if (prev_foreground_ && IsWindow(prev_foreground_) &&
        prev_foreground_ != GetDesktopWindow() && prev_foreground_ != GetShellWindow()) {
        monitor_ = MonitorFromWindow(prev_foreground_, MONITOR_DEFAULTTONEAREST);
        return;
    }
    POINT pt{};
    GetCursorPos(&pt);
    monitor_ = MonitorFromPoint(pt, MONITOR_DEFAULTTOPRIMARY);
}

bool OverlayWindow::Create() {
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(monitor_, &mi);
    const RECT& monitor_rect = mi.rcMonitor;

    HINSTANCE inst = GetModuleHandleW(nullptr);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = OverlayWindow::WndProc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(IDI_APP_ICON));
    wc.lpszClassName = kOverlayWindowClass;
    RegisterClassExW(&wc);

    const int x = monitor_rect.left;
    const int y = monitor_rect.top;
    const int w = monitor_rect.right - monitor_rect.left;
    const int h = monitor_rect.bottom - monitor_rect.top;

    DWORD ex_style = WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOPMOST | WS_EX_TOOLWINDOW;
    DWORD style = WS_POPUP;

    hwnd_ = CreateWindowExW(
        ex_style, kOverlayWindowClass, L"" OMBRA_PRODUCT_NAME " Overlay", style,
        x, y, w, h, nullptr, nullptr, inst, this);

    if (!hwnd_) {
        ombra::Log::Error("OverlayHost: CreateWindowExW failed (0x%08X)", GetLastError());
        return false;
    }
    Created();
    bounds_ = monitor_rect;
    OpenTiming::Mark("window");
    if (!Compose(hwnd_, w, h, own_)) return false;
    OpenTiming::Mark("swapchain");
    return true;
}

float OverlayWindow::Scale() const { return static_cast<float>(GetDpiForWindow(hwnd_)) / 96.0f; }

void OverlayWindow::Created() {
    // Screens' live status (the Audio page's per-source tags).
    SetTimer(hwnd_, kStatusTimerId, 1000, nullptr);
}

std::optional<Point> OverlayWindow::PointerOver() const {
    POINT at{};
    if (!hwnd_ || !GetCursorPos(&at) || WindowFromPoint(at) != hwnd_ || !ScreenToClient(hwnd_, &at)) return std::nullopt;
    return Point{static_cast<float>(at.x), static_cast<float>(at.y)};
}

std::optional<Point> OverlayWindow::PointerAnywhere() const {
    POINT at{};
    if (!GetCursorPos(&at)) return std::nullopt;
    return Point{static_cast<float>(at.x - bounds_.left), static_cast<float>(at.y - bounds_.top)};
}

std::optional<OverlayWindow::Place> OverlayWindow::PlaceOn(const RECT& bounds, bool in_game, void* game) const {
    if (Headless()) return std::nullopt;
    const HMONITOR monitor = MonitorFromRect(&bounds, MONITOR_DEFAULTTONEAREST);
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    if (!monitor || !GetMonitorInfoW(monitor, &mi)) return std::nullopt;
    const HWND known = static_cast<HWND>(game);
    const HWND window = !in_game ? nullptr : known && IsWindow(known) ? known : prev_foreground_;
    Place place{ombra::NarrowUtf8(mi.szDevice), mi.rcWork, mi.rcWork};
    place.game = window && IsWindow(window) && MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST) == monitor;
    // One in exclusive fullscreen minimized itself when the overlay opened.
    if (place.game && (IsIconic(window) || CoversMonitor(window, mi.rcMonitor))) place.area = mi.rcMonitor;
    return place;
}

void OverlayWindow::SetPointer(CursorKind kind) {
    if (kind == pointer_) return;
    pointer_ = kind;
    ShowCursorKind(kind);
}

void OverlayWindow::SetMeterTicks(bool on) {
    if (!hwnd_) return;
    if (on) SetTimer(hwnd_, kMeterTimerId, kMeterTimerMs, nullptr);
    else KillTimer(hwnd_, kMeterTimerId);
}

void OverlayWindow::SetFrameTicks(bool on) {
    if (on && hwnd_) frame_clock_.Start(hwnd_);
    else frame_clock_.Stop();
}

// About two refreshes (measured at 120 Hz).
double OverlayWindow::FrameLeadMs() {
    DWM_TIMING_INFO info{sizeof(info)};
    LARGE_INTEGER   freq{};
    if (FAILED(DwmGetCompositionTimingInfo(nullptr, &info)) || !QueryPerformanceFrequency(&freq)) return 1000.0 / 60;
    return 2000.0 * static_cast<double>(info.qpcRefreshPeriod) / static_cast<double>(freq.QuadPart);
}

bool OverlayWindow::CreateHeadless(int width, int height) {
    if (!MakeOffscreen(width, height)) return false;
    if (hwnd_) return true;
    HINSTANCE inst = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = OverlayWindow::WndProc;
    wc.hInstance = inst;
    wc.lpszClassName = L"OmbraDriverHost";
    RegisterClassExW(&wc);
    hwnd_ = CreateWindowExW(0, wc.lpszClassName, L"" OMBRA_PRODUCT_NAME " driver", 0, 0, 0, 0, 0, HWND_MESSAGE,
                            nullptr, inst, this);
    if (!hwnd_) return false;
    Created();
    return true;
}

OverlayWindow::Foreground OverlayWindow::ShowAndTake() {
    ShowWindow(hwnd_, SW_SHOW);
    const bool took = TakeForeground();

    // Closes the overlay when the user moves the foreground elsewhere (OnForegroundChanged). Not
    // WM_ACTIVATEAPP: after TakeForeground's attach, Alt+Tab moves the foreground without ever
    // sending this thread a deactivation, so the overlay stayed on top of the app the user switched
    // to. The system-wide foreground event doesn't depend on that per-thread activation state.
    // Installed after this window took the foreground, so its own change isn't reported; other
    // windows of this process (the folder picker) are skipped.
    first_foreground_change_ = true;
    shown_at_ms_ = GetTickCount64();
    pending_foreground_.clear();
    switch_key_down_ = has_switch_key_ = has_own_input_ = false;
    foreground_retakes_ = 0;
    g_foreground_window = this;
    if (foreground_hook_) UnhookWinEvent(foreground_hook_);
    foreground_hook_ = SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND, nullptr,
                                       &OverlayWindow::OnForegroundChanged, 0, 0,
                                       WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
    if (!foreground_hook_) ombra::Log::Warn("OverlayHost: SetWinEventHook failed (%lu)", GetLastError());
    if (took) return Foreground::Taken;
    // The game can minimize, and Windows activate the next window, before the hook above exists:
    // the overlay would sit there without the keyboard. That is the one take-back.
    if (prev_foreground_ && IsWindow(prev_foreground_) && IsIconic(prev_foreground_)) {
        first_foreground_change_ = false;
        if (TakeForeground()) return Foreground::TakenBack;
    }
    return Foreground::NotTaken;
}

bool OverlayWindow::TakeForeground() {
    // Plain first, when the engine's grant stands: the attach below leaves the two threads'
    // activation shared, and a game in exclusive fullscreen that minimizes meanwhile can hand it
    // to the next app's thread, leaving no foreground window at all (keys reached nothing until a
    // click).
    if (SetForegroundWindow(hwnd_) && GetForegroundWindow() == hwnd_) {
        SetFocus(hwnd_);
        return true;
    }
    // Refused: plain SetForegroundWindow from a freshly spawned process is exactly the case Windows'
    // foreground lock exists to deny — tray.cpp's AllowSetForegroundWindow() covers the
    // RegisterHotKey/WH_KEYBOARD_LL trigger paths (which count as this process's parent having
    // just received a real input message), but hotkeys.backend=poll's GetAsyncKeyState trigger
    // delivers no such message to anyone, so that grant has nothing to stand on and silently does
    // nothing (the overlay stayed topmost/visible but never actually took
    // keyboard focus — Esc kept reaching the game underneath — until the panel was clicked once).
    // AttachThreadInput sidesteps needing that permission at all: it links this thread's input
    // processing to whatever window currently owns foreground, which is sufficient standing for
    // SetForegroundWindow on its own, and — unlike the alternative "synthesize a fake Alt tap via
    // SendInput" workaround — injects no input event, so it carries none of the "did this process
    // just inject a keystroke" signal that anti-cheat software has been observed to watch
    // for on titles this overlay may be opened over.
    ombra::Log::Info("OverlayHost: foreground refused; taking it through the current window's input");
    const HWND prior_foreground = GetForegroundWindow();
    DWORD foreground_thread = 0;
    const bool attach_input =
        prior_foreground && prior_foreground != hwnd_ &&
        (foreground_thread = GetWindowThreadProcessId(prior_foreground, nullptr)) != 0 &&
        foreground_thread != GetCurrentThreadId() &&
        AttachThreadInput(GetCurrentThreadId(), foreground_thread, TRUE);

    SetForegroundWindow(hwnd_);
    SetFocus(hwnd_);

    if (attach_input) AttachThreadInput(GetCurrentThreadId(), foreground_thread, FALSE);
    return GetForegroundWindow() == hwnd_;
}

void OverlayWindow::HandBack() {
    // Handed back while this window still holds the foreground: once it's destroyed, Windows
    // refuses this process unless the close came from its own input (Esc, not the hotkey).
    // The change this makes is no other app's: OnForegroundChanged stops listening first.
    if (g_foreground_window == this) g_foreground_window = nullptr;
    on_external_return_ = nullptr;  // closing: nothing to come back to
    if (!prev_foreground_ || !IsWindow(prev_foreground_)) return;
    // A game in exclusive fullscreen minimized itself when the overlay opened; the
    // foreground alone doesn't restore it. Async: a hung game can't block this close.
    const bool restore = IsIconic(prev_foreground_);
    if (restore) ShowWindowAsync(prev_foreground_, SW_RESTORE);
    const bool handed = SetForegroundWindow(prev_foreground_);
    ombra::Log::Info("OverlayHost: foreground back to the previous window (%s%s)",
                     handed ? "done" : "refused", restore ? ", restored from minimized" : "");
    prev_foreground_ = nullptr;
}

void OverlayWindow::Close() {
    if (d2d_context_) d2d_context_->SetTarget(nullptr);
    side_windows_.clear();
    own_.Detach();
    if (foreground_hook_) {
        UnhookWinEvent(foreground_hook_);
        foreground_hook_ = nullptr;
    }
    if (g_foreground_window == this) g_foreground_window = nullptr;
    on_external_return_ = nullptr;  // the next window is created topmost anyway
    external_left_ = false;
    frame_clock_.Stop();
    pressed_ = false;  // closed mid-press: its release goes elsewhere
    pointer_ = CursorKind::Arrow;
    // Null first: what DestroyWindow sends is no longer the owner's.
    if (HWND h = std::exchange(hwnd_, nullptr)) DestroyWindow(h);
}

void OverlayWindow::Run() {
    MSG msg;
    while (Visible() && GetMessageW(&msg, nullptr, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
}

void OverlayWindow::RunFor(int ms) {
    const WindowPoster here = Poster();
    const ULONGLONG    end = GetTickCount64() + static_cast<ULONGLONG>((std::max)(ms, 0));
    for (;;) {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        const ULONGLONG now = GetTickCount64();
        if (now >= end || !here.Open()) return;
        MsgWaitForMultipleObjects(0, nullptr, FALSE, static_cast<DWORD>(end - now), QS_ALLINPUT);
    }
}

void OverlayWindow::SendKey(unsigned vk, bool down, unsigned mods, bool repeat) {
    // Translate reads them from the thread's key state, which messages of our own don't set.
    BYTE keys[256] = {};
    if (mods & kModCtrl) keys[VK_CONTROL] = 0x80;
    if (mods & kModAlt) keys[VK_MENU] = 0x80;
    if (mods & kModShift) keys[VK_SHIFT] = 0x80;
    if (mods & kModWin) keys[VK_LWIN] = 0x80;
    SetKeyboardState(keys);
    const bool system = vk == VK_F10 || (mods & (kModAlt | kModCtrl)) == kModAlt;
    // Bit 30: it was down before; bit 31: it is let go.
    Dispatch(down ? (system ? WM_SYSKEYDOWN : WM_KEYDOWN) : (system ? WM_SYSKEYUP : WM_KEYUP), vk,
             static_cast<LPARAM>(down ? (repeat ? 0x40000001u : 1u) : 0xC0000001u));
}

void OverlayWindow::SendText(wchar_t ch) { Dispatch(WM_CHAR, ch, 0); }

void OverlayWindow::SendMove(Point at) {
    Dispatch(WM_MOUSEMOVE, pressed_ ? MK_LBUTTON : 0, MAKELPARAM(static_cast<int>(at.x), static_cast<int>(at.y)));
}

void OverlayWindow::SendButton(bool secondary, bool down, Point at) {
    if (down) SendMove(at);
    const UINT msg = secondary ? (down ? WM_RBUTTONDOWN : WM_RBUTTONUP) : (down ? WM_LBUTTONDOWN : WM_LBUTTONUP);
    Dispatch(msg, down ? (secondary ? MK_RBUTTON : MK_LBUTTON) : 0, MAKELPARAM(static_cast<int>(at.x), static_cast<int>(at.y)));
}

void OverlayWindow::SendWheel(float notches) {
    Dispatch(WM_MOUSEWHEEL, MAKEWPARAM(0, static_cast<short>(std::lround(notches * WHEEL_DELTA))), 0);
}

void OverlayWindow::OpenExternal(const std::function<bool()>& open, std::function<void()> on_return) {
    if (!hwnd_) {
        open();
        return;
    }
    on_external_return_ = std::move(on_return);
    external_left_ = false;
    SetWindowPos(hwnd_, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    if (open()) return;
    // Nothing opened, so nothing will take the foreground to come back from: topmost again now.
    on_external_return_ = nullptr;
    SetWindowPos(hwnd_, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
}

void OverlayWindow::ReturnFromExternal() {
    SetWindowPos(hwnd_, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    external_left_ = false;
    const std::function<void()> fn = std::move(on_external_return_);
    on_external_return_ = nullptr;
    if (fn) fn();
}

// How recent an Alt/Win key in the overlay, or input elsewhere, must be to count as the user's.
constexpr DWORD kUserSwitchMs = 1000;
// Takes back from apps per show; past it the overlay stays open without the keyboard (a click
// gives it back) rather than trade the foreground with an app that keeps raising itself.
constexpr int kMaxForegroundRetakes = 3;

static int32_t TickAge(DWORD now, DWORD then) { return static_cast<int32_t>(now - then); }

bool UserMovedForeground(const ForegroundChange& c) {
    // Alt+Tab, Alt+Esc, Win, Win+D, Ctrl+Alt+Del: the overlay holds the keyboard, so the switch
    // key reached it first. Only a press it saw counts: the Alt of Alt+Z can still be down.
    if (c.switch_key_held) return true;
    if (c.has_switch_key) {
        const int32_t age = TickAge(c.event_ms, c.switch_key_ms);
        if (age >= -50 && age <= static_cast<int32_t>(kUserSwitchMs)) return true;
    }
    // Input that never reached the overlay, just before the change: Tab under an Alt held since
    // Alt+Z, Ctrl+Shift+Esc's Esc, a click on another monitor or the taskbar, a touchpad gesture.
    // An app raising itself comes with no input at all, or with the overlay's own.
    if (TickAge(c.system_input_ms, c.shown_ms) <= 0) return false;
    // A message's time and GetLastInputInfo's can differ by a tick (~16 ms) for the same input.
    if (c.has_own_input && TickAge(c.system_input_ms, c.own_input_ms) <= 20) return false;
    const int32_t age = TickAge(c.event_ms, c.system_input_ms);
    return age >= -50 && age <= static_cast<int32_t>(kUserSwitchMs);
}

void OverlayWindow::NoteInput(UINT msg, WPARAM wp, LPARAM lp) {
    const bool key = msg >= WM_KEYFIRST && msg <= WM_KEYLAST;
    if (!key && !(msg >= WM_MOUSEFIRST && msg <= WM_MOUSELAST)) return;
    const DWORD at = static_cast<DWORD>(GetMessageTime());
    has_own_input_ = true;
    own_input_ms_ = at;
    if (!key || !(wp == VK_MENU || wp == VK_LMENU || wp == VK_RMENU || wp == VK_LWIN || wp == VK_RWIN)) return;
    if (msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN) {
        if (lp & (1 << 30)) return;  // auto-repeat: Alt+Z's Alt held on
        switch_key_down_ = true;
    } else if (msg == WM_KEYUP || msg == WM_SYSKEYUP) {
        if (!switch_key_down_) return;  // the release of Alt+Z's Alt
        switch_key_down_ = false;
    } else {
        return;
    }
    has_switch_key_ = true;
    switch_key_ms_ = at;
}

// Another process took the foreground. The user's switch (Alt+Tab and its switcher, Start, the
// taskbar, a click on another monitor) closes the overlay as Esc does, without handing the
// foreground back: the user chose where to go, and left open this topmost window would cover it.
// An app taking it on its own (a launcher starting, a client raising itself) is taken back: the
// user didn't ask to leave. While the owner StaysOpen, neither happens. Out-of-context events reach this thread through its message loop, so one queued
// before the unhook can still arrive: hence the checks. Decided on a timer, which Windows
// delivers after queued input, so the input times are current and the game's minimize has settled.
void CALLBACK OverlayWindow::OnForegroundChanged(HWINEVENTHOOK, DWORD, HWND hwnd, LONG, LONG, DWORD,
                                               DWORD event_ms) {
    OverlayWindow* self = g_foreground_window;
    if (!self || !self->hwnd_ || !hwnd || hwnd == self->hwnd_) return;
    self->NoteForegroundElsewhere();
    if (self->owner_.StaysOpen()) return;
    wchar_t cls[64] = {};
    GetClassNameW(hwnd, cls, static_cast<int>(std::size(cls)));
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    std::wstring what = cls;
    if (HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
        wchar_t path[MAX_PATH] = {};
        DWORD len = MAX_PATH;
        if (QueryFullProcessImageNameW(proc, 0, path, &len)) {
            const wchar_t* name = wcsrchr(path, L'\\');
            what += L", ";
            what += name ? name + 1 : path;
        }
        CloseHandle(proc);
    }
    // Armed once per batch: SetTimer again would restart it, and an app raising itself over and
    // over would keep pushing the decision back.
    if (self->pending_foreground_.empty()) SetTimer(self->hwnd_, kForegroundTimerId, USER_TIMER_MINIMUM, nullptr);
    self->pending_foreground_.push_back({pid, event_ms, std::move(what)});
}

void OverlayWindow::DecideForegroundChanges() {
    KillTimer(hwnd_, kForegroundTimerId);
    std::vector<PendingForeground> changes;
    changes.swap(pending_foreground_);
    LASTINPUTINFO last{sizeof(last), 0};
    const bool have_input_time = GetLastInputInfo(&last) != FALSE;
    const DWORD system_input_ms = last.dwTime;
    const bool switch_key_held = switch_key_down_ && (SystemHeldMods() & (MOD_ALT | MOD_WIN));
    for (const PendingForeground& c : changes) {
        if (!hwnd_) return;
        const HWND game = prev_foreground_;
        const bool game_minimized = game && IsWindow(game) && IsIconic(game);
        // A game in exclusive fullscreen minimizes itself once the overlay takes the foreground,
        // and Windows hands it to the next window in line. Taken back on the first change only,
        // unless the game itself came back (just switched to, still restoring): taking it from the
        // game would push it out again. And only right after the show: Windows hands the
        // foreground on within a few hundred ms. Timed by when the change happened.
        DWORD game_pid = 0;
        if (game && IsWindow(game)) GetWindowThreadProcessId(game, &game_pid);
        const bool soon = static_cast<DWORD>(c.event_ms - static_cast<DWORD>(shown_at_ms_)) < kRetakeWindowMs;
        const bool game_handoff = first_foreground_change_ && soon && game_minimized && c.pid != game_pid;
        first_foreground_change_ = false;
        if (game_handoff) {
            ombra::Log::Info("OverlayHost: the minimized game handed the foreground to %ls (pid %lu); taking it back",
                             c.what.c_str(), c.pid);
            if (TakeForeground()) {
                ombra::Log::Info("OverlayHost: foreground taken back");
                continue;
            }
            // Windows picked that app, not the user: HandBack still restores the game.
            ombra::Log::Info("OverlayHost: couldn't take the foreground back; closing");
            owner_.OnClose();
            return;
        }
        ForegroundChange fc;
        fc.event_ms = c.event_ms;
        fc.shown_ms = static_cast<DWORD>(shown_at_ms_);
        fc.switch_key_held = switch_key_held;
        fc.has_switch_key = has_switch_key_;
        fc.switch_key_ms = switch_key_ms_;
        fc.has_own_input = has_own_input_;
        fc.own_input_ms = own_input_ms_;
        fc.system_input_ms = system_input_ms;
        // Without the input time, who moved it is unknown: close, as before this check existed.
        if (!have_input_time || UserMovedForeground(fc)) {
            ombra::Log::Info("OverlayHost: the user moved the foreground to %ls (pid %lu); closing",
                             c.what.c_str(), c.pid);
            prev_foreground_ = nullptr;
            owner_.OnUserLeft();
            return;
        }
        if (foreground_retakes_ >= kMaxForegroundRetakes) {
            ombra::Log::Info("OverlayHost: %ls (pid %lu) took the foreground again; staying open without it",
                             c.what.c_str(), c.pid);
            continue;
        }
        ++foreground_retakes_;
        const bool taken = TakeForeground();
        ombra::Log::Info("OverlayHost: %ls (pid %lu) took the foreground without user input; %s",
                         c.what.c_str(), c.pid, taken ? "taken back" : "couldn't take it back, staying open");
    }
}

LRESULT CALLBACK OverlayWindow::WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_NCCREATE)
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams));
    auto* self = reinterpret_cast<OverlayWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    // Not the owner's while CreateWindowExW or DestroyWindow runs.
    if (!self || self->hwnd_ != hwnd) return DefWindowProcW(hwnd, msg, wp, lp);
    return self->Dispatch(msg, wp, lp);
}

LRESULT OverlayWindow::Dispatch(UINT msg, WPARAM wp, LPARAM lp) {
    if (!hwnd_) return 0;
    NoteInput(msg, wp, lp);  // for UserMovedForeground, before any handler below returns early
    // Back from the window OpenExternal made room for. Input counts as well as activation:
    // after TakeForeground's attach, activation messages may not come.
    if (on_external_return_ && external_left_ &&
        ((msg == WM_ACTIVATE && LOWORD(wp) != WA_INACTIVE) || msg == WM_LBUTTONDOWN || msg == WM_RBUTTONDOWN ||
         msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN)) {
        ReturnFromExternal();
        if (!hwnd_) return 0;
    }
    switch (msg) {
        case WM_TIMER:
            if (wp != kForegroundTimerId) break;
            DecideForegroundChanges();
            return 0;

        case WM_CLOSE:
            // The engine's overlay hotkey on an open overlay (Tray::ToggleOverlay). Through the owner,
            // as Esc: DefWindowProc's DestroyWindow skipped it, so the foreground stayed wherever
            // Windows put it instead of returning to the game.
            ombra::Log::Info("OverlayHost: closed by the overlay hotkey");
            owner_.OnClose();
            return 0;

        case WM_DESTROY:
            hwnd_ = nullptr;
            return 0;

        default: break;
    }
    return Translate(hwnd_, msg, wp, lp);
}

namespace {
// Empty when it holds no text, or another app has it open.
std::wstring ClipboardText(HWND owner) {
    std::wstring text;
    if (NativeWindowBlocked(L"clipboard: paste") || !OpenClipboard(owner)) return text;
    if (HANDLE mem = GetClipboardData(CF_UNICODETEXT)) {
        if (const auto* p = static_cast<const wchar_t*>(GlobalLock(mem))) {
            // Bounded: whoever put it there may have left out the terminator, or copied a whole book.
            text.assign(p, wcsnlen(p, (std::min)(GlobalSize(mem) / sizeof(wchar_t), size_t{4096})));
            GlobalUnlock(mem);
        }
    }
    CloseClipboard();
    return text;
}
}  // namespace

// `hwnd` is hwnd_ as the message came: any event may close the window.
LRESULT OverlayWindow::Translate(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == PanelCardsMessage()) {
        if (IsWindowVisible(hwnd)) owner_.OnPanelCards();
        return 0;
    }
    // Signed: a captured drag, or another display's window (SideWndProc), can be left of this one or above it.
    const auto point = [lp] {
        return Point{static_cast<float>(static_cast<short>(LOWORD(lp))), static_cast<float>(static_cast<short>(HIWORD(lp)))};
    };
    switch (msg) {
        case WM_KILLFOCUS:
            owner_.OnFocusLost();
            break;

        case WM_SYSCOMMAND:
            // Alt released on its own (still held from the Alt+Z that opened this, which the
            // poll backend sees before the key comes up) or F10: DefWindowProc enters menu mode,
            // and the overlay has no menu, so the next Esc went to leaving that mode instead.
            if ((wp & 0xFFF0) == SC_KEYMENU) return 0;
            break;

        // With Alt down (and no Ctrl), and for F10, Windows sends the WM_SYS ones instead.
        case WM_KEYDOWN: case WM_SYSKEYDOWN: case WM_KEYUP: case WM_SYSKEYUP: {
            const bool down = msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN;
            SetHeldMods(SystemHeldMods());
            // Bit 30, "was down", is set on every release too.
            if (owner_.OnKey({static_cast<unsigned>(wp), down, down && (lp & (1 << 30)), HeldMods(), msg == WM_SYSKEYDOWN || msg == WM_SYSKEYUP}))
                return 0;
            break;
        }

        case WM_CHAR:
            if (owner_.RecordingShortcut()) return 0;
            if (wp == 0x16) {  // Ctrl+V, on any layout
                if (!(lp & (1 << 30))) owner_.OnPaste(ClipboardText(hwnd));
                return 0;
            }
            if (owner_.OnText(static_cast<wchar_t>(wp))) return 0;
            break;

        case WM_SYSCHAR: case WM_DEADCHAR: case WM_SYSDEADCHAR:
            if (owner_.RecordingShortcut()) return 0;
            break;

        case WM_CAPTURECHANGED:
            // Alt+Tab or a system dialog took the mouse mid-press, so the release would go elsewhere.
            if (pressed_ && reinterpret_cast<HWND>(lp) != hwnd_) {
                pressed_ = false;
                owner_.OnPointerCancel();
            }
            break;

        case WM_MOUSEMOVE:
            owner_.OnPointerMove(point());
            if (hwnd_ && owner_.WantsPointerLeave()) {
                TRACKMOUSEEVENT leave{sizeof(leave), TME_LEAVE, hwnd, 0};
                TrackMouseEvent(&leave);
            }
            break;

        case WM_SETCURSOR:
            if (LOWORD(lp) == HTCLIENT) {
                ShowCursorKind(pointer_);
                return TRUE;
            }
            break;

        case WM_LBUTTONDOWN:
            pressed_ = true;
            SetCapture(hwnd_);
            owner_.OnPointerDown(point());
            return 0;

        case WM_RBUTTONDOWN:
            owner_.OnSecondaryDown(point());
            return 0;

        case WM_CONTEXTMENU: {
            // Screen coordinates, or -1, -1 from the keyboard.
            POINT p{static_cast<short>(LOWORD(lp)), static_cast<short>(HIWORD(lp))};
            std::optional<Point> at;
            if (p.x != -1 || p.y != -1) {
                ScreenToClient(hwnd_, &p);
                at = Point{static_cast<float>(p.x), static_cast<float>(p.y)};
            }
            owner_.OnContextMenu(at);
            return 0;
        }

        case WM_LBUTTONUP:
            if (pressed_) {
                pressed_ = false;  // first: ReleaseCapture sends WM_CAPTURECHANGED
                ReleaseCapture();
            }
            owner_.OnPointerUp(point());
            return 0;

        case WM_MOUSEWHEEL:
            owner_.OnWheel(static_cast<float>(GET_WHEEL_DELTA_WPARAM(wp)) / WHEEL_DELTA);
            return 0;

        case WM_PAINT: {
            PAINTSTRUCT ps;
            BeginPaint(hwnd, &ps);
            owner_.OnPaint();
            EndPaint(hwnd, &ps);
            return 0;
        }

        case WM_SETTINGCHANGE:
            if (lp && std::wcscmp(reinterpret_cast<const wchar_t*>(lp), L"ImmersiveColorSet") == 0) owner_.OnSystemThemeChanged();
            break;

        case WM_TIMER:
            if (wp == kStatusTimerId) owner_.OnStatusTimer();
            if (wp == kMeterTimerId) owner_.OnMeterTimer();
            return 0;

        case WM_MOUSELEAVE:
            owner_.OnPointerLeave();
            return 0;

        default:
            if (msg == kWmFrameTick) {
                frame_clock_.TickHandled();
                // Disabled under a folder picker, whose own loop is running: its keys are the dialog's.
                if (IsWindowEnabled(hwnd_)) frame_clock_.RunOtherMessages();
                if (!hwnd_) return 0;  // one of them closed the overlay
                owner_.OnFrameTick();
                return 0;
            }
            if (msg == kEngineEventMessage) {
                owner_.OnEngineEvent(static_cast<EngineEvent>(wp));
                return 0;
            }
            if (msg == kWmRunOnUi) {
                std::unique_ptr<std::function<void()>> fn(reinterpret_cast<std::function<void()>*>(lp));
                if (*fn) (*fn)();
                return 0;
            }
            break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// ---------------------------------------------------------------------------------------------
// What the window is drawn through: the graphics device, its surfaces and the other displays' windows
// ---------------------------------------------------------------------------------------------

bool OverlayWindow::InitGraphics() {
    if (d3d_device_) return true;

    UINT d3d_flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
#if defined(_DEBUG)
    d3d_flags |= D3D11_CREATE_DEVICE_DEBUG;
#endif

    D3D_FEATURE_LEVEL feature_levels[] = {
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0,
        D3D_FEATURE_LEVEL_10_1,
        D3D_FEATURE_LEVEL_10_0
    };
    D3D_FEATURE_LEVEL created_level;

    // The GPU that drives the overlay's monitor, else the default one (see monitor_adapter.h).
    ComPtr<IDXGIAdapter1> monitor_adapter = SoftwareRendering() ? nullptr : AdapterForMonitor(monitor_);
    auto create = [&](IDXGIAdapter* adapter, UINT flags) {
        const D3D_DRIVER_TYPE type = adapter              ? D3D_DRIVER_TYPE_UNKNOWN
                                     : SoftwareRendering() ? D3D_DRIVER_TYPE_WARP
                                                           : D3D_DRIVER_TYPE_HARDWARE;
        return D3D11CreateDevice(adapter, type, nullptr, flags, feature_levels, ARRAYSIZE(feature_levels),
                                 D3D11_SDK_VERSION, &d3d_device_, &created_level, &d3d_context_);
    };

    // Video support lets the Clips preview decode on this same device (ClipPlayer). A device that
    // can't have it still draws the overlay; only the preview is lost.
    HRESULT hr = E_FAIL;
    if (monitor_adapter) {
        hr = create(monitor_adapter.Get(), d3d_flags | D3D11_CREATE_DEVICE_VIDEO_SUPPORT);
        if (FAILED(hr)) hr = create(monitor_adapter.Get(), d3d_flags);
        else video_device_ = true;
    }
    const bool on_monitor_gpu = SUCCEEDED(hr);
    if (FAILED(hr)) {
        hr = create(nullptr, d3d_flags | D3D11_CREATE_DEVICE_VIDEO_SUPPORT);
        video_device_ = SUCCEEDED(hr);
        if (FAILED(hr)) hr = create(nullptr, d3d_flags);
    }

    if (FAILED(hr)) {
        hr = D3D11CreateDevice(
            nullptr, D3D_DRIVER_TYPE_WARP, nullptr, d3d_flags,
            feature_levels, ARRAYSIZE(feature_levels), D3D11_SDK_VERSION,
            &d3d_device_, &created_level, &d3d_context_);
        if (FAILED(hr)) {
            ombra::Log::Error("OverlayHost: D3D11CreateDevice failed (0x%08X)", hr);
            return false;
        }
    }

    OpenTiming::Mark("device");

    hr = d3d_device_.As(&dxgi_device_);
    if (FAILED(hr)) return false;

    ComPtr<IDXGIAdapter> adapter;
    hr = dxgi_device_->GetAdapter(&adapter);
    if (FAILED(hr)) return false;

    hr = adapter->GetParent(IID_PPV_ARGS(&dxgi_factory_));
    if (FAILED(hr)) return false;
    if (DXGI_ADAPTER_DESC ad{}; SUCCEEDED(adapter->GetDesc(&ad))) {
        ombra::Log::Info("OverlayHost: drawing on %ls (%s)", ad.Description,
                         on_monitor_gpu ? "the monitor's GPU" : "default adapter");
    }

    D2D1_FACTORY_OPTIONS d2d_opts{};
#if defined(_DEBUG)
    d2d_opts.debugLevel = D2D1_DEBUG_LEVEL_INFORMATION;
#endif
    hr = D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory1), &d2d_opts,
                           reinterpret_cast<void**>(d2d_factory_.GetAddressOf()));
    if (FAILED(hr)) {
        ombra::Log::Error("OverlayHost: D2D1CreateFactory failed (0x%08X)", hr);
        return false;
    }

    hr = d2d_factory_->CreateDevice(dxgi_device_.Get(), &d2d_device_);
    if (FAILED(hr)) {
        ombra::Log::Error("OverlayHost: D2D1Factory::CreateDevice failed (0x%08X)", hr);
        return false;
    }

    hr = d2d_device_->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &d2d_context_);
    if (FAILED(hr)) {
        ombra::Log::Error("OverlayHost: CreateDeviceContext failed (0x%08X)", hr);
        return false;
    }

    OpenTiming::Mark("d2d");

    hr = DCompositionCreateDevice(dxgi_device_.Get(), __uuidof(IDCompositionDevice),
                                  reinterpret_cast<void**>(dcomp_device_.GetAddressOf()));
    if (FAILED(hr)) {
        ombra::Log::Error("OverlayHost: DCompositionCreateDevice failed (0x%08X)", hr);
        return false;
    }
    OpenTiming::Mark("dcomp");
    return true;
}

bool OverlayWindow::Compose(HWND hwnd, int width, int height, Surface& out) {
    if (!dxgi_factory_ || !dcomp_device_ || !hwnd) return false;

    DXGI_SWAP_CHAIN_DESC1 scd{};
    scd.Width = width;
    scd.Height = height;
    scd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    scd.Stereo = FALSE;
    scd.SampleDesc.Count = 1;
    scd.SampleDesc.Quality = 0;
    scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scd.BufferCount = 2;
    scd.Scaling = DXGI_SCALING_STRETCH;
    scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
    scd.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;

    const auto failed = [](HRESULT result, const char* what) {
        if (FAILED(result)) ombra::Log::Error("OverlayHost: %s failed (0x%08X)", what, result);
        return FAILED(result);
    };
    HRESULT hr = dxgi_factory_->CreateSwapChainForComposition(
        d3d_device_.Get(), &scd, nullptr, &out.swapchain);
    if (failed(hr, "CreateSwapChainForComposition")) return false;

    hr = dcomp_device_->CreateTargetForHwnd(hwnd, TRUE, &out.target);
    if (failed(hr, "CreateTargetForHwnd")) return false;

    hr = dcomp_device_->CreateVisual(&out.visual);
    if (failed(hr, "CreateVisual")) return false;

    hr = out.visual->SetContent(out.swapchain.Get());
    if (failed(hr, "SetContent")) return false;

    hr = out.target->SetRoot(out.visual.Get());
    if (failed(hr, "SetRoot")) return false;

    hr = dcomp_device_->Commit();
    if (failed(hr, "Commit")) return false;

    ComPtr<IDXGISurface> surface;
    hr = out.swapchain->GetBuffer(0, IID_PPV_ARGS(&surface));
    if (failed(hr, "GetBuffer")) return false;

    // DPI is fixed at 96 here on purpose -- the owner's scale (monitor DPI / 96) is the *only* scaling
    // mechanism, applied manually at every widget draw call. Setting this to the real monitor
    // DPI as well would double-scale everything on a high-DPI display: D2D would auto-scale its
    // logical-unit coordinate space AND every draw call would separately multiply by it.
    D2D1_BITMAP_PROPERTIES1 bp = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        96.0f, 96.0f);

    hr = d2d_context_->CreateBitmapFromDxgiSurface(surface.Get(), &bp, &out.bitmap);
    if (failed(hr, "CreateBitmapFromDxgiSurface")) return false;
    return true;
}

bool OverlayWindow::MakeTexture(int width, int height, Surface& out) {
    D3D11_TEXTURE2D_DESC td{};
    td.Width = width;
    td.Height = height;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    out.offscreen.Reset();
    if (FAILED(d3d_device_->CreateTexture2D(&td, nullptr, &out.offscreen))) return false;
    ComPtr<IDXGISurface> surface;
    if (FAILED(out.offscreen.As(&surface))) return false;
    const D2D1_BITMAP_PROPERTIES1 bp = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.0f, 96.0f);
    out.bitmap.Reset();
    return SUCCEEDED(d2d_context_->CreateBitmapFromDxgiSurface(surface.Get(), &bp, &out.bitmap));
}

bool OverlayWindow::MakeOffscreen(int width, int height) {
    if (!MakeTexture(width, height, own_)) return false;
    bounds_ = {0, 0, width, height};
    return true;
}

bool OverlayWindow::ReadFrame(std::vector<uint8_t>& bgra, int& width, int& height, bool second) const {
    ID3D11Texture2D* const from = !second ? own_.offscreen.Get() : side_windows_.empty() ? nullptr : side_windows_[0]->surface.offscreen.Get();
    if (!from) return false;
    D3D11_TEXTURE2D_DESC td{};
    from->GetDesc(&td);
    td.Usage = D3D11_USAGE_STAGING;
    td.BindFlags = 0;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> staging;
    if (FAILED(d3d_device_->CreateTexture2D(&td, nullptr, &staging))) return false;
    d3d_context_->CopyResource(staging.Get(), from);
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(d3d_context_->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return false;
    width  = static_cast<int>(td.Width);
    height = static_cast<int>(td.Height);
    bgra.resize(static_cast<size_t>(width) * height * 4);
    for (int y = 0; y < height; ++y) {
        std::memcpy(bgra.data() + static_cast<size_t>(y) * width * 4,
                    static_cast<const uint8_t*>(mapped.pData) + static_cast<size_t>(y) * mapped.RowPitch,
                    static_cast<size_t>(width) * 4);
    }
    d3d_context_->Unmap(staging.Get(), 0);
    return true;
}

HRESULT OverlayWindow::Draw(const Surface& on, const std::function<void(Canvas&)>& draw) {
    d2d_context_->SetTarget(on.bitmap.Get());
    d2d_context_->BeginDraw();
    Canvas canvas = CanvasOn(d2d_context_.Get());
    d2d_context_->Clear(D2D1::ColorF(0, 0, 0, 0));  // fully transparent -- desktop/game stays visible
    draw(canvas);
    return d2d_context_->EndDraw();
}

bool OverlayWindow::Frame(const std::function<bool(Canvas&)>& draw, const std::function<void(Canvas&, size_t)>& side) {
    if (!d2d_context_ || !own_.bitmap) return false;
    bool    again = false;
    HRESULT hr;
    do {
        hr = Draw(own_, [&](Canvas& canvas) { again = draw(canvas); });
    } while (SUCCEEDED(hr) && again);
    if (SUCCEEDED(hr) && own_.swapchain) hr = own_.swapchain->Present(1, 0);
    for (size_t i = 0; side && i < side_windows_.size() && SUCCEEDED(hr); ++i) {
        const Surface& on = side_windows_[i]->surface;
        hr = Draw(on, [&](Canvas& canvas) { side(canvas, i); });
        if (SUCCEEDED(hr) && on.swapchain) hr = on.swapchain->Present(0, 0);
    }
    d2d_context_->SetTarget(own_.bitmap.Get());  // not a side's, which may go before the next frame
    if (forced_frame_hr_ != S_OK) hr = forced_frame_hr_;
    if (FAILED(hr) && hr != frame_hr_)
        ombra::Log::Warn("overlay: a frame failed and wasn't shown (0x%08lX)", static_cast<unsigned long>(hr));
    frame_hr_ = hr;
    // A driver update or GPU reset. Everything drawn on this device is gone and the window would sit
    // frozen on top of the game, so close: this process ends and the next open starts on a new device.
    if (!device_lost_ && (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET ||
                          hr == DXGI_ERROR_DEVICE_HUNG || hr == D2DERR_RECREATE_TARGET)) {
        device_lost_ = true;
        ombra::Log::Warn("overlay: graphics device lost (0x%08lX, reason 0x%08lX) -- closing",
                          static_cast<unsigned long>(hr),
                          static_cast<unsigned long>(d3d_device_->GetDeviceRemovedReason()));
        Poster()([this] { owner_.OnClose(); });
    }
    return true;
}

void OverlayWindow::Surface::Detach() {
    bitmap.Reset();
    if (target) target->SetRoot(nullptr);
    visual.Reset();
    target.Reset();
    swapchain.Reset();
}

OverlayWindow::SideWindow::~SideWindow() {
    surface.Detach();
    if (hwnd) DestroyWindow(hwnd);
}

namespace {
ombra::ActiveDisplay DriverSecondDisplay(const RECT& bounds) { return {"\\\\?\\DISPLAY#BBB0002#2", "VG248", "second", false, bounds}; }
}  // namespace

bool OverlayWindow::SyncSides(bool wanted) {
    const std::vector<ombra::ActiveDisplay> before = displays_;
    const size_t                            windows = side_windows_.size();
    bool                                    changed = false;
    if (!wanted || !hwnd_) {
        side_windows_.clear();
        side_failures_.clear();
        displays_.clear();
        return false;
    }
    if (Headless()) {
        displays_.resize(1);
        displays_[0] = {"\\\\?\\DISPLAY#AAA0001#1", "Q27G4", "first", false, bounds_};
        if (!driver_second_.width) return false;
        if (!side_windows_.empty()) {
            displays_.push_back(DriverSecondDisplay(side_windows_[0]->bounds));
            return false;
        }
        auto side = std::make_unique<SideWindow>();
        side->window = this;
        side->device = "second";
        side->bounds = {bounds_.right, 0, bounds_.right + driver_second_.width, driver_second_.height};
        side->scale  = driver_second_.scale;
        if (!MakeTexture(driver_second_.width, driver_second_.height, side->surface)) return false;
        displays_.push_back(DriverSecondDisplay(side->bounds));
        side_windows_.push_back(std::move(side));
        return true;
    }
    displays_ = ombra::ActiveDisplays();
    if (displays_ != before) side_failures_.clear();
    MONITORINFOEXW own{};
    own.cbSize = sizeof(own);
    if (!GetMonitorInfoW(MonitorFromRect(&bounds_, MONITOR_DEFAULTTONEAREST), &own)) return false;
    // The overlay's window keeps the place it opened at: once its display has moved or changed size, the others
    // no longer lie where a drag would look for them.
    if (!EqualRect(&own.rcMonitor, &bounds_)) {
        side_windows_.clear();
        return windows > 0 || displays_ != before;
    }
    const std::string own_device = ombra::NarrowUtf8(own.szDevice);
    std::erase_if(side_windows_, [&](const std::unique_ptr<SideWindow>& w) {
        return w->device == own_device || std::none_of(displays_.begin(), displays_.end(), [&](const ombra::ActiveDisplay& d) {
            return d.device == w->device && EqualRect(&d.bounds, &w->bounds);
        });
    });
    for (const std::unique_ptr<SideWindow>& w : side_windows_)
        if (const float scale = static_cast<float>(GetDpiForWindow(w->hwnd)) / 96.0f; scale != w->scale) {
            w->scale = scale;
            changed  = true;
        }
    WNDCLASSEXW wc{};
    wc.cbSize        = sizeof(wc);
    wc.lpfnWndProc   = OverlayWindow::SideWndProc;
    wc.hInstance     = GetModuleHandleW(nullptr);
    wc.lpszClassName = kSideWindowClass;
    RegisterClassExW(&wc);
    for (const ombra::ActiveDisplay& d : displays_) {
        if (d.device == own_device || std::any_of(side_windows_.begin(), side_windows_.end(),
                                                  [&](const std::unique_ptr<SideWindow>& w) { return w->device == d.device; }))
            continue;
        constexpr int kTries = 5;  // one a second: a display just switched on may need a moment
        if (side_failures_[d.device] >= kTries) continue;
        const int w = d.bounds.right - d.bounds.left, h = d.bounds.bottom - d.bounds.top;
        auto side = std::make_unique<SideWindow>();
        side->window = this;
        side->device = d.device;
        side->bounds = d.bounds;
        // Never activated: the keys stay with the overlay's own window.
        side->hwnd = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, kSideWindowClass,
                                     L"" OMBRA_PRODUCT_NAME " Overlay", WS_POPUP, d.bounds.left, d.bounds.top, w, h, nullptr, nullptr,
                                     wc.hInstance, side.get());
        const DWORD window_error = side->hwnd ? 0 : GetLastError();
        if (!side->hwnd || !Compose(side->hwnd, w, h, side->surface)) {  // Compose logs its own reason
            const int tries = ++side_failures_[d.device];
            ombra::Log::Warn("overlay: no window on %s to arrange panels on (window error %lu, try %d of %d)", d.device.c_str(),
                             window_error, tries, kTries);
            continue;
        }
        side->scale = static_cast<float>(GetDpiForWindow(side->hwnd)) / 96.0f;
        ShowWindow(side->hwnd, SW_SHOWNOACTIVATE);
        side_windows_.push_back(std::move(side));
        changed = true;
    }
    return changed || side_windows_.size() != windows || displays_ != before;
}

LRESULT CALLBACK OverlayWindow::SideWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_NCCREATE)
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams));
    const auto* side = reinterpret_cast<const SideWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    OverlayWindow* window = side ? side->window : nullptr;
    if (!window || !window->hwnd_) return DefWindowProcW(hwnd, msg, wp, lp);
    switch (msg) {
        case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
        case WM_CLOSE:         return 0;
        case WM_SETCURSOR:     return window->Dispatch(msg, wp, lp);
        case WM_MOUSEWHEEL:
        case WM_CONTEXTMENU:   return window->Dispatch(msg, wp, lp);  // in the screen's coordinates
        default: break;
    }
    if (msg < WM_MOUSEFIRST || msg > WM_MOUSELAST) return DefWindowProcW(hwnd, msg, wp, lp);
    // After the user went to another app and came back with a click here.
    if (msg == WM_LBUTTONDOWN && GetForegroundWindow() != window->hwnd_) SetForegroundWindow(window->hwnd_);
    const int x = static_cast<short>(LOWORD(lp)) + side->bounds.left - window->bounds_.left;
    const int y = static_cast<short>(HIWORD(lp)) + side->bounds.top - window->bounds_.top;
    return window->Dispatch(msg, wp, MAKELPARAM(x, y));  // may close this window
}

}  // namespace ombra_ui
