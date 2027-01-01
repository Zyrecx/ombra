#include "ombra/panel_watch.h"

#include "ombra/fullscreen.h"
#include "ombra/util.h"

#include <windows.h>

namespace ombra {

PanelScreen LookForPanels(uint32_t pid) {
    const std::vector<WindowCandidate> windows = SnapshotTargetWindows();
    const int                          game    = GameWindowOf(windows, pid);
    PanelScreen                        out = DecidePanels(windows, game, game >= 0 && GameOwnsDisplay(windows[static_cast<size_t>(game)].id));
    out.displays = ActiveDisplays();
    out.covered  = CoveredDisplays(windows, out.displays, pid);
    if (game >= 0) {
        MONITORINFOEXW info{};
        info.cbSize = sizeof(info);
        const HWND hwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(windows[static_cast<size_t>(game)].id));
        if (GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &info)) out.game_device = NarrowUtf8(info.szDevice);
    }
    return out;
}

}  // namespace ombra
