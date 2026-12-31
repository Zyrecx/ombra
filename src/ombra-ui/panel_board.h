// What the add-ons' on-screen panels draw and where, without a window: for the process that shows them over a
// game (panel_window.h) and for the HUD editor.
#pragma once

#include "ombra-ui/panel_stack.h"
#include "ombra-ui/ui/canvas.h"
#include "ombra-ui/ui/panel_view.h"
#include "ombra/panel_feed.h"

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace ombra_ui {

struct PanelButtonId {
    std::string addon, panel, button;
    bool operator==(const PanelButtonId&) const = default;
    bool None() const { return button.empty(); }
};

// The surface a button stands on. The overlay doesn't dim it.
struct PanelCard {
    PixelRect at{};     // on the desktop; an attached one's without its fillets
    float     radius = 0;
    int       spot   = -1;  // attached: the ToastSpot its shape grows from
    // On its way to `at` (PopupSlide): how far off it began, and when (motion::NowMs, one clock for all processes).
    PixelPoint from{};
    double     since_ms = 0;
    bool       Moving(double now_ms) const;
    PixelRect  Now(double now_ms) const;
    bool       operator==(const PanelCard& o) const {
        return SameRect(at, o.at) && radius == o.radius && spot == o.spot && from.x == o.from.x && from.y == o.from.y &&
               since_ms == o.since_ms;
    }
};

struct PanelButtonAt {
    PanelButtonId id;
    PixelRect     at{};            // on the desktop
    void*         over = nullptr;  // the window it is drawn in: its own goes right above that one, never higher
    PanelCard     card{};
};

class PanelBoard {
public:
    // What is up from now on. A panel sent as it was keeps its view and its revision.
    void Set(const ombra::PanelFeed& feed);
    // Measures them and places them in `area`, on the desktop. The theme's font scale must be `s`. `keep_clear` as StackPanels'.
    void Place(const Theme& t, const PixelRect& area, float s, const std::vector<PixelRect>& keep_clear = {});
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
        uint64_t                        size = 0;
        int64_t                         written = 0;
        std::shared_ptr<const FileIcon> icon;
    };
    std::shared_ptr<const FileIcon> Load(const std::wstring& path);

    std::vector<Panel>       panels_;
    std::vector<StackWindow> windows_;
    std::vector<size_t>      no_room_;
    int64_t                  revisions_ = 0;
    std::map<std::wstring, Picture> pictures_;  // by file
};

}  // namespace ombra_ui
