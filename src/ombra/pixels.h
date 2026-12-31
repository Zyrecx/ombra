// Whole physical pixels: where windows and displays are on the desktop.
#pragma once

#ifdef _WIN32
#include <windows.h>
#else
#include <cstdint>
#endif

namespace ombra {

#ifdef _WIN32  // the system's own, so what calls it needs no conversion
using PixelRect  = RECT;
using PixelPoint = POINT;
using PixelSize  = SIZE;
#else
struct PixelRect  { int32_t left, top, right, bottom; };
struct PixelPoint { int32_t x, y; };
struct PixelSize  { int32_t cx, cy; };
#endif

inline bool SameRect(const PixelRect& a, const PixelRect& b) {
    return a.left == b.left && a.top == b.top && a.right == b.right && a.bottom == b.bottom;
}

}  // namespace ombra
