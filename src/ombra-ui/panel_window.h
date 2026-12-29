// The add-ons' on-screen panels, drawn by a process of their own (ombra-ui --panels HANDLE) that
// lives only while one is up over a game. PanelBoard is what it draws, without a window.
#pragma once

#include "ombra-ui/ui/canvas.h"
#include "ombra-ui/panel_buttons.h"
#include "ombra-ui/panel_stack.h"
#include "ombra-ui/ui/panel_view.h"
#include "ombra/panel_feed.h"

#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace ombra_ui {

class PanelBoard {
public:
    // What is up from now on. A panel sent as it was keeps its view and its revision.
    void Set(const ombra::PanelFeed& feed);
    // Measures them and places them in `area`, on the desktop. The theme's font scale must be `s`. `keep_clear` as StackPanels'.
    void Place(const Theme& t, const RECT& area, float s, const std::vector<RECT>& keep_clear = {});
    const std::vector<StackWindow>& Windows() const { return windows_; }
    // Those the last Place found no room for, by their place in the feed.
    const std::vector<size_t>& NoRoom() const { return no_room_; }
    void Draw(Canvas& canvas, const Theme& t, float s, const StackWindow& w);
    // The buttons in `w` that can be pressed, on the desktop.
    std::vector<PanelButtonAt> Buttons(const Theme& t, float s, const StackWindow& w);
    // The button the pointer is over, if it is in one of these, and whether it is held down there.
    // False: it looked so already.
    bool SetPointed(const PanelButtonId& pointed, bool down);
    // Differs from another window's, or the same one's before, if it would be drawn differently.
    // Of one scale and theme.
    std::vector<int64_t> Look(const StackWindow& w) const;

private:
    struct Panel {
        ombra::PanelFeed::Item     item;
        std::unique_ptr<PanelView> view;
        int64_t                    revision = 0;
    };
    // One file as it was then (0: not there); no icon: refused.
    struct Picture {
        uint64_t                        size = 0, written = 0;
        std::shared_ptr<const FileIcon> icon;
    };
    std::shared_ptr<const FileIcon> Load(const std::wstring& path);

    std::vector<Panel>       panels_;
    std::vector<StackWindow> windows_;
    std::vector<size_t>      no_room_;
    int64_t                  revisions_ = 0;
    std::map<std::wstring, Picture> pictures_;  // by file
};

// Draws what comes over `feed` (ombra/panel_feed.h) until it ends. Returns the process's exit code;
// not 0 when drawing failed, a lost graphics device included: the engine starts a new one.
int RunPanels(HANDLE feed);

// The panel windows on screen now that reach into `monitor`, on the desktop, whichever process drew
// them: a toast goes past these.
std::vector<RECT> PanelsOnScreen(const RECT& monitor);

// Has every panel window look whether it stands in a toast's place (ToastInPlaceOf). Doesn't wait.
void TellPanels();
// Has them see now whether the overlay is open, for their buttons and its header. Doesn't wait.
void WakePanels();
// What the open overlay shows at its top, in its window, for as long as that lives: panels in the way move below it.
// At most kHeaderParts.
inline constexpr size_t kHeaderParts = 4;
void SetHeaderParts(HWND overlay, const std::vector<RECT>& parts);
// Those of `overlay`, on the desktop.
std::vector<RECT> HeaderParts(HWND overlay);

}  // namespace ombra_ui
