#pragma once

// What the overlay draws on, for one frame. Widgets and screens take a Canvas and never the
// graphics library's own context, so another library can stand behind the same calls. Which one is
// picked when building: nothing here is virtual. canvas_d2d.cpp is the Direct2D one.
//
// The canvas alone moves the origin and sets how text is drawn. A change, or a clip, lasts as long as
// the Scope it returns, and scopes nest.

#include "ombra-ui/ui/fonts.h"

#include <d2d1_3.h>
#include <d2d1svg.h>
#include <dwrite.h>
#include <wrl/client.h>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

struct IDXGISurface;

namespace ombra_ui {

enum class IconType;
class TextFont;  // a family, size and layout options, from Theme::Font

// Direct2D's own types, so drawing that isn't on the canvas yet shares its values.
using Rect  = D2D1_RECT_F;
using Point = D2D1_POINT_2F;
using Color = D2D1_COLOR_F;
using Size  = D2D1_SIZE_F;

enum class Edge { Hard, Smooth };  // a clip's edge between two pixels: on a whole one, or blended
enum class Scaling { Linear, Smooth };  // Smooth: for a small picture drawn at another size than its own

// A picture: pixels, put on the graphics device at its first draw and again if the device changes.
class Image {
public:
    // Rows from the top, BGRA with premultiplied alpha; `opaque`: the alpha means nothing. Null if
    // `bgra` is too short. Without `keep` the pixels are freed once they are on the device: only for
    // a picture its owner can load again, since another device can't draw it.
    static std::shared_ptr<Image> FromPixels(uint32_t w, uint32_t h, std::vector<uint8_t> bgra, bool opaque, bool keep);
    // A video player's picture, opaque: `surface` itself (BGRA), so what the player puts there next is what the
    // next draw shows. Only for the device it was made on. Null for a null surface.
    static std::shared_ptr<Image> FromSurface(IDXGISurface* surface);

    Size size() const { return {static_cast<float>(w_), static_cast<float>(h_)}; }

private:
    friend class Canvas;
    Image() = default;
    ID2D1Bitmap1* On(ID2D1DeviceContext* dc);  // null: can't be drawn there

    uint32_t                             w_ = 0, h_ = 0;
    bool                                 opaque_ = false, keep_ = true, failed_ = false;
    std::vector<uint8_t>                 bgra_;
    Microsoft::WRL::ComPtr<IDXGISurface> surface_;  // instead of bgra_
    Microsoft::WRL::ComPtr<ID2D1Device>  device_;  // the one bitmap_ is on
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> bitmap_;
};

// An outline of straight lines and arcs, filled on its inside.
class Path {
public:
    enum class Op : uint8_t { Move, Line, Arc, Close };
    struct Step {
        Op    op;
        Point to{};
        float r = 0;
        bool  clockwise = true;
    };
    void Move(Point p) { steps.push_back({Op::Move, p}); }
    void Line(Point p) { steps.push_back({Op::Line, p}); }
    void Arc(Point p, float r, bool clockwise) { steps.push_back({Op::Arc, p, r, clockwise}); }  // the short way round
    void Close() { steps.push_back({Op::Close}); }
    std::vector<Step> steps;
};

// A part that FillExcept leaves out: the outline if it has one, else the box with its corners.
struct Hole {
    Rect  box{};
    float radius = 0;
    Path  outline;
};

struct GradientStop {
    float at;  // 0 to 1
    Color color;
};

enum class TextAlign { Leading, Center, Trailing };

struct FontSpec {
    std::wstring family;     // unless `embedded` names one
    UiFont       embedded = UiFont::System;  // Inter or Geist: the one inside the program; System: `family`
    int          weight = 400;
    float        size = 13;  // pixels
    TextAlign    align = TextAlign::Leading;
    bool         wrap = false, trim = false, vcenter = false;  // as TextOpts
    // Off for faces without hinting: rounding their x-height up a pixel drew 13 px Inter 12% taller.
    bool         grid_fit = true;
};

struct TextMetrics {
    float width = 0, width_trailing = 0, height = 0;  // trailing: with the blanks at the end
    int   lines = 0;
};

// Text in a box of `w` by `h`. Lays it out anew each time.
TextMetrics MeasureText(const TextFont& font, const std::wstring& text, float w, float h);
// Its width there if the font didn't cut it short; 0 for a font that never does.
float UntrimmedWidth(const TextFont& font, const std::wstring& text, float w, float h);
// How far under the top of `text`'s box the middle of its first line's capitals is.
float CapMiddle(const TextFont& font, const std::wstring& text);

// Text laid out once and drawn many times, in a box of its own (Theme::LayOut). Everything else is Canvas::Text.
class TextLayout {
public:
    struct Native;
    explicit TextLayout(std::unique_ptr<Native> n);
    ~TextLayout();
    TextLayout(const TextLayout&) = delete;
    TextLayout& operator=(const TextLayout&) = delete;

    void        SetWidth(float w);  // a longer line ends in "..."
    void        SetHeight(float h);
    TextMetrics Measure() const;

private:
    friend class Canvas;
    std::unique_ptr<Native> n_;
};

// Makes fonts. A theme opens one for itself; what it made outlives it.
class FontSource {
public:
    static std::shared_ptr<const FontSource> Open();  // null on failure
    std::shared_ptr<const TextFont> Make(const FontSpec& spec) const;  // null on failure
    // One line, its digits all of one width. Null on failure.
    std::unique_ptr<TextLayout> LayOut(const std::wstring& text, const FontSpec& spec) const;

