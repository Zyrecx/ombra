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
Color AddonTint(const std::string& id);

struct PictureBox {
    PictureBox() = default;
    PictureBox(std::shared_ptr<const FileIcon> p, IconType g, Color c) : picture(std::move(p)), glyph(g), tint(c) {}

    std::shared_ptr<const FileIcon> picture;  // null or without an image: `glyph` in a box of `tint`
    IconType glyph = IconType::Puzzle;
    Color tint{};

    // Fills `box` (pixels). `surface` is the colour behind it: a see-through picture that would be
    // hard to see on it gets a tile of the other shade.
    void Draw(Canvas& canvas, const Theme& t, float s, const Rect& box, const Color& surface,
              float opacity = 1.0f);
};

// Whether a picture (by its FileIcon::luminance) needs that tile on `surface`.
bool NeedsTile(float luminance, const Color& surface);

}  // namespace ombra_ui
