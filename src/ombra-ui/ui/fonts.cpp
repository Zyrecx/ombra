#include "ombra-ui/ui/fonts.h"

namespace ombra_ui {

UiFont UiFontFromKey(const std::string& key) {
    if (key == "system") return UiFont::System;
    if (key == "geist") return UiFont::Geist;
    return UiFont::Inter;
}

}  // namespace ombra_ui
