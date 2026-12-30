#include "ombra/window_target.h"

#include "ombra/util.h"

#include <windows.h>
#include <dwmapi.h>

namespace ombra {

std::vector<WindowCandidate> SnapshotTargetWindows() {
    struct Ctx {
        HWND                         foreground;
        std::vector<WindowCandidate> out;
    } ctx{GetForegroundWindow(), {}};

    EnumWindows(
        [](HWND hwnd, LPARAM lparam) -> BOOL {
            auto* c = reinterpret_cast<Ctx*>(lparam);
            if (!IsWindowVisible(hwnd) || GetWindow(hwnd, GW_OWNER) != nullptr) return TRUE;
            if (hwnd == GetShellWindow()) return TRUE;
            const LONG ex_style = GetWindowLongW(hwnd, GWL_EXSTYLE);
            if (ex_style & WS_EX_TOOLWINDOW) return TRUE;
            // Cloaked: e.g. UWP shell surfaces that report visible but are never composited.
            BOOL cloaked = FALSE;
            if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked)
                return TRUE;

            WindowCandidate w;
            w.id = reinterpret_cast<uint64_t>(hwnd);
            wchar_t title[256]{};
            GetWindowTextW(hwnd, title, 255);
            w.title = title;

            DWORD pid = 0;
            GetWindowThreadProcessId(hwnd, &pid);
            w.pid        = pid;
            w.click_through = (ex_style & WS_EX_LAYERED) && (ex_style & WS_EX_TRANSPARENT);
            w.image_path = ProcessImagePath(pid);
            if (IsOmbraImage(w.image_path)) return TRUE;

            w.minimized  = IsIconic(hwnd) != FALSE;
            w.maximized  = IsZoomed(hwnd) && (GetWindowLongW(hwnd, GWL_STYLE) & WS_CAPTION) == WS_CAPTION;
            w.foreground = hwnd == c->foreground;
            RECT rc{};
            if (!w.minimized && GetWindowRect(hwnd, &rc)) {
                w.left = rc.left, w.top = rc.top, w.right = rc.right, w.bottom = rc.bottom;
                w.area = static_cast<int64_t>(rc.right - rc.left) * (rc.bottom - rc.top);
                MONITORINFO mi{};
                mi.cbSize = sizeof(mi);
                if (GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &mi)) {
                    w.covers_monitor = rc.left <= mi.rcMonitor.left && rc.top <= mi.rcMonitor.top &&
                                       rc.right >= mi.rcMonitor.right && rc.bottom >= mi.rcMonitor.bottom;
                }
            }
            c->out.push_back(std::move(w));
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&ctx));
    return ctx.out;
}

}  // namespace ombra
