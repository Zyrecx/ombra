#pragma once

// What stands behind the canvas's own types on Direct2D. For the backend, and for drawing and
// measuring that isn't on the canvas yet.

#include "ombra-ui/ui/canvas.h"

#include <d2d1_1.h>
#include <dwrite.h>
#include <wrl/client.h>

namespace ombra_ui {

class TextFont {
public:
    Microsoft::WRL::ComPtr<IDWriteTextFormat> format;
};

struct TextLayout::Native {
    Microsoft::WRL::ComPtr<IDWriteTextLayout> layout;
};

inline IDWriteTextFormat* FormatOf(const TextFont* font) { return font ? font->format.Get() : nullptr; }

// The outline as Direct2D's own. Null on failure.
Microsoft::WRL::ComPtr<ID2D1PathGeometry> GeometryOf(ID2D1Factory* factory, const Path& path);

}  // namespace ombra_ui
