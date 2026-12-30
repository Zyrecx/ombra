#pragma once

// What stands behind the canvas's own types on Direct2D: for the backend, its tests, and what owns a
// graphics device: the window hosts and the clip player.

#include "ombra-ui/ui/canvas.h"

#include <d2d1_1.h>
#include <dwrite.h>
#include <dxgi.h>
#include <wrl/client.h>

namespace ombra_ui {

struct Canvas::Native {
    ID2D1DeviceContext*                            dc;
    Microsoft::WRL::ComPtr<IDWriteRenderingParams> text;  // as last set on `dc`

    void SetText(IDWriteRenderingParams* params);  // how the font wants to be drawn; null: DirectWrite's own
};

// For a frame begun on `dc`, whatever the context was left with by another window's frame.
Canvas CanvasOn(ID2D1DeviceContext* dc);

// A video player's picture, opaque: `surface` itself (BGRA), so what the player puts there next is what the
// next draw shows. Only for the device it was made on. Null for a null surface.
std::shared_ptr<Image> ImageOf(IDXGISurface* surface);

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
