// Canvas (ui/canvas.h) on Direct2D, and the drawing that needs its own transform or target.

#include "ombra-ui/ui/canvas.h"
#include "ombra-ui/ui/canvas_d2d.h"
#include "ombra-ui/ui/controls.h"
#include "ombra-ui/ui/draw_probe.h"
#include "ombra-ui/ui/icons_svg.h"
#include "ombra/log.h"

#include <d2d1effects.h>
#include <shlwapi.h>  // SHCreateMemStream -- wraps an embedded icon SVG's XML bytes as an IStream
#include <cmath>
#include <cwchar>
#include <utility>

namespace ombra_ui {

using Microsoft::WRL::ComPtr;

Canvas::Canvas(ID2D1DeviceContext* dc, IDWriteRenderingParams* text) : dc_(dc) {
    Move({0, 0});
    SetText(text);
}

Canvas::Scope::Scope(Canvas& canvas, Point to) : canvas_(canvas), kind_(Kind::Offset), at_(canvas.at_) {
    canvas.Move(to);
}

Canvas::Scope::Scope(Canvas& canvas, const Rect& r, Edge edge)
    : canvas_(canvas), kind_(Kind::Clip), clip_(r), probe_first_(g_draw_probe ? g_draw_probe->texts.size() : 0) {
    canvas.dc_->PushAxisAlignedClip(r, edge == Edge::Hard ? D2D1_ANTIALIAS_MODE_ALIASED : D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
}

Canvas::Scope::Scope(Canvas& canvas, const Rect& r, float radius)
    : canvas_(canvas), kind_(Kind::Layer), clip_(r), probe_first_(g_draw_probe ? g_draw_probe->texts.size() : 0) {
    ComPtr<ID2D1Factory> factory;
    canvas.dc_->GetFactory(&factory);
    ComPtr<ID2D1RoundedRectangleGeometry> shape;
    factory->CreateRoundedRectangleGeometry(D2D1::RoundedRect(r, radius, radius), &shape);
    canvas.dc_->PushLayer(D2D1::LayerParameters1(r, shape.Get()), nullptr);
}

Canvas::Scope::Scope(Canvas& canvas, const Path& path, const Rect& bounds)
    : canvas_(canvas), kind_(Kind::Layer), clip_(bounds), probe_first_(g_draw_probe ? g_draw_probe->texts.size() : 0) {
    ComPtr<ID2D1Factory> factory;
    canvas.dc_->GetFactory(&factory);
    canvas.dc_->PushLayer(D2D1::LayerParameters1(bounds, GeometryOf(factory.Get(), path).Get()), nullptr);
}

Canvas::Scope::Scope(Canvas& canvas, float opacity) : canvas_(canvas), kind_(Kind::Fade) {
    canvas.dc_->PushLayer(D2D1::LayerParameters1(D2D1::InfiniteRect(), nullptr, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE,
                                                 D2D1::IdentityMatrix(), opacity), nullptr);
}

Canvas::Scope::Scope(Canvas& canvas, IDWriteRenderingParams* text)
    : canvas_(canvas), kind_(Kind::Text), text_(canvas.text_) {
    canvas.SetText(text);
}

Canvas::Scope::~Scope() {
    switch (kind_) {
        case Kind::Offset: canvas_.Move(at_); break;
        case Kind::Clip:
        case Kind::Layer:
            if (kind_ == Kind::Clip) canvas_.dc_->PopAxisAlignedClip();
            else canvas_.dc_->PopLayer();
            if (g_draw_probe) g_draw_probe->ClipSince(probe_first_, canvas_.at_, clip_);
            break;
        case Kind::Fade:   canvas_.dc_->PopLayer(); break;
        case Kind::Text:   canvas_.SetText(text_.Get()); break;
    }
}

Canvas::Scope Canvas::Offset(float dx, float dy) { return Scope(*this, D2D1::Point2F(at_.x + dx, at_.y + dy)); }

Canvas::Scope Canvas::Clip(const Rect& r, Edge edge) { return Scope(*this, r, edge); }

Canvas::Scope Canvas::ClipRound(const Rect& r, float radius) { return Scope(*this, r, radius); }

Canvas::Scope Canvas::ClipPath(const Path& path, const Rect& bounds) { return Scope(*this, path, bounds); }

Canvas::Scope Canvas::Fade(float opacity) { return Scope(*this, opacity); }

Canvas::Scope Canvas::TextSettings(IDWriteRenderingParams* text) { return Scope(*this, text); }

void Canvas::Move(Point at) {
    at_ = at;
    dc_->SetTransform(D2D1::Matrix3x2F::Translation(at.x, at.y));
}

void Canvas::SetText(IDWriteRenderingParams* text) {
    text_ = text;
    dc_->SetTextRenderingParams(text);
}

static ComPtr<ID2D1SolidColorBrush> Brush(ID2D1DeviceContext* dc, const Color& c) {
    ComPtr<ID2D1SolidColorBrush> b;
    dc->CreateSolidColorBrush(c, &b);
    return b;
}

void Canvas::Fill(const Rect& r, float radius, const Color& c) {
    dc_->FillRoundedRectangle(D2D1::RoundedRect(r, radius, radius), Brush(dc_, c).Get());
}

void Canvas::FillEllipse(Point centre, float r, const Color& c) {
    dc_->FillEllipse(D2D1::Ellipse(centre, r, r), Brush(dc_, c).Get());
}

void Canvas::Stroke(const Rect& r, float radius, const Color& c, float w, bool dashed) {
    ComPtr<ID2D1StrokeStyle> dash;
    if (dashed) {
        ComPtr<ID2D1Factory> factory;
        dc_->GetFactory(&factory);
        const float dashes[] = {4.0f, 3.0f};
        factory->CreateStrokeStyle(D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_FLAT, D2D1_CAP_STYLE_FLAT, D2D1_CAP_STYLE_FLAT,
                                                               D2D1_LINE_JOIN_ROUND, 10.0f, D2D1_DASH_STYLE_CUSTOM),
                                   dashes, 2, &dash);
    }
    dc_->DrawRoundedRectangle(D2D1::RoundedRect(r, radius, radius), Brush(dc_, c).Get(), w, dash.Get());
}

ComPtr<ID2D1PathGeometry> GeometryOf(ID2D1Factory* factory, const Path& path) {
    ComPtr<ID2D1PathGeometry> geometry;
    ComPtr<ID2D1GeometrySink> sink;
    if (!factory || FAILED(factory->CreatePathGeometry(&geometry)) || FAILED(geometry->Open(&sink))) return nullptr;
    bool open = false;
    for (const Path::Step& s : path.steps) {
        switch (s.op) {
            case Path::Op::Move:
                if (open) sink->EndFigure(D2D1_FIGURE_END_OPEN);
                sink->BeginFigure(s.to, D2D1_FIGURE_BEGIN_FILLED);
                open = true;
                break;
            case Path::Op::Line: sink->AddLine(s.to); break;
            case Path::Op::Arc:
                sink->AddArc(D2D1::ArcSegment(s.to, D2D1::SizeF(s.r, s.r), 0.0f,
                                              s.clockwise ? D2D1_SWEEP_DIRECTION_CLOCKWISE : D2D1_SWEEP_DIRECTION_COUNTER_CLOCKWISE,
                                              D2D1_ARC_SIZE_SMALL));
                break;
            case Path::Op::Close:
                sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                open = false;
                break;
        }
    }
    if (open) sink->EndFigure(D2D1_FIGURE_END_OPEN);
    return SUCCEEDED(sink->Close()) ? geometry : nullptr;
}

void Canvas::FillPath(const Path& path, const Color& c, const Rect* within) {
    ComPtr<ID2D1Factory> factory;
    dc_->GetFactory(&factory);
    ComPtr<ID2D1PathGeometry> geometry = GeometryOf(factory.Get(), path);
    if (geometry && within) {
        ComPtr<ID2D1RectangleGeometry> across;
        ComPtr<ID2D1PathGeometry>      part;
        ComPtr<ID2D1GeometrySink>      sink;
        if (FAILED(factory->CreateRectangleGeometry(*within, &across)) || FAILED(factory->CreatePathGeometry(&part)) ||
            FAILED(part->Open(&sink)) ||
            FAILED(geometry->CombineWithGeometry(across.Get(), D2D1_COMBINE_MODE_INTERSECT, nullptr, sink.Get())) || FAILED(sink->Close()))
            return;
        geometry = part;
    }
    if (geometry) dc_->FillGeometry(geometry.Get(), Brush(dc_, c).Get());
}

void Canvas::FillExcept(const Rect& r, std::span<const Hole> holes, const Color& c) {
    ComPtr<ID2D1Factory>           factory;
    ComPtr<ID2D1RectangleGeometry> whole;
    dc_->GetFactory(&factory);
    if (holes.empty()) return Fill(r, 0, c);
    // A step that fails draws nothing: a fill over what a hole should show is worse than none.
    if (FAILED(factory->CreateRectangleGeometry(r, &whole))) return;
    ComPtr<ID2D1Geometry> left = whole;
    for (const Hole& h : holes) {
        ComPtr<ID2D1Geometry> hole;
        if (!h.outline.steps.empty()) {
            hole = GeometryOf(factory.Get(), h.outline);
        } else {
            ComPtr<ID2D1RoundedRectangleGeometry> box;
            factory->CreateRoundedRectangleGeometry(D2D1::RoundedRect(h.box, h.radius, h.radius), &box);
            hole = box;
        }
        ComPtr<ID2D1PathGeometry> rest;
        ComPtr<ID2D1GeometrySink> sink;
        if (!hole || FAILED(factory->CreatePathGeometry(&rest)) || FAILED(rest->Open(&sink)) ||
            FAILED(left->CombineWithGeometry(hole.Get(), D2D1_COMBINE_MODE_EXCLUDE, nullptr, sink.Get())) || FAILED(sink->Close()))
            return;
        left = rest;
    }
    dc_->FillGeometry(left.Get(), Brush(dc_, c).Get());
}

void Canvas::StrokePath(const Path& path, const Color& c, float w) {
    ComPtr<ID2D1Factory> factory;
    dc_->GetFactory(&factory);
    ComPtr<ID2D1StrokeStyle> round;
    factory->CreateStrokeStyle(D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND,
                                                           D2D1_LINE_JOIN_ROUND), nullptr, 0, &round);
    if (const auto geometry = GeometryOf(factory.Get(), path)) dc_->DrawGeometry(geometry.Get(), Brush(dc_, c).Get(), w, round.Get());
}

