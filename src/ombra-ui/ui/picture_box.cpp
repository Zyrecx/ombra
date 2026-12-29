#include "ombra-ui/ui/picture_box.h"

#include "ombra-ui/ui/color.h"
#include "ombra-ui/ui/paint.h"

#include <algorithm>

namespace ombra_ui {

using namespace paint;

D2D1_COLOR_F AddonTint(const std::string& id) {
    static constexpr uint32_t kTints[] = {0x8F7FF5, 0xD4A94E, 0x5FB3E0, 0xE8685F, 0x3FBFB2, 0x7CC97A, 0xC98BD9, 0xE39B4A};
    uint32_t h = 2166136261u;
    for (const unsigned char ch : id) h = (h ^ ch) * 16777619u;
    return D2D1::ColorF(kTints[h % (sizeof(kTints) / sizeof(kTints[0]))]);
}

bool NeedsTile(float luminance, const D2D1_COLOR_F& surface) {
    if (luminance < 0) return false;
    const float behind = Luminance(Rgb{surface.r, surface.g, surface.b});
    return ((std::max)(luminance, behind) + 0.05f) / ((std::min)(luminance, behind) + 0.05f) < 2.0f;
}

void PictureBox::Draw(Canvas& canvas, const Theme& t, float s, const D2D1_RECT_F& box, const D2D1_COLOR_F& surface,
                      float opacity) {
    const Paint p{&canvas, t, s, opacity};
    const float side = box.right - box.left, rad = t.size.radius_control() * s;
    if (!image_ && picture) image_ = Image::FromPixels(picture->w, picture->h, picture->bgra, false, true);
    if (image_) {
        D2D1_RECT_F at = box;
        float corner = rad;
        if (NeedsTile(picture->luminance, surface)) {
            // 0.18 is about halfway between black and white to the eye.
            p.Fill(box, rad, D2D1::ColorF(picture->luminance < 0.18f ? 0xF1F1F4 : 0x1C1C21));
            const float in = side * 0.14f;
            at = D2D1::RectF(box.left + in, box.top + in, box.right - in, box.bottom - in);
            corner = rad * 0.6f;
        }
        if (canvas.Draw(*image_, at, corner, opacity, Scaling::Smooth)) return;
    }
    p.Fill(box, rad, D2D1::ColorF(tint.r, tint.g, tint.b, 0.16f));
    p.Stroke(box, rad, D2D1::ColorF(tint.r, tint.g, tint.b, 0.30f));
    DrawIcon(canvas, t, glyph, (box.left + box.right) * 0.5f, (box.top + box.bottom) * 0.5f, side * 0.5f, p.A(tint));
}

}  // namespace ombra_ui
