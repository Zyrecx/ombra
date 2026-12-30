#include "ombra-ui/ui/file_icon.h"

#include "ombra-ui/ui/color.h"

#include <utility>

namespace ombra_ui {

float PictureLuminance(const std::vector<uint8_t>& bgra) {
    double sum = 0, cover = 0;
    for (size_t i = 0; i + 3 < bgra.size(); i += 4) {
        const float a = bgra[i + 3] / 255.0f;
        if (a <= 0) continue;
        sum += a * Luminance(Rgb{bgra[i + 2] / 255.0f / a, bgra[i + 1] / 255.0f / a, bgra[i] / 255.0f / a});
        cover += a;
    }
    // 0.999: an edge pixel or two that scaling left not quite opaque.
    return cover <= 0 || cover >= 0.999 * static_cast<double>(bgra.size() / 4) ? -1.0f : static_cast<float>(sum / cover);
}

FileIcon::FileIcon(std::wstring p, unsigned w, unsigned h, std::vector<uint8_t> bgra) : path(std::move(p)), luminance(PictureLuminance(bgra)) {
    image = Image::FromPixels(w, h, std::move(bgra), false, true);
}

}  // namespace ombra_ui
