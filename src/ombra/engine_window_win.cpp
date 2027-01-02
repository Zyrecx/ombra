#include "ombra/engine_window.h"

#include "ombra/brand.h"
#include "ombra/crash_upload.h"
#include "ombra/engine_loop.h"
#include "ombra/hotkeys_win.h"
#include "ombra/log.h"
#include "ombra/resource.h"
#include "ombra/tray.h"

#include <windows.h>

#include <atomic>
#include <optional>
#include <utility>

namespace ombra {

namespace {

// A real (not message-only) hidden top-level window: the tray's callback and menu need one, and a
// message-only window gets no broadcasts (TaskbarCreated, WM_ENDSESSION). Never shown.
// scripts/stop-engine.ps1 finds it by this name.
constexpr wchar_t kClassName[] = L"OmbraEngineWindow";
// WM_APP-based, as Shell_NotifyIconW's callback should be: it can't collide with a system message.
constexpr UINT kTrayCallbackMessage = WM_APP + 1;
// {6FE69556-704A-47A0-8F24-C28D936FDA47}; spelled out so this file doesn't need INITGUID.
constexpr GUID kConsoleDisplayStateGuid = {0x6fe69556, 0x704a, 0x47a0,
                                           {0x8f, 0x24, 0xc2, 0x8d, 0x93, 0x6f, 0xda, 0x47}};

WindowHotkeys* g_hotkeys = nullptr;  // for the loop and the window

class LoopHotkeys final : public WindowHotkeys {
public:
    LoopHotkeys(std::vector<HotkeyActionSpec> actions, HotkeyPolicy policy) : WindowHotkeys(std::move(actions), policy) {
        g_hotkeys = this;
    }
    ~LoopHotkeys() { g_hotkeys = nullptr; }
};

class HiddenWindow final : public EngineWindow {
public:
    ~HiddenWindow() override {
        HideTray();
        if (hwnd_) DestroyWindow(hwnd_);
    }

    bool Create() {
        const HINSTANCE hinst = GetModuleHandleW(nullptr);
        WNDCLASSW       wc{};
        wc.lpfnWndProc   = WndProc;
        wc.hInstance     = hinst;
        wc.hIcon         = LoadIconW(hinst, MAKEINTRESOURCEW(IDI_APP_ICON));
        wc.lpszClassName = kClassName;
        if (!RegisterClassW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
            Log::Error("RegisterClassW failed for the resident engine window (err=%lu)", GetLastError());
            return false;
        }
        hwnd_ = CreateWindowW(kClassName, L"" OMBRA_PRODUCT_NAME, WS_OVERLAPPED, 0, 0, 0, 0, nullptr, nullptr, hinst, this);
        if (!hwnd_) {
            Log::Error("CreateWindowW failed for the resident engine window (err=%lu)", GetLastError());
            return false;
        }
        // Delivers the current state at once, then each change. Failing is not fatal: without it the
        // audio captures stay open through standby.
        display_notify_ = RegisterPowerSettingNotification(hwnd_, &kConsoleDisplayStateGuid, DEVICE_NOTIFY_WINDOW_HANDLE);
        if (!display_notify_)
            Log::Warn("RegisterPowerSettingNotification(display state) failed (err=%lu); audio stays open while the display is off",
                      GetLastError());
        return true;
    }

    bool DisplayOff() const override { return display_off_.load(std::memory_order_relaxed); }

    // On the thread WndProc runs on, so no change is missed between these two.
    void SetDisplaySink(std::function<void(bool)> sink) override {
        display_sink_ = std::move(sink);
        if (display_sink_) display_sink_(DisplayOff());
    }

    EngineTray* ShowTray(const std::string& accent, const std::string& theme) override {
        tray_ = std::make_unique<Tray>(hwnd_, kTrayCallbackMessage, [] { PostQuitMessage(0); }, accent, theme);
        return tray_.get();
    }
    // Out of WndProc's reach before it goes.
    void HideTray() override { const std::unique_ptr<Tray> tray = std::move(tray_); }

