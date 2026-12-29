#include "ombra-ui/ui/picture_box.h"

#include "ombra-ui/ui/color.h"
#include "ombra-ui/ui/paint.h"

#include <algorithm>

namespace ombra_ui {

using namespace paint;
using Microsoft::WRL::ComPtr;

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
    ID2D1DeviceContext* const dc = canvas.native();
    const Paint p{&canvas, t, s, opacity};
    const float side = box.right - box.left, rad = t.size.radius_control() * s;
    if (!bitmap_ && picture && !picture->bgra.empty()) {
        const auto props = D2D1::BitmapProperties1(
            D2D1_BITMAP_OPTIONS_NONE, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
        dc->CreateBitmap(D2D1::SizeU(picture->w, picture->h), picture->bgra.data(), picture->w * 4, &props, &bitmap_);
    }
    ComPtr<ID2D1BitmapBrush1> brush;
    if (bitmap_)
        dc->CreateBitmapBrush(bitmap_.Get(),
                              D2D1::BitmapBrushProperties1(D2D1_EXTEND_MODE_CLAMP, D2D1_EXTEND_MODE_CLAMP,
                                                           D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC),
                              D2D1::BrushProperties(opacity), &brush);
    if (!brush) {
        p.Fill(box, rad, D2D1::ColorF(tint.r, tint.g, tint.b, 0.16f));
        p.Stroke(box, rad, D2D1::ColorF(tint.r, tint.g, tint.b, 0.30f));
        DrawIcon(dc, t, glyph, (box.left + box.right) * 0.5f, (box.top + box.bottom) * 0.5f, side * 0.5f, p.B(tint).Get());
        return;
    }
    D2D1_RECT_F at = box;
    float corner = rad;
    if (NeedsTile(picture->luminance, surface)) {
        // 0.18 is about halfway between black and white to the eye.
        p.Fill(box, rad, D2D1::ColorF(picture->luminance < 0.18f ? 0xF1F1F4 : 0x1C1C21));
        const float in = side * 0.14f;
        at = D2D1::RectF(box.left + in, box.top + in, box.right - in, box.bottom - in);
        corner = rad * 0.6f;
    }
    const D2D1_SIZE_F size = bitmap_->GetSize();
    brush->SetTransform(D2D1::Matrix3x2F::Scale((at.right - at.left) / size.width, (at.bottom - at.top) / size.height) *
                        D2D1::Matrix3x2F::Translation(at.left, at.top));
    dc->FillRoundedRectangle(D2D1::RoundedRect(at, corner, corner), brush.Get());
}

}  // namespace ombra_ui
