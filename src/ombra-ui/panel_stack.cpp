#include "panel_stack.h"

#include "toast_card.h"

#include <algorithm>
#include <array>
#include <cmath>

namespace ombra_ui {

namespace {

int Width(const PixelRect& r) { return r.right - r.left; }

bool Touches(const PixelRect& a, const PixelRect& b, int gap) {
    return a.left < b.right + gap && b.left < a.right + gap && a.top < b.bottom + gap && b.top < a.bottom + gap;
}

// The windows of one spot, holding `order` (indices into `panels`). `start`: from the edge to the first, floating
// whatever it is; 0: where it belongs.
std::vector<StackWindow> BuildSpot(const std::vector<StackPanel>& panels, const std::vector<size_t>& order, const PixelRect& area,
                                   float radius, float scale, int start) {
    std::vector<StackWindow> out;
    if (order.empty()) return out;
    const ToastSpot spot   = panels[order.front()].spot;
    const bool      top    = ToastSpotTop(spot);
    const int       margin = static_cast<int>(std::lround(kPanelMarginDip * scale));
    const int       gap    = static_cast<int>(std::lround(kPanelGapDip * scale));
    int             used   = start ? start : margin;  // from the edge to where the next window starts

    for (size_t i = 0; i < order.size();) {
        const StackPanel& first    = panels[order[i]];
        const bool        docks    = first.attached && i == 0;
        const bool        attached = docks && !start;
        size_t            end      = i;
        int               w = 0, h = 0;
        for (; end < order.size(); ++end) {
            const StackPanel& p = panels[order[end]];
            if (p.in_clips != first.in_clips || (docks && !p.attached)) break;
            w = (std::max)(w, p.w);
            h += p.h + (attached || end == i ? 0 : gap);
        }
        StackWindow win;
        win.spot     = spot;
        win.attached = attached;
        win.docks    = docks;
        win.in_clips = first.in_clips;
        if (attached) {
            const ToastPlacement at = PlaceToast(spot, true, area, w, h, radius, scale);
            win.bounds = {at.x, at.y, at.x + at.w, at.y + at.h};
            win.shape  = Rounded(at.card);
            // Past the fillet too, which reaches along the edge below the card.
            const int card_end   = top ? win.bounds.top + win.shape.bottom - area.top : area.bottom - win.bounds.top - win.shape.top;
            const int window_end = top ? win.bounds.bottom - area.top : area.bottom - win.bounds.top;
            used                 = (std::max)(card_end + gap, window_end);
        } else {
            const Pixel x = ToastSpotCenter(spot)  ? area.left + (Width(area) - w) / 2
                           : ToastSpotRight(spot) ? area.right - margin - w
                                                  : area.left + margin;
            const Pixel y = top ? area.top + used : area.bottom - used - h;
            win.bounds   = {x, y, x + w, y + h};
            win.shape    = {0, 0, w, h};
            used += h + gap;
        }
        win.home  = {win.bounds.left, win.bounds.top};
        int along = 0;
        for (; i < end; ++i) {
            const StackPanel& p    = panels[order[i]];
            const int         item = attached ? w : p.w;
            const Pixel        x    = win.shape.left + (ToastSpotCenter(spot) ? (w - item) / 2 : ToastSpotRight(spot) ? w - item : 0);
            const Pixel        y    = top ? win.shape.top + along : win.shape.bottom - along - p.h;
            win.items.push_back({order[i], {x, y, x + item, y + p.h}});
            along += p.h + (attached ? 0 : gap);
        }
        out.push_back(std::move(win));
    }
    return out;
}

struct Spot {
    std::vector<size_t>      order;
    std::vector<StackWindow> windows;
    int                      start = 0;  // as BuildSpot takes it
    bool                     full  = false;
};
using Spots = std::array<Spot, kToastSpots>;

// Fills `spots`, of which only `start` is set. Returns those hidden.
std::vector<size_t> Fill(Spots& spots, const std::vector<StackPanel>& panels, const PixelRect& area, float radius, float scale) {
    std::vector<size_t> hidden;
    const int gap    = static_cast<int>(std::lround(kPanelGapDip * scale));
    const int margin = static_cast<int>(std::lround(kPanelMarginDip * scale));

    for (size_t i = 0; i < panels.size(); ++i) {
        if (panels[i].w <= 0 || panels[i].h <= 0) continue;  // empty: nothing to show, nothing in the way
        Spot& spot = spots[static_cast<size_t>(panels[i].spot)];
        bool  fits = !spot.full;
        if (fits) {
            std::vector<size_t> order = spot.order;
            order.push_back(i);
            std::vector<StackWindow> windows = BuildSpot(panels, order, area, radius, scale, spot.start);
            for (const StackWindow& w : windows) {
                const int edge = w.attached ? 0 : margin;
                fits = fits && w.bounds.left >= area.left + edge && w.bounds.right <= area.right - edge &&
                       w.bounds.top >= area.top + edge && w.bounds.bottom <= area.bottom - edge;
                for (const Spot& other : spots)
                    if (&other != &spot)
                        for (const StackWindow& o : other.windows) fits = fits && !Touches(w.bounds, o.bounds, gap);
            }
            if (fits) {
                spot.order   = std::move(order);
                spot.windows = std::move(windows);
            }
        }
        if (!fits) {
            spot.full = true;
            hidden.push_back(i);
        }
    }
    return hidden;
}

// Where `w` would start on the card it is in `home`: on the same side of it, at the same edge.
PixelPoint HomeOf(const StackWindow& w, const StackWindow& home) {
    const Pixel left = home.bounds.left + home.shape.left, right = home.bounds.left + home.shape.right;
    const int  width = Width(w.bounds);
    return {ToastSpotCenter(w.spot) ? left + (right - left - width) / 2 : ToastSpotRight(w.spot) ? right - width : left,
            home.bounds.top + home.shape.top};
}

}  // namespace

StackResult StackPanels(const std::vector<StackPanel>& panels, const PixelRect& area, float radius, float scale,
                        const std::vector<PixelRect>& keep_clear) {
    const int   gap = static_cast<int>(std::lround(kPanelGapDip * scale));
    Spots       spots;
    StackResult out;
    out.hidden = Fill(spots, panels, area, radius, scale);

    Pixel below = area.top;
    for (const PixelRect& r : keep_clear) below = (std::max)(below, r.bottom + gap);
    const int   start = (std::max)(static_cast<int>(below - area.top), static_cast<int>(std::lround(kPanelMarginDip * scale)));
    const Spots rest  = spots;
    // Again after each: with one spot out of the way, another may show a panel that had no room, in the header's way.
    for (bool any = true; any;) {
        any = false;
        Spots next;
        for (size_t i = 0; i < spots.size(); ++i) {
            next[i].start = spots[i].start;
            if (spots[i].start || !std::any_of(spots[i].windows.begin(), spots[i].windows.end(), [&](const StackWindow& w) {
                    return ToastSpotTop(w.spot) &&
                           std::any_of(keep_clear.begin(), keep_clear.end(), [&](const PixelRect& r) { return Touches(w.bounds, r, gap); });
                }))
                continue;
            next[i].start = start;
            any           = true;
        }
        if (!any) break;
        out.hidden = Fill(next, panels, area, radius, scale);
        spots      = std::move(next);
    }
    for (size_t i = 0; i < spots.size(); ++i)
        for (size_t k = 0; spots[i].start && k < spots[i].windows.size() && k < rest[i].windows.size(); ++k)
            spots[i].windows[k].home = HomeOf(spots[i].windows[k], rest[i].windows[k]);
    for (Spot& spot : spots)
        for (StackWindow& w : spot.windows) out.windows.push_back(std::move(w));
    return out;
}

}  // namespace ombra_ui
