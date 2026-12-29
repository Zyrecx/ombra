#include "ombra-ui/ui/widget.h"
#include "ombra-ui/ui/paint.h"
#include "ombra/i18n.h"

#include <wrl/client.h>
#include <cmath>
#include <cstdio>
#include <cwchar>
#include <algorithm>

namespace ombra_ui {

using Microsoft::WRL::ComPtr;

// Shared with toast_window.cpp (a short-lived popup process with no widget/hover/click machinery
// of its own) -- declared in widget.h so both draw call sites can reuse the same rounded-rect/icon
// primitives instead of a duplicate copy. Everything else in this file's helper block stays
// file-local; only these two needed to cross the file boundary.
void DrawRoundedBox(ID2D1DeviceContext* dc, const D2D1_RECT_F& rect, float radius,
                    ID2D1Brush* fill, ID2D1Brush* border, float border_width) {
    if (!dc) return;
    const float clamped_r = (std::min)(radius, (std::min)(rect.right - rect.left, rect.bottom - rect.top) * 0.5f);
    D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(rect, clamped_r, clamped_r);
    if (fill) dc->FillRoundedRectangle(&rr, fill);
    if (border && border_width > 0.0f) dc->DrawRoundedRectangle(&rr, border, border_width);
}

namespace {

ComPtr<ID2D1SolidColorBrush> Brush(ID2D1DeviceContext* dc, const D2D1_COLOR_F& col) {
    ComPtr<ID2D1SolidColorBrush> b;
    dc->CreateSolidColorBrush(col, &b);
    return b;
}

}  // namespace

void DrawIcon(ID2D1DeviceContext* dc, const Theme& theme, IconType icon, float cx, float cy, float size,
             ID2D1Brush* brush, const D2D1_COLOR_F* dot_color) {
    if (!dc || !brush || icon == IconType::None) return;
    if (DrawSvgIcon(dc, theme, icon, cx, cy, size, brush, dot_color)) return;

    const float hs = size * 0.5f;
    switch (icon) {
        case IconType::Save: {
            D2D1_RECT_F body = D2D1::RectF(cx - hs, cy - hs, cx + hs, cy + hs);
            dc->DrawRoundedRectangle(D2D1::RoundedRect(body, 1.5f, 1.5f), brush, 1.6f);
            D2D1_RECT_F top = D2D1::RectF(cx - hs * 0.45f, cy - hs, cx + hs * 0.45f, cy - hs * 0.15f);
            dc->FillRectangle(&top, brush);
            break;
        }
        case IconType::Replay: {
            // Fallback only (SVG unavailable) -- a ~300-degree ring standing in for a circular
            // "replay" arrow, same arc-geometry technique DrawNavBar's connected-corner uses.
            ComPtr<ID2D1Factory> factory;
            dc->GetFactory(&factory);
            ComPtr<ID2D1PathGeometry> geo;
            if (factory && SUCCEEDED(factory->CreatePathGeometry(&geo)) && geo) {
                ComPtr<ID2D1GeometrySink> sink;
                if (SUCCEEDED(geo->Open(&sink)) && sink) {
                    const float r = hs * 0.85f;
                    const float start_ang = -0.4f, sweep = 5.0f;
                    D2D1_POINT_2F p0 = D2D1::Point2F(cx + r * std::cos(start_ang), cy + r * std::sin(start_ang));
                    D2D1_POINT_2F p1 = D2D1::Point2F(cx + r * std::cos(start_ang + sweep), cy + r * std::sin(start_ang + sweep));
                    sink->BeginFigure(p0, D2D1_FIGURE_BEGIN_HOLLOW);
                    sink->AddArc(D2D1::ArcSegment(p1, D2D1::SizeF(r, r), 0.0f, D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_LARGE));
                    sink->EndFigure(D2D1_FIGURE_END_OPEN);
                    sink->Close();
                    dc->DrawGeometry(geo.Get(), brush, 1.6f);
                }
            }
            dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), hs * 0.12f, hs * 0.12f), brush);
            break;
        }
        case IconType::Camera: {
            D2D1_RECT_F body = D2D1::RectF(cx - hs, cy - hs * 0.45f, cx + hs, cy + hs * 0.85f);
            dc->DrawRoundedRectangle(D2D1::RoundedRect(body, 2.0f, 2.0f), brush, 1.6f);
            dc->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy + hs * 0.2f), hs * 0.4f, hs * 0.4f), brush, 1.6f);
            break;
        }
        case IconType::Toggle: {
            D2D1_RECT_F left = D2D1::RectF(cx - hs * 0.7f, cy - hs, cx - hs * 0.2f, cy + hs);
            D2D1_RECT_F right = D2D1::RectF(cx + hs * 0.2f, cy - hs, cx + hs * 0.7f, cy + hs);
            dc->FillRectangle(&left, brush);
            dc->FillRectangle(&right, brush);
            break;
        }
        case IconType::Folder: {
            D2D1_RECT_F body = D2D1::RectF(cx - hs, cy - hs * 0.35f, cx + hs, cy + hs * 0.85f);
            dc->DrawRoundedRectangle(D2D1::RoundedRect(body, 2.0f, 2.0f), brush, 1.6f);
            D2D1_RECT_F tab = D2D1::RectF(cx - hs, cy - hs * 0.75f, cx - hs * 0.15f, cy - hs * 0.35f);
            dc->FillRectangle(&tab, brush);
            break;
        }
        case IconType::Settings: {
            float r_outer = hs * 0.55f;
            dc->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r_outer, r_outer), brush, 2.5f);
            for (int i = 0; i < 6; ++i) {
                float ang = static_cast<float>(i) * 3.14159265f / 3.0f;
                float x0 = cx + std::cos(ang) * r_outer, y0 = cy + std::sin(ang) * r_outer;
                float x1 = cx + std::cos(ang) * hs * 0.9f, y1 = cy + std::sin(ang) * hs * 0.9f;
                dc->DrawLine(D2D1::Point2F(x0, y0), D2D1::Point2F(x1, y1), brush, 3.0f);
            }
            break;
        }
        case IconType::Close: {
            dc->DrawLine(D2D1::Point2F(cx - hs * 0.7f, cy - hs * 0.7f),
                         D2D1::Point2F(cx + hs * 0.7f, cy + hs * 0.7f), brush, 1.6f);
            dc->DrawLine(D2D1::Point2F(cx + hs * 0.7f, cy - hs * 0.7f),
                         D2D1::Point2F(cx - hs * 0.7f, cy + hs * 0.7f), brush, 1.6f);
            break;
        }
        case IconType::Plus: {
            dc->DrawLine(D2D1::Point2F(cx - hs * 0.8f, cy), D2D1::Point2F(cx + hs * 0.8f, cy), brush, 1.6f);
            dc->DrawLine(D2D1::Point2F(cx, cy - hs * 0.8f), D2D1::Point2F(cx, cy + hs * 0.8f), brush, 1.6f);
            break;
        }
        case IconType::Check: {
            dc->DrawLine(D2D1::Point2F(cx - hs * 0.7f, cy),
                         D2D1::Point2F(cx - hs * 0.1f, cy + hs * 0.6f), brush, 2.0f);
            dc->DrawLine(D2D1::Point2F(cx - hs * 0.1f, cy + hs * 0.6f),
                         D2D1::Point2F(cx + hs * 0.8f, cy - hs * 0.6f), brush, 2.0f);
            break;
        }
        case IconType::Alert: {
            dc->DrawLine(D2D1::Point2F(cx, cy - hs * 0.8f), D2D1::Point2F(cx + hs, cy + hs * 0.8f), brush, 1.6f);
            dc->DrawLine(D2D1::Point2F(cx + hs, cy + hs * 0.8f), D2D1::Point2F(cx - hs, cy + hs * 0.8f), brush, 1.6f);
            dc->DrawLine(D2D1::Point2F(cx - hs, cy + hs * 0.8f), D2D1::Point2F(cx, cy - hs * 0.8f), brush, 1.6f);
            break;
        }
        case IconType::Record: {
            dc->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), hs * 0.85f, hs * 0.85f), brush, 1.6f);
            dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), hs * 0.42f, hs * 0.42f), brush);
            break;
        }
        case IconType::Back: {
            dc->DrawLine(D2D1::Point2F(cx + hs * 0.5f, cy - hs * 0.7f),
                         D2D1::Point2F(cx - hs * 0.35f, cy), brush, 1.8f);
            dc->DrawLine(D2D1::Point2F(cx - hs * 0.35f, cy),
                         D2D1::Point2F(cx + hs * 0.5f, cy + hs * 0.7f), brush, 1.8f);
            break;
        }
        default:
            break;
    }
}


