#include "ombra-ui/ui/draw_probe.h"

#include <wrl/client.h>

#include <algorithm>

namespace ombra_ui {

DrawProbe* g_draw_probe = nullptr;

namespace {

D2D1_RECT_F ToView(D2D1_POINT_2F origin, const D2D1_RECT_F& r) {
    // Text squeezed into less than no room has its corners swapped.
    return D2D1::RectF((std::min)(r.left, r.right) + origin.x, (std::min)(r.top, r.bottom) + origin.y,
                       (std::max)(r.left, r.right) + origin.x, (std::max)(r.top, r.bottom) + origin.y);
}

// `own_layout`: the trimming check below changes the layout, so only on one made for measuring.
void Measure(IDWriteTextLayout* layout, float box_w, float box_h, DrawnText& t, bool own_layout) {
    DWRITE_TEXT_METRICS m{};
    if (FAILED(layout->GetMetrics(&m))) return;
    t.text_w = m.width;
    t.text_h = m.height;
    t.lines  = m.lineCount;
    // Half a pixel of slack: DirectWrite's fractional advances round differently from the boxes.
    t.overflow_x = m.width > box_w + 0.5f;
    // Vertically, a line a pixel or two taller than a tight box isn't clipped (Canvas::Text doesn't
    // clip); a fifth of a line over means a wrapped line spilling out.
    t.overflow_y = m.height > box_h + (std::max)(2.0f, 0.2f * m.height / (std::max)(1u, m.lineCount));
    // A trimmed line (ellipsis) reports the trimmed width; compare against the untrimmed one.
    DWRITE_TRIMMING trim{};
    Microsoft::WRL::ComPtr<IDWriteInlineObject> sign;
    if (own_layout && SUCCEEDED(layout->GetTrimming(&trim, &sign)) && trim.granularity != DWRITE_TRIMMING_GRANULARITY_NONE) {
        DWRITE_TRIMMING none{DWRITE_TRIMMING_GRANULARITY_NONE, 0, 0};
        layout->SetTrimming(&none, nullptr);
        if (SUCCEEDED(layout->GetMetrics(&m)) && m.widthIncludingTrailingWhitespace > box_w + 0.5f) {
            t.trimmed    = true;
            t.overflow_x = false;
        }
    }
}

}  // namespace

void DrawProbe::Record(D2D1_POINT_2F origin, const std::wstring& s, IDWriteTextFormat* fmt, const D2D1_RECT_F& r) {
    DrawnText t;
    t.text = s;
    t.rect = ToView(origin, r);
    const float w = (std::max)(0.0f, r.right - r.left), h = (std::max)(0.0f, r.bottom - r.top);
    Microsoft::WRL::ComPtr<IDWriteTextLayout> layout;
    if (dwrite_ && fmt && SUCCEEDED(dwrite_->CreateTextLayout(s.c_str(), static_cast<UINT32>(s.size()), fmt, w, h, &layout))) Measure(layout.Get(), w, h, t, true);
    texts.push_back(std::move(t));
}

void DrawProbe::Occlude(D2D1_POINT_2F origin, const D2D1_RECT_F& r) {
    const D2D1_RECT_F v = ToView(origin, r);
    for (DrawnText& t : texts) {
        if (t.rect.left < v.right && t.rect.right > v.left && t.rect.top < v.bottom && t.rect.bottom > v.top)
            t.occluded = true;
    }
}

void DrawProbe::MoveSince(size_t first, float x, float y) {
    for (size_t i = first; i < texts.size(); ++i) {
        D2D1_RECT_F& r = texts[i].rect;
        r = D2D1::RectF(r.left + x, r.top + y, r.right + x, r.bottom + y);
    }
}

void DrawProbe::ClipSince(size_t first, D2D1_POINT_2F origin, const D2D1_RECT_F& r) {
    const D2D1_RECT_F v = ToView(origin, r);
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

void DrawProbe::Note(D2D1_POINT_2F origin, const std::wstring& s, const D2D1_RECT_F& r) {
    DrawnText t;
    t.text = s;
    t.rect = ToView(origin, r);
    texts.push_back(std::move(t));
}

}  // namespace ombra_ui
