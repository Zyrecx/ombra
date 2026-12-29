// What a frame drew as text, for `ombra-ui.exe --drive` (driver.cpp): find-by-text clicks, a text
// dump of the screen and overflow checks, without a widget tree to walk. Canvas::Text records
// what it draws; text drawn another way (panels) is reported with Note. Off in normal runs:
// `g_draw_probe` is null and the cost is one pointer test per string.
#pragma once

#include "ombra-ui/ui/canvas.h"

#include <string>
#include <vector>

namespace ombra_ui {

struct DrawnText {
    std::wstring text;
    Rect  rect{};          // layout box in view pixels (the canvas's origin added)
    float        text_w = 0.0f;   // measured ink box, view pixels
    float        text_h = 0.0f;
    int          lines  = 0;
    bool         overflow_x = false;  // a line is wider than the box and spills or is clipped
    bool         trimmed    = false;  // wider than the box, cut with the format's ellipsis on purpose
    bool         overflow_y = false;  // the lines are taller than the box
    bool         occluded   = false;  // drawn earlier, then covered by a popup (Occlude)
};

class DrawProbe {
public:
    void Clear() { texts.clear(); }
    // `origin`: the canvas's (Canvas::Origin), which the boxes are relative to.
    void Record(Point origin, const std::wstring& s, const TextFont& font, const Rect& r);
    // Text drawn some other way (a text field's scrolling layout): recorded where it shows, unmeasured.
    void Note(Point origin, const std::wstring& s, const Rect& r);
    // An opaque popup drawn over `r`: text already recorded under it can't be seen or clicked.
    void Occlude(Point origin, const Rect& r);
    // Text recorded since `first` that lies wholly outside the clip `r` (a scroll view's) was never
    // seen: marked occluded, so a card scrolled under the Save bar doesn't read as an overlap. Text
    // the clip cuts keeps only its visible part.
    void ClipSince(size_t first, Point origin, const Rect& r);

    // Text recorded since `first` was drawn on another display, `x`, `y` from this one.
    void MoveSince(size_t first, float x, float y);

    std::vector<DrawnText> texts;
};

extern DrawProbe* g_draw_probe;

}  // namespace ombra_ui