// --- Widget Base ---------------------------------------------------------------------------------

D2D1_SIZE_F Widget::Measure(const LayoutConstraints& c, const LayoutContext&) {
    return D2D1::SizeF(c.BoundedWidth() ? c.max_w : c.min_w, c.min_h);
}

bool Widget::HitTest(D2D1_POINT_2F pt) const {
    if (!visible || !enabled) return false;
    return (pt.x >= bounds.left && pt.x <= bounds.right &&
            pt.y >= bounds.top  && pt.y <= bounds.bottom);
}

bool Widget::OnMouseMove(D2D1_POINT_2F pt) {
    const bool was_hover = hovered;
    hovered = HitTest(pt);
    return was_hover != hovered;
}

bool Widget::OnMouseDown(D2D1_POINT_2F pt) {
    if (HitTest(pt)) {
        focused = true;
        return true;
    }
    focused = false;
    return false;
}

bool Widget::OnMouseUp(D2D1_POINT_2F) {
    return false;
}

bool Widget::OnKeyDown(UINT) {
    return false;
}


// --- ScrollAreaWidget ----------------------------------------------------------------------------

D2D1_RECT_F ScrollAreaWidget::ClipRect(const Theme& theme, float dpi_scale) const {
    const float room = theme.size.focus_room() * dpi_scale;
    const float below = content_height - scroll_y - (bounds.bottom - bounds.top);  // content past the bottom edge
    return D2D1::RectF(bounds.left - room, bounds.top - std::clamp(room - scroll_y, 0.0f, room), bounds.right + room,
                       bounds.bottom + std::clamp(room - below, 0.0f, room));
}