void Canvas::FillGradient(const Rect& r, float radius, Point from, Point to, std::span<const GradientStop> stops) {
    std::vector<D2D1_GRADIENT_STOP> all;
    for (const GradientStop& s : stops) all.push_back({s.at, s.color});
    ComPtr<ID2D1GradientStopCollection> ramp;
    ComPtr<ID2D1LinearGradientBrush>    brush;
    if (FAILED(dc_->CreateGradientStopCollection(all.data(), static_cast<UINT32>(all.size()), &ramp)) ||
        FAILED(dc_->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties(from, to), ramp.Get(), &brush)))
        return;
    dc_->FillRoundedRectangle(D2D1::RoundedRect(r, radius, radius), brush.Get());
}

void Canvas::StrokeEllipse(Point centre, float r, const Color& c, float w) {
    dc_->DrawEllipse(D2D1::Ellipse(centre, r, r), Brush(dc_, c).Get(), w);
}

void Canvas::Line(Point a, Point b, const Color& c, float w) { dc_->DrawLine(a, b, Brush(dc_, c).Get(), w); }

std::shared_ptr<Image> Image::FromPixels(uint32_t w, uint32_t h, std::vector<uint8_t> bgra, bool opaque, bool keep) {
    if (!w || !h || bgra.size() < size_t{w} * h * 4) return nullptr;
    std::shared_ptr<Image> image(new Image);
    image->w_ = w;
    image->h_ = h;
    image->opaque_ = opaque;
    image->keep_ = keep;
    image->bgra_ = std::move(bgra);
    return image;
}

