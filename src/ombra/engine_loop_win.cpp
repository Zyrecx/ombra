#include "ombra/engine_loop.h"

#include "ombra/log.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <utility>

namespace ombra {

namespace {
// A message posted to the thread, not PostQuitMessage: that one reaches only the calling thread's own
// queue, and the callers are console handler, pipe and watchdog threads.
std::atomic<DWORD> g_loop_thread{0};
std::atomic<bool>  g_loop_ended{false};

// The step has a window of its own: the tray menu runs its own message loop, which delivers window
// messages and timers but loses a thread's.
constexpr wchar_t  kStepWindowClass[] = L"OmbraLoopStep";
constexpr UINT     kStepMessage       = WM_APP + 1;
constexpr UINT_PTR kStepTimerId       = 1;
std::atomic<HWND>  g_step_window{nullptr};
LoopStep           g_step;  // the loop's thread only

LRESULT CALLBACK StepWndProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    if (msg != kStepMessage && !(msg == WM_TIMER && wparam == kStepTimerId)) return DefWindowProcW(hwnd, msg, wparam, lparam);
    const auto again = g_step ? g_step() : std::nullopt;
    if (again) SetTimer(hwnd, kStepTimerId, static_cast<UINT>((std::max)(again->count(), decltype(again->count()){0})), nullptr);
    else KillTimer(hwnd, kStepTimerId);
    return 0;
}

// Its timer and the wakes still queued go with the window.
void DropStep() {
    if (const HWND window = g_step_window.exchange(nullptr)) DestroyWindow(window);
    g_step = nullptr;
}
}  // namespace

void SetEngineLoopThread() {
    g_loop_ended  = false;
    g_loop_thread = GetCurrentThreadId();
}

void EngineLoopEnded() {
    g_loop_ended = true;
    DropStep();
}

bool SetLoopStep(LoopStep step) {
    DropStep();
    if (!step) return true;
    g_step = std::move(step);
    WNDCLASSW wc{};
    wc.lpfnWndProc   = StepWndProc;
    wc.hInstance     = GetModuleHandleW(nullptr);
    wc.lpszClassName = kStepWindowClass;
    RegisterClassW(&wc);  // fails when it already exists, which is fine
    const HWND window = CreateWindowExW(0, kStepWindowClass, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, wc.hInstance, nullptr);
    if (!window) Log::Error("engine loop       no window for its step (err=%lu): it never runs", GetLastError());
    g_step_window = window;
    return window != nullptr;
}

void WakeLoopStep() {
    if (const HWND window = g_step_window.load()) PostMessageW(window, kStepMessage, 0, 0);
}

bool EngineLoopRunning() { return g_loop_thread.load() != 0 && !g_loop_ended.load(); }

bool QuitEngineLoop() {
    const DWORD thread = g_loop_thread.load();
    return thread != 0 && PostThreadMessageW(thread, WM_QUIT, 0, 0);
}

}  // namespace ombra
