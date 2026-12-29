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

void DrawIcon(ID2D1DeviceContext* dc, const Theme& theme, IconType icon, float cx, float cy, float size,
             ID2D1Brush* brush, const D2D1_COLOR_F* dot_color) {
    if (!dc || !brush || icon == IconType::None) return;
    if (DrawSvgIcon(dc, theme, icon, cx, cy, size, brush, dot_color)) return;

    // The two without an SVG.
    const float hs = size * 0.5f;
    if (icon == IconType::Toggle) {
        dc->FillRectangle(D2D1::RectF(cx - hs * 0.7f, cy - hs, cx - hs * 0.2f, cy + hs), brush);
        dc->FillRectangle(D2D1::RectF(cx + hs * 0.2f, cy - hs, cx + hs * 0.7f, cy + hs), brush);
    } else if (icon == IconType::Plus) {
        dc->DrawLine(D2D1::Point2F(cx - hs * 0.8f, cy), D2D1::Point2F(cx + hs * 0.8f, cy), brush, 1.6f);
        dc->DrawLine(D2D1::Point2F(cx, cy - hs * 0.8f), D2D1::Point2F(cx, cy + hs * 0.8f), brush, 1.6f);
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
