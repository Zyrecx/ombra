#pragma once

// The input half of a scrolling view's scrollbar, for a mouse without a wheel: the thumb
// paint::ScrollThumb draws can be dragged, and a press on the track beside it pages by one view,
// as a Win32 scrollbar does. The view places it where it draws the thumb, in the coordinates its
// mouse events arrive in, and keeps the offset itself.

#include "ombra-ui/ui/paint.h"

namespace ombra_ui {

class ScrollBar {
public:
    // The thumb centred on x `cx`, its track `view_h` from `top` over `content_h`; a press within
    // `half_w` of `cx` is the bar's. `min_h`: the thumb's least height, as ScrollThumb draws it.
    void Place(float cx, float top, float view_h, float content_h, float min_h, float half_w) {
        cx_ = cx, top_ = top, view_h_ = view_h, content_h_ = content_h, min_h_ = min_h, half_w_ = half_w;
    }
    bool Dragging() const { return dragging_; }

    // A press on the bar takes it: on the thumb it starts a drag, above or below pages one view
    // toward it. Writes the new offset to `scroll_y`.
    bool Press(Point pt, float& scroll_y) {
        const paint::ThumbSpan k = Span(scroll_y);
        if (k.h <= 0 || pt.x < cx_ - half_w_ || pt.x > cx_ + half_w_ || pt.y < top_ || pt.y > top_ + view_h_) return false;
        if (pt.y < k.y) scroll_y = Clamp(scroll_y - view_h_);
        else if (pt.y > k.y + k.h) scroll_y = Clamp(scroll_y + view_h_);
        else dragging_ = true, grab_y_ = pt.y, grab_scroll_ = scroll_y;
        return true;
    }
    // While dragging: the offset that keeps the thumb under the pointer. False when not dragging.
    bool Drag(Point pt, float& scroll_y) const {
        if (!dragging_) return false;
        const float travel = view_h_ - Span(scroll_y).h;
        if (travel > 0) scroll_y = Clamp(grab_scroll_ + (pt.y - grab_y_) * (content_h_ - view_h_) / travel);
        return true;
    }
    // Any release ends a drag, wherever it lands (WM_CAPTURECHANGED sends one off-window).
    bool Release() {
        const bool was = dragging_;
        dragging_ = false;
        return was;
    }

private:
    paint::ThumbSpan Span(float scroll_y) const { return paint::ScrollThumbSpan(top_, view_h_, content_h_, scroll_y, min_h_); }
    float Clamp(float y) const { return std::clamp(y, 0.0f, (std::max)(0.0f, content_h_ - view_h_)); }
    float cx_ = 0, top_ = 0, view_h_ = 0, content_h_ = 0, min_h_ = 0, half_w_ = 0;
    bool  dragging_ = false;
    float grab_y_ = 0, grab_scroll_ = 0;
};

}  // namespace ombra_ui
