// Whole physical pixels: where windows and what stands on the desktop are. ui/canvas.h's Rect is for drawing.
#pragma once

#include "ombra-ui/ui/canvas.h"

#include <algorithm>
#include <cmath>
#include <cstdint>

#ifdef _WIN32
#include <windows.h>
#endif

namespace ombra_ui {

#ifdef _WIN32  // the system's own, so what calls it needs no conversion
using PixelRect  = RECT;
using PixelPoint = POINT;
using PixelSize  = SIZE;
#else
struct PixelRect  { int32_t left, top, right, bottom; };
struct PixelPoint { int32_t x, y; };
struct PixelSize  { int32_t cx, cy; };
#endif
using Pixel = decltype(PixelRect::left);

inline Pixel ToPixel(float v) { return static_cast<Pixel>(std::lround(v)); }

inline bool SameRect(const PixelRect& a, const PixelRect& b) {
    return a.left == b.left && a.top == b.top && a.right == b.right && a.bottom == b.bottom;
}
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
