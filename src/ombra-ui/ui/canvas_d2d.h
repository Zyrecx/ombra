#pragma once

// What stands behind the canvas's own types on Direct2D. For the backend, and for drawing and
// measuring that isn't on the canvas yet.

#include <dwrite.h>
#include <wrl/client.h>

namespace ombra_ui {

class TextFont {
public:
    Microsoft::WRL::ComPtr<IDWriteTextFormat> format;
};

inline IDWriteTextFormat* FormatOf(const TextFont* font) { return font ? font->format.Get() : nullptr; }

}  // namespace ombra_ui
