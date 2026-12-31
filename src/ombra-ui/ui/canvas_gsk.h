// What stands behind the canvas's own types on GTK: for the backend, its tests and the window's host.
#pragma once
#include "ombra-ui/ui/canvas.h"

#include <gtk/gtk.h>

namespace ombra_ui {

struct Canvas::Native {
    GtkSnapshot* s;
};

// For a frame being put together in `s`, one unit of it a physical pixel.
Canvas CanvasOn(GtkSnapshot* s);

// A texture to draw, which the image takes over.
std::shared_ptr<Image> ImageOf(GdkTexture* texture);

// The font files that `text` is drawn with, in order, one for each stretch.
std::vector<std::string> FontFilesForTest(const TextFont& font, const std::wstring& text);
// How many layouts the font keeps for the next redraw.
size_t KeptTextsForTest(const TextFont& font);

}  // namespace ombra_ui
