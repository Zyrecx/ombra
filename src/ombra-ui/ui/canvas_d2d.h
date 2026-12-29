#pragma once

// What stands behind the canvas's own types on Direct2D: for the backend and its tests.

#include "ombra-ui/ui/canvas.h"

#include <d2d1_1.h>
#include <dwrite.h>
#include <wrl/client.h>

namespace ombra_ui {

class TextFont {
public:
    Microsoft::WRL::ComPtr<IDWriteFactory>         factory;
    Microsoft::WRL::ComPtr<IDWriteTextFormat>      format;
    Microsoft::WRL::ComPtr<IDWriteRenderingParams> rendering;  // null: DirectWrite's own
};

struct TextLayout::Native {
    Microsoft::WRL::ComPtr<IDWriteTextLayout>      layout;
    Microsoft::WRL::ComPtr<IDWriteRenderingParams> rendering;
};

// The collection holding an embedded font (Inter, Geist), built once per factory from this
// module's resources; null for System, or when the resources are missing.
IDWriteFontCollection* EmbeddedFontCollection(IDWriteFactory* factory, UiFont font);

// The outline as Direct2D's own. Null on failure.
Microsoft::WRL::ComPtr<ID2D1PathGeometry> GeometryOf(ID2D1Factory* factory, const Path& path);

}  // namespace ombra_ui
