#pragma once

// What the overlay draws on, for one frame. Widgets and screens take a Canvas and never the
// graphics library's own context, so another library can stand behind the same calls. Which one is
// picked when building: nothing here is virtual. canvas_d2d.cpp is the Direct2D one.
//
// The canvas alone moves the origin and sets how text is drawn. A change, or a clip, lasts as long as
// the Scope it returns, and scopes nest.

#include <d2d1_1.h>
#include <dwrite.h>
#include <wrl/client.h>
#include <string>

namespace ombra_ui {

struct Theme;
enum class IconType;
class TextFont;  // a family, size and layout options, from Theme::Font

// Direct2D's own types, so drawing that isn't on the canvas yet shares its values.
using Rect  = D2D1_RECT_F;
using Point = D2D1_POINT_2F;
using Color = D2D1_COLOR_F;

enum class Edge { Hard, Smooth };  // a clip's edge between two pixels: on a whole one, or blended

class Canvas {
public:
    // For a frame begun on `dc`: the origin at the target's corner, and `text` as the frame's text
    // settings (Theme::TextRendering; null: DirectWrite's own). Both are set here, whatever the
    // context was left with by another window's frame.
    Canvas(ID2D1DeviceContext* dc, IDWriteRenderingParams* text);
    Canvas(const Canvas&) = delete;
    Canvas& operator=(const Canvas&) = delete;

    class [[nodiscard]] Scope {
    public:
        ~Scope();
        Scope(const Scope&) = delete;
        Scope& operator=(const Scope&) = delete;

    private:
        friend class Canvas;
        enum class Kind { Offset, Clip, Text };
        Scope(Canvas& canvas, Point to);
        Scope(Canvas& canvas, const Rect& r, Edge edge);
        Scope(Canvas& canvas, IDWriteRenderingParams* text);
        Canvas&                                        canvas_;
        Kind                                           kind_;
        Point                                          at_{};  // as it was
        Rect                                           clip_{};
        size_t                                         probe_first_ = 0;  // g_draw_probe's texts before the clip
        Microsoft::WRL::ComPtr<IDWriteRenderingParams> text_;
    };

    Scope Offset(float dx, float dy);                // moves the origin
    Scope Clip(const Rect& r, Edge edge);            // nothing is drawn outside `r`, and g_draw_probe knows
    Scope TextSettings(IDWriteRenderingParams* text);

    Point Origin() const { return at_; }             // the offsets, added up

    // In pixels. A stroke runs along the middle of its line, `w` wide; a radius is at most half the box.
    void Fill(const Rect& r, float radius, const Color& c);
    void FillEllipse(Point centre, float r, const Color& c);
    void Stroke(const Rect& r, float radius, const Color& c, float w);
    void StrokeEllipse(Point centre, float r, const Color& c, float w);
    void Line(Point a, Point b, const Color& c, float w);

    // Laid out in `r` by the font's options, not cut at its edges. g_draw_probe (ui/draw_probe.h) sees
    // this text; text drawn another way needs DrawProbe::Note. Nothing for a null font.
    void Text(const std::wstring& s, const TextFont* font, const Rect& r, const Color& c);

    // For drawing that has no call here yet. Leave its transform, target and text settings alone.
    ID2D1DeviceContext* native() const { return dc_; }

private:
    void Move(Point at);
    void SetText(IDWriteRenderingParams* text);

    ID2D1DeviceContext*                            dc_;
    Point                                          at_{};
    Microsoft::WRL::ComPtr<IDWriteRenderingParams> text_;
};

// The icon's embedded SVG in colour `c`, its corner on a whole pixel; an id="dot" part takes
// `dot_color` if given. False if the icon has no SVG, or it failed to load.
bool DrawSvgIcon(ID2D1DeviceContext* dc, const Theme& theme, IconType icon, float cx, float cy, float size,
                 const Color& c, const Color* dot_color);

}  // namespace ombra_ui