std::shared_ptr<Image> Image::FromSurface(IDXGISurface* surface) {
    DXGI_SURFACE_DESC desc{};
    if (!surface || FAILED(surface->GetDesc(&desc))) return nullptr;
    std::shared_ptr<Image> image(new Image);
    image->w_ = desc.Width;
    image->h_ = desc.Height;
    image->opaque_ = true;
    image->surface_ = surface;
    return image;
}

ID2D1Bitmap1* Image::On(ID2D1DeviceContext* dc) {
    ComPtr<ID2D1Device> device;
    dc->GetDevice(&device);
    if (bitmap_ && device_ == device) return bitmap_.Get();
    bitmap_.Reset();
    if (bgra_.empty() && !surface_) return nullptr;
    const auto props = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_NONE,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, opaque_ ? D2D1_ALPHA_MODE_IGNORE : D2D1_ALPHA_MODE_PREMULTIPLIED));
    const HRESULT hr = surface_ ? dc->CreateBitmapFromDxgiSurface(surface_.Get(), &props, &bitmap_)
                                : dc->CreateBitmap(D2D1::SizeU(w_, h_), bgra_.data(), w_ * 4, &props, &bitmap_);
    if (FAILED(hr)) {
        // Once: it is tried again at every draw.
        if (!std::exchange(failed_, true)) ombra::Log::Warn("image: a %ux%u bitmap failed (0x%08lX)", w_, h_, static_cast<unsigned long>(hr));
        return nullptr;
    }
    failed_ = false;
    device_ = device;
    if (!keep_) std::vector<uint8_t>().swap(bgra_);
    return bitmap_.Get();
}

