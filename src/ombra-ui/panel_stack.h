// Where on-screen panels go: panels sharing a spot stack away from its edge in the order given.
// Pure geometry in physical pixels, shared by the live panels and what arranges them.
#pragma once

#include "ombra-ui/pixel_rect.h"
#include "ombra-ui/ui/containers.h"

#include <vector>

namespace ombra_ui {

struct StackPanel {
    ToastSpot spot     = ToastSpot::TopLeft;
    bool      attached = false;
    bool      in_clips = false;  // a window is captured or not as a whole, so these can't share one
    int       w = 0, h = 0;      // its card
};

// One window: neighbours in a spot that share their look and capture choice.
struct StackWindow {
    struct Item {
        size_t    panel = 0;  // index into the panels given
        PixelRect rect{};     // in the window. An attached one's is as wide as the shape it is part of
    };
    ToastSpot         spot     = ToastSpot::TopLeft;
    bool              attached = false;  // one shape grown from the edge; otherwise a card per item
    bool              docks    = false;  // attached, or it would be if nothing were kept clear
    bool              in_clips = false;
    PixelRect         bounds{};          // on the desktop, an attached shape's fillets included
    PixelRect         shape{};           // attached: the card in the window, without its fillets
    PixelPoint        home{};           // where `bounds` would start with nothing kept clear
    std::vector<Item> items;             // nearest the edge first
};

struct StackResult {
    std::vector<StackWindow> windows;
    std::vector<size_t>      hidden;  // no room left; in the order given
};

inline constexpr float kPanelMarginDip = 16.0f;  // floating: to the display's edges
inline constexpr float kPanelGapDip    = 8.0f;   // floating: between two

// `area`: the part of the display panels may use. `radius`: an attached shape's corners, in pixels.
// An empty panel is neither shown nor hidden. One that would leave the area or touch another spot's is hidden, and so is every later one in
// its spot: a small one never jumps the queue. Only what touches the edge can be attached, so an
// attached panel behind a window of another kind floats.
// `keep_clear`: on the desktop, at the top (the open overlay's header). A top spot that would touch one starts
// below them all instead, floating.
StackResult StackPanels(const std::vector<StackPanel>& panels, const PixelRect& area, float radius, float scale,
                        const std::vector<PixelRect>& keep_clear = {});

}  // namespace ombra_ui
