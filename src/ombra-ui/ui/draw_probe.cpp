#include "ombra-ui/ui/draw_probe.h"

#include <algorithm>

namespace ombra_ui {

DrawProbe* g_draw_probe = nullptr;

namespace {

Rect ToView(Point origin, const Rect& r) {
    // Text squeezed into less than no room has its corners swapped.
    return D2D1::RectF((std::min)(r.left, r.right) + origin.x, (std::min)(r.top, r.bottom) + origin.y,
                       (std::max)(r.left, r.right) + origin.x, (std::max)(r.top, r.bottom) + origin.y);
}

}  // namespace

void DrawProbe::Record(Point origin, const std::wstring& s, const TextFont& font, const Rect& r) {
    DrawnText t;
    t.text = s;
    t.rect = ToView(origin, r);
    const float w = (std::max)(0.0f, r.right - r.left), h = (std::max)(0.0f, r.bottom - r.top);
    const TextMetrics m = MeasureText(font, s, w, h);
    t.text_w = m.width;
    t.text_h = m.height;
    t.lines  = m.lines;
    // Half a pixel of slack: fractional advances round differently from the boxes. A line cut with the
    // font's ellipsis reports the cut width; compare the uncut one.
    t.trimmed    = UntrimmedWidth(font, s, w, h) > w + 0.5f;
    t.overflow_x = !t.trimmed && m.width > w + 0.5f;
    // Vertically, a line a pixel or two taller than a tight box isn't clipped (Canvas::Text doesn't
    // clip); a fifth of a line over means a wrapped line spilling out.
    t.overflow_y = m.height > h + (std::max)(2.0f, 0.2f * m.height / (std::max)(1, m.lines));
    texts.push_back(std::move(t));
}

void DrawProbe::Occlude(Point origin, const Rect& r) {
    const Rect v = ToView(origin, r);
    for (DrawnText& t : texts) {
        if (t.rect.left < v.right && t.rect.right > v.left && t.rect.top < v.bottom && t.rect.bottom > v.top)
            t.occluded = true;
    }
}

void DrawProbe::MoveSince(size_t first, float x, float y) {
    for (size_t i = first; i < texts.size(); ++i) {
        Rect& r = texts[i].rect;
        r = D2D1::RectF(r.left + x, r.top + y, r.right + x, r.bottom + y);
    }
}

void DrawProbe::ClipSince(size_t first, Point origin, const Rect& r) {
    const Rect v = ToView(origin, r);
    for (size_t i = first; i < texts.size(); ++i) {
        DrawnText& t = texts[i];
        if (t.rect.left >= v.right || t.rect.right <= v.left || t.rect.top >= v.bottom || t.rect.bottom <= v.top) {
            t.occluded = true;
        } else {
            // Cut by the clip (a row half scrolled out, a long text in its field): only the part inside shows, or can be clicked.
            t.rect.top = (std::max)(t.rect.top, v.top);
            t.rect.bottom = (std::min)(t.rect.bottom, v.bottom);
            t.rect.left = (std::max)(t.rect.left, v.left);
            t.rect.right = (std::min)(t.rect.right, v.right);
        }
    }
}

void DrawProbe::Note(Point origin, const std::wstring& s, const Rect& r) {
    DrawnText t;
    t.text = s;
    t.rect = ToView(origin, r);
    texts.push_back(std::move(t));
}

}  // namespace ombra_ui