void ScrollAreaWidget::Draw(Canvas& canvas, const Theme& theme, float dpi_scale) {
    ID2D1DeviceContext* const dc = canvas.native();
    if (!visible) return;

    const D2D1_RECT_F clip = ClipRect(theme, dpi_scale);
    dc->PushAxisAlignedClip(&clip, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    const size_t probe_first = g_draw_probe ? g_draw_probe->texts.size() : 0;

    {
        const auto scrolled = canvas.Offset(0.0f, -scroll_y);
        for (auto& child : children) {
            if (child && child->visible) {
                if (child->bounds.bottom - scroll_y >= bounds.top && child->bounds.top - scroll_y <= bounds.bottom) {
                    child->Draw(canvas, theme, dpi_scale);
                }
            }
        }
    }
    dc->PopAxisAlignedClip();
    if (g_draw_probe) g_draw_probe->ClipSince(probe_first, dc, clip);

    // Centred in the strip the page leaves free on its right.
    const paint::Paint p{&canvas, theme, dpi_scale};
    const float half = scrollbar_room_dip * 0.5f * dpi_scale, cx = bounds.right - half;
    p.ScrollThumb(cx, bounds.top, bounds.bottom - bounds.top, content_height, scroll_y);
    bar_.Place(cx, bounds.top, bounds.bottom - bounds.top, content_height, theme.size.control_xs() * dpi_scale, half);
}

bool ScrollAreaWidget::HitTest(D2D1_POINT_2F pt) const {
    return Widget::HitTest(pt);
}

bool ScrollAreaWidget::OnMouseMove(D2D1_POINT_2F pt) {
    if (bar_.Drag(pt, scroll_y)) return true;  // the button is held on the bar: nothing else hovers
    D2D1_POINT_2F adj_pt = pt;
    adj_pt.y += scroll_y;
    for (auto& child : children) {
        if (child) child->OnMouseMove(adj_pt);
    }
    return true;
}

// Mouse and key routing walks a copy: a control's change can rebuild the page under it (every
// staged settings edit does), which would free the card mid-call and invalidate the loop.
bool ScrollAreaWidget::OnMouseDown(D2D1_POINT_2F pt) {
    if (visible && bar_.Press(pt, scroll_y)) return true;
    D2D1_POINT_2F adj_pt = pt;
    adj_pt.y += scroll_y;
    const auto kids = children;
    // The ones the press missed first, so a control in any of them lets go of the focus.
    bool took = false;
    for (auto& child : kids) {
        if (child && !child->HitTest(adj_pt)) took |= child->OnMouseDown(adj_pt);
    }
    for (auto& child : kids) {
        if (child && child->HitTest(adj_pt) && child->OnMouseDown(adj_pt)) return true;
    }
    return took;
}

bool ScrollAreaWidget::OnMouseUp(D2D1_POINT_2F pt) {
    if (bar_.Release()) {  // the bar's press: no control saw it, none gets its release
        OnMouseMove(pt);   // hover picks up where the pointer is now
        return false;
    }
    D2D1_POINT_2F adj_pt = pt;
    adj_pt.y += scroll_y;
    const auto kids = children;
    for (auto& child : kids) {
        if (child) child->OnMouseUp(adj_pt);
    }
    return false;
}

bool ScrollAreaWidget::OnKeyDown(UINT vk) {
    const auto kids = children;
    for (auto& child : kids) {
        if (child && child->OnKeyDown(vk)) return true;
    }
    return false;
}

void ScrollAreaWidget::OnMouseWheel(float delta) {
    const float view_h = bounds.bottom - bounds.top;
    const float max_scroll = (std::max)(0.0f, content_height - view_h);
    scroll_y = std::clamp(scroll_y - delta * 40.0f, 0.0f, max_scroll);
}


std::wstring FormatMemory(double bytes) {
    const double mb = bytes / (1024.0 * 1024.0);
    if (mb >= 1024.0) return ombra::TrF(L"{0} GB", {ombra::FormatDecimal(mb / 1024.0, mb >= 10240.0 ? 1 : 2)});
    return ombra::TrF(L"{0} MB", {ombra::FormatDecimal(mb, 0)});
}

// "Today 23:29", "Yesterday 21:17", "Oct 12 21:17", "Oct 12 2025" for another year; a translation
// orders the parts ("12 Oct 21:17").
std::wstring FormatWhen(const FILETIME& written, bool bare_today) {
    FILETIME local_ft;
    SYSTEMTIME t, now;
    FileTimeToLocalFileTime(&written, &local_ft);
    FileTimeToSystemTime(&local_ft, &t);
    GetLocalTime(&now);
    auto day_number = [](const SYSTEMTIME& st) {
        FILETIME ft;
        SYSTEMTIME d = st;
        d.wHour = d.wMinute = d.wSecond = d.wMilliseconds = 0;
        SystemTimeToFileTime(&d, &ft);
        return ((uint64_t{ft.dwHighDateTime} << 32) | ft.dwLowDateTime) / (10'000'000ull * 86400);
    };
    static const wchar_t* kMonths[] = {N_(L"Jan"), N_(L"Feb"), N_(L"Mar"), N_(L"Apr"), N_(L"May"), N_(L"Jun"),
                                       N_(L"Jul"), N_(L"Aug"), N_(L"Sep"), N_(L"Oct"), N_(L"Nov"), N_(L"Dec")};
    const uint64_t days_ago = day_number(now) - day_number(t);
    wchar_t hm[16];
    swprintf_s(hm, L"%02u:%02u", t.wHour, t.wMinute);
    if (days_ago == 0) return bare_today ? std::wstring(hm) : ombra::TrF(L"Today {0}", {hm});
    if (days_ago == 1) return ombra::TrF(L"Yesterday {0}", {hm});
    const std::wstring month = ombra::Tr(kMonths[(t.wMonth + 11) % 12]), day = std::to_wstring(t.wDay);
    const std::wstring tail = t.wYear == now.wYear ? std::wstring(hm) : std::to_wstring(t.wYear);
    // {0} short month, {1} day of the month, {2} time ("21:17") or year.
    return ombra::Fmt(ombra::TrC(L"date: month, day, time or year", L"{0} {1} {2}"), {month, day, tail});
}

std::wstring FormatElapsed(double seconds) {
    const long long t = seconds > 0 ? static_cast<long long>(seconds) : 0;
    wchar_t buf[32];
    if (t >= 3600) swprintf(buf, std::size(buf), L"%lld:%02lld:%02lld", t / 3600, t / 60 % 60, t % 60);
    else swprintf(buf, std::size(buf), L"%lld:%02lld", t / 60, t % 60);
    return buf;
}

std::wstring FormatWhen(int64_t unix_seconds, bool bare_today) {
    const ULONGLONG ticks = static_cast<ULONGLONG>(unix_seconds) * 10000000ull + 116444736000000000ull;
    FILETIME ft{static_cast<DWORD>(ticks), static_cast<DWORD>(ticks >> 32)};
    return FormatWhen(ft, bare_today);
}

}  // namespace ombra_ui
