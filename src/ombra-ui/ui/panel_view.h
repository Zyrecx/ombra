#pragma once

// An add-on's on-screen panel (ombra/panel_layout.h), measured and drawn. The live panels, what
// arranges them and the test images draw through here, so they can't differ.

#include "ombra-ui/ui/canvas.h"
#include "ombra-ui/ui/containers.h"
#include "ombra-ui/ui/file_icon.h"
#include "ombra-ui/ui/theme.h"
#include "ombra/panel_layout.h"

#include <d2d1_1.h>

#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace ombra_ui {

class PanelView {
public:
    // A picture by its path in the add-on's folder, asked for once per Set; null: its place stays empty.
    using Pictures = std::function<std::shared_ptr<const FileIcon>(const std::string& path)>;

    PanelView() = default;
    PanelView(const PanelView&) = delete;  // root_ points into layout_
    PanelView& operator=(const PanelView&) = delete;

    void Set(ombra::PanelLayout layout, Pictures pictures = {});
    const ombra::PanelLayout& Layout() const { return layout_; }

    // The card's size in whole pixels at scale `s`, at most kPanelMaxWidth x kPanelMaxHeight DIPs.
    // `s` needn't be the theme's font scale: only the font's name is taken from there.
    D2D1_SIZE_F Measure(const Theme& t, float s);

    // The card and what is in it. `shape`: only what is in it, kept inside the attached shape it is
    // part of (DrawAttachedShape's). Measure first.
    void Draw(Canvas& canvas, const Theme& t, float s, const D2D1_RECT_F& card, ID2D1Geometry* shape = nullptr);

    // The card's corners, unless it is part of an attached shape.
    float Radius(const Theme& t, float s, const D2D1_RECT_F& card) const;

    // Where its buttons that can be pressed are, for a card as Draw is given; cut at the card.
    struct Button {
        std::string id;
        D2D1_RECT_F rect{};
    };
    std::vector<Button> Buttons(const Theme& t, float s, const D2D1_RECT_F& card);
    // The button the pointer is over, "" for none, and whether it is held down on it. By name, so a
    // panel sent again keeps it. True: it looks different now.
    bool Point(std::string_view button, bool down);

    // The colour behind it all, its opacity included.
    D2D1_COLOR_F Surface(const Theme& t, bool attached) const;

private:
    struct Box {
        const ombra::PanelNode*                  node = nullptr;
        float                                    w = 0, h = 0;  // its own size
        float                                    min_w = 0;     // no narrower than this, or it is drawn over its neighbour
        Microsoft::WRL::ComPtr<IDWriteTextLayout> text;
        std::shared_ptr<const FileIcon>          picture;
        Microsoft::WRL::ComPtr<ID2D1Bitmap1>     bitmap;  // `picture`, built on the first Draw on `device`
        Microsoft::WRL::ComPtr<ID2D1Device>      device;
        D2D1_RECT_F                              at{};     // its place, from Arrange
        std::vector<Box>                         children;
    };
    Box  Build(const ombra::PanelNode& n) const;
    void MeasureBox(Box& b, const Theme& t, float s) const;
    D2D1_RECT_F Inside(const Theme& t, float s, const D2D1_RECT_F& card) const;
    void Arrange(Box& b, float s, const D2D1_RECT_F& r) const;
    void DrawBox(ID2D1DeviceContext* dc, const Theme& t, float s, Box& b) const;
    void DrawButton(ID2D1DeviceContext* dc, const Theme& t, float s, const Box& b) const;

    ombra::PanelLayout layout_;
    Pictures           pictures_;
    Box                root_;
    std::string        pointed_;  // the button the pointer is over
    bool               down_ = false;
};

// One panel's part of an attached shape, from `top` to `bottom` across all of it.
struct AttachedBand {
    float        top = 0, bottom = 0;
    D2D1_COLOR_F color{};  // PanelView::Surface
};
// The one silhouette attached panels share, grown out of the edges `spot` touches, each in its own
// colour; `card` without its fillets. The silhouette comes back, for PanelView::Draw; null: it couldn't be made.
Microsoft::WRL::ComPtr<ID2D1PathGeometry> DrawAttachedShape(ID2D1DeviceContext* dc, ToastSpot spot, const D2D1_RECT_F& card,
                                                            float radius, const std::vector<AttachedBand>& bands);

// What a layout's icon name draws; None for a name kPanelIcons lacks.
IconType PanelIcon(std::string_view name);

}  // namespace ombra_ui