bool Canvas::Draw(Image& image, const Rect& r, float radius, float opacity, Scaling scaling, const Rect* from) {
    ID2D1Bitmap1* const bitmap = image.On(dc_);
    if (!bitmap) return false;
    const auto mode = scaling == Scaling::Smooth ? D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC : D2D1_INTERPOLATION_MODE_LINEAR;
    if (radius <= 0) {
        dc_->DrawBitmap(bitmap, r, opacity, mode, from);
        return true;
    }
    const Rect part = from ? *from : D2D1::RectF(0, 0, image.size().width, image.size().height);
    const float sx = (r.right - r.left) / (part.right - part.left), sy = (r.bottom - r.top) / (part.bottom - part.top);
    ComPtr<ID2D1BitmapBrush1> brush;
    dc_->CreateBitmapBrush(bitmap, D2D1::BitmapBrushProperties1(D2D1_EXTEND_MODE_CLAMP, D2D1_EXTEND_MODE_CLAMP, mode),
                           D2D1::BrushProperties(opacity), &brush);
    if (!brush) return false;
    brush->SetTransform(D2D1::Matrix3x2F::Scale(sx, sy) *
                        D2D1::Matrix3x2F::Translation(r.left - part.left * sx, r.top - part.top * sy));
    dc_->FillRoundedRectangle(D2D1::RoundedRect(r, radius, radius), brush.Get());
    return true;
}

void Canvas::Text(const std::wstring& s, const TextFont* font, const Rect& r, const Color& c) {
    IDWriteTextFormat* const format = FormatOf(font);
    if (!format) return;
    const UINT32 n = static_cast<UINT32>(s.size());
    if (g_draw_probe) g_draw_probe->Record(at_, s, format, r);
    dc_->DrawTextW(s.c_str(), n, format, r, Brush(dc_, c).Get());
}

TextLayout::TextLayout(std::unique_ptr<Native> n) : n_(std::move(n)) {}
TextLayout::~TextLayout() = default;

void TextLayout::SetWidth(float w) { n_->layout->SetMaxWidth(w); }

void TextLayout::SetHeight(float h) { n_->layout->SetMaxHeight(h); }

TextMetrics TextLayout::Measure() const {
    DWRITE_TEXT_METRICS m{};
    n_->layout->GetMetrics(&m);
    return {m.width, m.widthIncludingTrailingWhitespace, m.height};
}