    struct Native;
    explicit FontSource(std::unique_ptr<Native> n);
    ~FontSource();

private:
    std::unique_ptr<Native> n_;
};

// A blurred shadow, kept between frames by what casts it.
class ShadowCache {
public:
    void Reset() { bitmap_.Reset(), device_.Reset(); }
    static int RendersForTest();  // blurs so far, of every cache

private:
    friend class Canvas;
    void Render(ID2D1DeviceContext* dc);
    Size                                 box_{};
    float                                radius_ = 0, deviation_ = 0, margin_ = 0;
    Color                                color_{};
    Microsoft::WRL::ComPtr<ID2D1Device>  device_;  // the one bitmap_ is on
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> bitmap_;
};

// The icons drawn so far, loaded once each. They belong to the device they were first drawn on:
// Reset before drawing on another, and before that one goes.
class IconCache {
public:
    // Documents first: the context may hold the last reference to their device, and they need it to go.
    void Reset() { documents_.clear(), dc_.Reset(); }

private:
    friend class Canvas;
    ID2D1SvgDocument* Get(ID2D1DeviceContext* dc, IconType icon);  // null: no SVG, or it failed to load
    Microsoft::WRL::ComPtr<ID2D1DeviceContext5>           dc_;
    std::vector<Microsoft::WRL::ComPtr<ID2D1SvgDocument>> documents_;  // by IconType
};

class Canvas {
public:
    // For a frame begun on `dc`: the origin at the target's corner, whatever the context was left
    // with by another window's frame.
    explicit Canvas(ID2D1DeviceContext* dc);
    Canvas(const Canvas&) = delete;
    Canvas& operator=(const Canvas&) = delete;

    class [[nodiscard]] Scope {
    public:
        ~Scope();
        Scope(const Scope&) = delete;
        Scope& operator=(const Scope&) = delete;

    private:
        friend class Canvas;
        enum class Kind { Offset, Clip, Layer, Fade };
        Scope(Canvas& canvas, Point to);
        Scope(Canvas& canvas, const Rect& r, Edge edge);
        Scope(Canvas& canvas, const Rect& r, float radius);
        Scope(Canvas& canvas, const Path& path, const Rect& bounds);
        Scope(Canvas& canvas, float opacity);
        Canvas& canvas_;
        Kind    kind_;
        Point   at_{};  // as it was
        Rect    clip_{};
        size_t  probe_first_ = 0;  // g_draw_probe's texts before the clip
    };

    Scope Offset(float dx, float dy);                // moves the origin
    Scope Clip(const Rect& r, Edge edge);            // nothing is drawn outside `r`, and g_draw_probe knows
    Scope ClipRound(const Rect& r, float radius);    // the same with round corners, its edge blended
    Scope ClipPath(const Path& path, const Rect& bounds);  // the same inside an outline that `bounds` holds
    Scope Fade(float opacity);                       // all that is drawn, as one picture: parts that overlap don't show through

    Point Origin() const { return at_; }             // the offsets, added up

    // In pixels. A stroke runs along the middle of its line, `w` wide; a radius is at most half the box.
    // Dashes are 4 widths long, 3 apart.
    void Fill(const Rect& r, float radius, const Color& c);
    void FillEllipse(Point centre, float r, const Color& c);
    void FillPath(const Path& path, const Color& c, const Rect* within = nullptr);  // `within`: only the part inside it
    void FillExcept(const Rect& r, std::span<const Hole> holes, const Color& c);    // holes may overlap, and reach outside `r`
    void StrokePath(const Path& path, const Color& c, float w);                     // round ends and corners
    void FillGradient(const Rect& r, float radius, Point from, Point to, std::span<const GradientStop> stops);
    void Stroke(const Rect& r, float radius, const Color& c, float w, bool dashed = false);
    void StrokeEllipse(Point centre, float r, const Color& c, float w);
    void Line(Point a, Point b, const Color& c, float w);

    // The picture, or only its part `from` (in the picture's own pixels), stretched over `r`, with round
    // corners if `radius` isn't 0. False if it couldn't be drawn (see Image).
    bool Draw(Image& image, const Rect& r, float radius = 0, float opacity = 1, Scaling scaling = Scaling::Linear,
              const Rect* from = nullptr);

    // Under a solid `box` with corners of `radius`: its shape blurred by `deviation` (standard, in pixels),
    // `down` pixels lower. Blurred again only when something but the place changes.
    void Shadow(ShadowCache& cache, const Rect& box, float radius, float deviation, float down, const Color& c);

    // Laid out in `r` by the font's options, not cut at its edges. g_draw_probe (ui/draw_probe.h) sees
    // this text; text drawn another way needs DrawProbe::Note. Nothing for a null font.
    void Text(const std::wstring& s, const TextFont* font, const Rect& r, const Color& c);
    // Its box's corner at `at`; emoji in colour. `cut`: nothing outside the box. g_draw_probe needs a Note.
    void Text(const TextLayout& text, Point at, const Color& c, bool cut);

    // The icon's embedded SVG in colour `c`, its corner on a whole pixel; an id="dot" part takes
    // `dot_color` if given. False if the icon has no SVG, or it failed to load.
    bool Icon(IconCache& cache, IconType icon, float cx, float cy, float size, const Color& c, const Color* dot_color);

private:
    void Move(Point at);
    void SetText(IDWriteRenderingParams* text);  // how the font wants to be drawn; null: DirectWrite's own

    ID2D1DeviceContext*                            dc_;
    Point                                          at_{};
    Microsoft::WRL::ComPtr<IDWriteRenderingParams> text_;
};

}  // namespace ombra_ui
