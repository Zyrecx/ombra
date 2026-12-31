// Working with whole physical pixels (ombra/pixels.h). ui/canvas.h's Rect is for drawing.
#pragma once

#include "ombra-ui/ui/canvas.h"
#include "ombra/pixels.h"

#include <algorithm>
#include <cmath>

namespace ombra_ui {

using ombra::PixelPoint;
using ombra::PixelRect;
using ombra::PixelSize;
using ombra::SameRect;
using Pixel = decltype(PixelRect::left);

inline Pixel ToPixel(float v) { return static_cast<Pixel>(std::lround(v)); }

inline bool Empty(const PixelRect& r) { return r.right <= r.left || r.bottom <= r.top; }
inline bool Overlap(const PixelRect& a, const PixelRect& b) {
    return (std::max)(a.left, b.left) < (std::min)(a.right, b.right) && (std::max)(a.top, b.top) < (std::min)(a.bottom, b.bottom);
}
inline PixelRect Moved(const PixelRect& r, Pixel x, Pixel y) { return {r.left + x, r.top + y, r.right + x, r.bottom + y}; }

inline PixelRect Rounded(const Rect& r) { return {ToPixel(r.left), ToPixel(r.top), ToPixel(r.right), ToPixel(r.bottom)}; }
inline Rect      ToRect(const PixelRect& r) {
    return {static_cast<float>(r.left), static_cast<float>(r.top), static_cast<float>(r.right), static_cast<float>(r.bottom)};
}

}  // namespace ombra_ui