void Canvas::Text(const TextLayout& text, Point at, const Color& c, bool cut) {
    dc_->DrawTextLayout(at, text.n_->layout.Get(), Brush(dc_, c).Get(),
                        cut ? D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT | D2D1_DRAW_TEXT_OPTIONS_CLIP : D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
}

static int g_shadow_renders = 0;

int ShadowCache::RendersForTest() { return g_shadow_renders; }

void ShadowCache::Render(ID2D1DeviceContext* dc) {
    bitmap_.Reset();
    dc->GetDevice(&device_);
    margin_ = std::ceil(deviation_ * 3);

    ComPtr<ID2D1Image> target;
    dc->GetTarget(&target);
    D2D1_MATRIX_3X2_F xf;
    dc->GetTransform(&xf);
    dc->SetTransform(D2D1::Matrix3x2F::Identity());
    ComPtr<ID2D1CommandList> shape;
    ComPtr<ID2D1Effect> blur;
    const auto size = D2D1::SizeU(static_cast<UINT32>(std::ceil(box_.width + 2 * margin_)),
                                  static_cast<UINT32>(std::ceil(box_.height + 2 * margin_)));
    FLOAT dpi_x = 96, dpi_y = 96;
    dc->GetDpi(&dpi_x, &dpi_y);
    const auto props = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET,
                                               D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
                                               dpi_x, dpi_y);
    if (SUCCEEDED(dc->CreateCommandList(&shape)) && SUCCEEDED(dc->CreateEffect(CLSID_D2D1Shadow, &blur)) &&
        SUCCEEDED(dc->CreateBitmap(size, nullptr, 0, props, &bitmap_))) {
        dc->SetTarget(shape.Get());
        dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(margin_, margin_, margin_ + box_.width, margin_ + box_.height), radius_, radius_),
                                 Brush(dc, D2D1::ColorF(0, 0, 0, 1)).Get());
        shape->Close();
        blur->SetInput(0, shape.Get());
        blur->SetValue(D2D1_SHADOW_PROP_BLUR_STANDARD_DEVIATION, deviation_);
        blur->SetValue(D2D1_SHADOW_PROP_COLOR, D2D1::Vector4F(color_.r, color_.g, color_.b, color_.a));
        dc->SetTarget(bitmap_.Get());
        dc->Clear(D2D1::ColorF(0, 0, 0, 0));
        dc->DrawImage(blur.Get());
        ++g_shadow_renders;
    } else {
        bitmap_.Reset();  // no shadow beats a broken frame
    }
    dc->SetTarget(target.Get());
    dc->SetTransform(xf);
}

void Canvas::Shadow(ShadowCache& cache, const Rect& box, float radius, float deviation, float down, const Color& c) {
    const float w = box.right - box.left, h = box.bottom - box.top;
    ComPtr<ID2D1Device> device;
    dc_->GetDevice(&device);
    const Color& was = cache.color_;
    if (!cache.bitmap_ || cache.device_ != device || cache.box_.width != w || cache.box_.height != h || cache.radius_ != radius ||
        cache.deviation_ != deviation || was.r != c.r || was.g != c.g || was.b != c.b || was.a != c.a) {
        cache.box_ = {w, h};
        cache.radius_ = radius;
        cache.deviation_ = deviation;
        cache.color_ = c;
        cache.Render(dc_);
    }
    if (cache.bitmap_)
        dc_->DrawImage(cache.bitmap_.Get(), D2D1::Point2F(box.left - cache.margin_, box.top - cache.margin_ + down));
}

