#pragma once

// An add-on's picture in its box: the Add-ons page's rows and its access card, and the clip menu's
// headings.

#include "ombra-ui/ui/canvas.h"
#include "ombra-ui/ui/file_icon.h"
#include "ombra-ui/ui/widget.h"

#include <memory>
#include <string>

namespace ombra_ui {

// Stands in for an add-on's picture when it has none: a colour per add-on, the same every time.
D2D1_COLOR_F AddonTint(const std::string& id);

struct PictureBox {
    PictureBox() = default;
    PictureBox(std::shared_ptr<const FileIcon> p, IconType g, D2D1_COLOR_F c) : picture(std::move(p)), glyph(g), tint(c) {}

    std::shared_ptr<const FileIcon> picture;  // null or without pixels: `glyph` in a box of `tint`
    IconType glyph = IconType::Puzzle;
    D2D1_COLOR_F tint{};

    // Fills `box` (pixels). `surface` is the colour behind it: a see-through picture that would be
    // hard to see on it gets a tile of the other shade.
    void Draw(Canvas& canvas, const Theme& t, float s, const D2D1_RECT_F& box, const D2D1_COLOR_F& surface,
              float opacity = 1.0f);

private:
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> bitmap_;  // `picture`, built on the first Draw
};

// Whether a picture (by its FileIcon::luminance) needs that tile on `surface`.
bool NeedsTile(float luminance, const D2D1_COLOR_F& surface);

}  // namespace ombra_ui