    HWND Handle() const { return hwnd_; }

private:
    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
        if (msg == WM_NCCREATE)
            SetWindowLongPtrW(hwnd, GWLP_USERDATA,
                              reinterpret_cast<LONG_PTR>(reinterpret_cast<const CREATESTRUCTW*>(lparam)->lpCreateParams));
        auto* self = reinterpret_cast<HiddenWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        const std::optional<LRESULT> answer = self ? self->OnMessage(hwnd, msg, wparam, lparam) : std::nullopt;
        return answer ? *answer : DefWindowProcW(hwnd, msg, wparam, lparam);
    }

    // Empty: not ours.
    std::optional<LRESULT> OnMessage(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
        // Windows is shutting down, restarting or signing out and may end the process once this returns.
        // First, so no other handler can swallow it.
        if (msg == WM_ENDSESSION && wparam) {
            crash_upload::EndRun();
            return 0;
        }
        if (msg == WM_POWERBROADCAST && wparam == PBT_POWERSETTINGCHANGE && lparam) {
            const auto* s = reinterpret_cast<const POWERBROADCAST_SETTING*>(lparam);
            if (s->PowerSetting == kConsoleDisplayStateGuid && s->DataLength == sizeof(DWORD)) {
                const bool off = *reinterpret_cast<const DWORD*>(s->Data) == 0;  // 0 off, 1 on, 2 dimmed
                display_off_.store(off, std::memory_order_relaxed);
                if (display_sink_) display_sink_(off);
            }
            return TRUE;
        }
        if (g_hotkeys && g_hotkeys->HandleWindowMessage(hwnd, msg, wparam, lparam)) return 0;
        if (tray_ && tray_->HandleWindowMessage(hwnd, msg, wparam, lparam)) return 0;
        if (msg == WM_DESTROY) {
            if (display_notify_) UnregisterPowerSettingNotification(display_notify_);
            display_notify_ = nullptr;
            PostQuitMessage(0);
            return 0;
        }
        if (msg == WM_NCDESTROY) hwnd_ = nullptr;
        return std::nullopt;
    }

    HWND                      hwnd_           = nullptr;
    HPOWERNOTIFY              display_notify_ = nullptr;
    std::atomic<bool>         display_off_{false};
    std::function<void(bool)> display_sink_;
    std::unique_ptr<Tray>     tray_;
};

// CTRL_CLOSE_EVENT deliberately excluded: Windows gives that handler only ~5 seconds before
// force-terminating the process, and teardown (saves, encoders, capture) runs on the loop's thread on
// its own schedule. CTRL_C_EVENT and CTRL_BREAK_EVENT carry no such deadline. Closing the console
// window outright is not a supported way to stop the resident engine.
BOOL WINAPI OnConsoleCtrl(DWORD ctrl_type) {
    if (ctrl_type != CTRL_C_EVENT && ctrl_type != CTRL_BREAK_EVENT) return FALSE;
    QuitEngineLoop();
    return TRUE;
}

}  // namespace

std::unique_ptr<EngineWindow> EngineWindow::Open() {
    auto window = std::make_unique<HiddenWindow>();
    if (!window->Create()) return nullptr;
    return window;
}

std::unique_ptr<HotkeyRegistry> MakeHotkeys(std::vector<HotkeyActionSpec> actions, HotkeyPolicy policy, EngineWindow* window) {
    auto hotkeys = std::make_unique<LoopHotkeys>(std::move(actions), policy);
    // Before registering: WM_HOTKEY goes to this window, so a press during the tray menu isn't lost.
    if (window) hotkeys->SetNotifyWindow(static_cast<HiddenWindow*>(window)->Handle());
    return hotkeys;
}

void StopOnCtrlC(bool on) { SetConsoleCtrlHandler(OnConsoleCtrl, on); }

void RunEngineLoop() {
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (msg.message == WM_HOTKEY) {  // to the window, or to the thread without one
            if (g_hotkeys) g_hotkeys->DispatchWmHotkey(msg.wParam, msg.lParam, msg.time);
            continue;
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
}

}  // namespace ombra