namespace {

// Lazily creates (and caches on `theme`, see theme.h's ResetIconCache comment) the SVG document
// for `icon`; null without one.
ID2D1SvgDocument* GetOrCreateSvgIcon(ID2D1DeviceContext* dc, const Theme& theme, IconType icon) {
    const int idx = static_cast<int>(icon);
    if (idx < 0) return nullptr;

    if (!theme.svg_ctx5) {
        dc->QueryInterface(IID_PPV_ARGS(&theme.svg_ctx5));
        if (!theme.svg_ctx5) {
            static bool logged = false;
            if (!logged) ombra::Log::Warn("GetOrCreateSvgIcon: no ID2D1DeviceContext5, icons stay blank");
            logged = true;
            return nullptr;
        }
    }
    if (static_cast<size_t>(idx) >= theme.svg_icon_cache.size()) {
        theme.svg_icon_cache.resize(idx + 1);
    }
    if (theme.svg_icon_cache[idx]) return theme.svg_icon_cache[idx].Get();

    const char* xml = IconSvgSource(icon);
    if (!xml) return nullptr;

    ComPtr<IStream> stream;
    stream.Attach(SHCreateMemStream(reinterpret_cast<const BYTE*>(xml), static_cast<UINT>(strlen(xml))));
    if (!stream) return nullptr;

    ComPtr<ID2D1SvgDocument> doc;
    HRESULT hr = theme.svg_ctx5->CreateSvgDocument(stream.Get(), D2D1::SizeF(24.0f, 24.0f), &doc);
    if (FAILED(hr) || !doc) {
        ombra::Log::Warn("GetOrCreateSvgIcon: CreateSvgDocument failed for icon %d (hr=0x%08lX)", idx, hr);
        return nullptr;
    }
    theme.svg_icon_cache[idx] = doc;
    return doc.Get();
}

void ColorToSvgHex(const D2D1_COLOR_F& color, wchar_t (&out)[16]) {
    swprintf_s(out, L"#%02X%02X%02X",
              static_cast<int>(color.r * 255.0f + 0.5f),
              static_cast<int>(color.g * 255.0f + 0.5f),
              static_cast<int>(color.b * 255.0f + 0.5f));
}

}  // namespace

// Draws icon's cached SVG document, tinted to `color` via the root element's `stroke`
// attribute (see icons_svg.h's provenance comment for why this can't just be baked into the SVG).
// If the icon has an `id="dot"` sub-element (Replay, Record -- icons_svg.h), it's separately tinted
// to `dot_color` (or `color`, matching the rest of the icon, if `dot_color` is null) via
// its own `fill` attribute -- this is what lets Record's center dot turn red independently of its
// ring once `dot_active` is set (ActionTileControl, containers.cpp).
// Returns false if this icon has no SVG or it failed to load.
bool Canvas::Icon(const Theme& theme, IconType icon, float cx, float cy, float size, const Color& color, const Color* dot_color) {
    ID2D1SvgDocument* doc = GetOrCreateSvgIcon(dc_, theme, icon);
    if (!doc) return false;

    ComPtr<ID2D1SvgElement> root;
    doc->GetRoot(&root);
    if (!root) return false;

    wchar_t hex[16];
    ColorToSvgHex(color, hex);
    root->SetAttributeValue(L"stroke", D2D1_SVG_ATTRIBUTE_STRING_TYPE_SVG, hex);
    // On the whole icon, so strokes that cross don't show through each other. Set every time: the
    // document is shared by every use of the icon.
    root->SetAttributeValue(L"opacity", color.a);

    ComPtr<ID2D1SvgElement> dot;
    if (SUCCEEDED(doc->FindElementById(L"dot", &dot)) && dot) {
        wchar_t dot_hex[16];
        ColorToSvgHex(dot_color ? *dot_color : color, dot_hex);
        dot->SetAttributeValue(L"fill", D2D1_SVG_ATTRIBUTE_STRING_TYPE_SVG, dot_hex);
    }

    D2D1_MATRIX_3X2_F old_xf;
    dc_->GetTransform(&old_xf);
    const float scale = size / 24.0f;
    // The icon's corner on a whole device pixel: off the grid, a symmetric glyph anti-aliases
    // unevenly (Close's "\" came out sharp and its "/" soft, one arm a pixel longer; 2026-11-06).
    float x0 = cx - size * 0.5f, y0 = cy - size * 0.5f;
    if (old_xf._11 == 1.0f && old_xf._22 == 1.0f && old_xf._12 == 0.0f && old_xf._21 == 0.0f) {
        x0 = std::round(x0 + old_xf.dx) - old_xf.dx;
        y0 = std::round(y0 + old_xf.dy) - old_xf.dy;
    }
    D2D1_MATRIX_3X2_F icon_xf = D2D1::Matrix3x2F::Scale(scale, scale) * D2D1::Matrix3x2F::Translation(x0, y0);
    dc_->SetTransform(icon_xf * old_xf);
    theme.svg_ctx5->DrawSvgDocument(doc);
    dc_->SetTransform(old_xf);
    return true;
}

}  // namespace ombra_ui
