#include "ombra-ui/ui/panel_view.h"

#include "ombra-ui/ui/draw_probe.h"
#include "ombra-ui/ui/paint.h"
#include "ombra/util.h"

#include <algorithm>
#include <cmath>
#include <utility>

namespace ombra_ui {

namespace {

using ombra::PanelColor;
using ombra::PanelNode;
using Type  = PanelNode::Type;
using Align = PanelNode::Align;

// A button: never smaller than kButtonDip, which leaves 24 on a panel the user made small.
constexpr float kButtonDip = 28.0f, kButtonPadDip = 6.0f, kButtonTextPadDip = 10.0f, kButtonTextPadYDip = 5.0f, kButtonTextMinDip = 24.0f, kButtonGapDip = 6.0f;
constexpr float kStretchMinDip = 48.0f;  // a bar or graph without a width of its own, where nothing else gives it one

D2D1_COLOR_F Own(uint32_t rgba) {
    return D2D1::ColorF((rgba >> 24 & 255) / 255.0f, (rgba >> 16 & 255) / 255.0f, (rgba >> 8 & 255) / 255.0f, (rgba & 255) / 255.0f);
}

// `text`: on text the accent is the shade that stays readable, elsewhere the fill.
D2D1_COLOR_F ColorOf(const PanelColor& c, const Theme& t, bool text) {
    switch (c.kind) {
        case PanelColor::Kind::kText:    return t.color.text;
        case PanelColor::Kind::kMuted:   return t.color.text2;
        case PanelColor::Kind::kAccent:  return text ? t.color.accent_text : t.color.accent;
        case PanelColor::Kind::kSuccess: return t.color.success;
        case PanelColor::Kind::kWarning: return t.color.warning;
        case PanelColor::Kind::kDanger:  return t.color.danger;
        case PanelColor::Kind::kOwn:     return Own(c.rgba);
    }
    return t.color.text;
}

// Takes the space its row or column gives it, having no size of its own there.
bool Stretches(const PanelNode& n) { return (n.type == Type::kBar || n.type == Type::kGraph) && n.width <= 0; }

// In a column: as wide as the column, whatever its align, because it shows there. The rest is placed by
// the align.
bool FillsWidth(const PanelNode& n) {
    if (Stretches(n)) return true;
    if (n.type != Type::kRow && n.type != Type::kColumn) return false;
    return n.background || std::any_of(n.children.begin(), n.children.end(), [&](const PanelNode& c) {
        return (n.type == Type::kRow && c.grow > 0) || FillsWidth(c);
    });
}

std::unique_ptr<TextLayout> MakeText(const Theme& t, const PanelNode& n, const std::string& font, float s) {
    const TextAlign align = n.text_align == Align::kCenter ? TextAlign::Center : n.text_align == Align::kEnd ? TextAlign::Trailing : TextAlign::Leading;
    return t.LayOut(ombra::WideFromUtf8(n.text), ombra::WideFromUtf8(font), n.weight, static_cast<float>(n.size) * s, align);
}

void DrawGraph(const paint::Paint& p, const PanelNode& n, const D2D1_RECT_F& r, const D2D1_COLOR_F& c, float s) {
    if (n.points.size() < 2) return;
    const auto [min, max] = std::minmax_element(n.points.begin(), n.points.end());
    const double low = n.low.value_or(*min), high = n.high.value_or(*max);
    const float  inset = s;  // half the line, so it isn't cut at the top and bottom
    const auto   at = [&](size_t i) {
        // Nothing past the one end given: flat along it. Neither given: flat in the middle.
        const double flat = n.low ? 0.0 : n.high ? 1.0 : 0.5;
        const double part = high > low ? std::clamp((n.points[i] - low) / (high - low), 0.0, 1.0) : flat;
        return D2D1::Point2F(r.left + (r.right - r.left) * static_cast<float>(i) / static_cast<float>(n.points.size() - 1),
                             r.bottom - inset - (r.bottom - r.top - 2 * inset) * static_cast<float>(part));
    };
    Path path;
    path.Move(at(0));
    for (size_t i = 1; i < n.points.size(); ++i) path.Line(at(i));
    p.canvas->StrokePath(path, p.A(c), 1.5f * s);
}

}  // namespace

IconType PanelIcon(std::string_view name) {
    static constexpr std::pair<std::string_view, IconType> kIcons[] = {
        {"alert", IconType::Alert},       {"assist", IconType::Assist},     {"bell", IconType::Bell},
        {"bookmark", IconType::Bookmark}, {"bug", IconType::Bug},           {"camera", IconType::Camera},
        {"check", IconType::Check},       {"death", IconType::Death},       {"eye", IconType::Eye},
        {"film", IconType::Film},         {"gamepad", IconType::Gamepad2},  {"gauge", IconType::Gauge},
        {"globe", IconType::Globe},       {"highlight", IconType::Highlight}, {"kill", IconType::Kill},
        {"loss", IconType::Loss},         {"mic", IconType::Mic},           {"monitor", IconType::Monitor},
        {"music", IconType::Music},
        {"next", IconType::SkipForward},  {"objective", IconType::Objective}, {"pause", IconType::Pause},
        {"play", IconType::Play},         {"power", IconType::Power},       {"previous", IconType::SkipBack}, {"record", IconType::Record},     {"replay", IconType::Replay},
        {"stop", IconType::Stop},         {"switch", IconType::Switch},       {"volume", IconType::Volume},     {"volume_off", IconType::VolumeOff},
        {"win", IconType::Win},           {"zap", IconType::Zap}};
    for (const auto& [n, icon] : kIcons)
        if (n == name) return icon;
    return IconType::None;
}

void PanelView::Set(ombra::PanelLayout layout, Pictures pictures) {
    layout_   = std::move(layout);
    pictures_ = std::move(pictures);
    root_     = Build(layout_.root);
}

PanelView::Box PanelView::Build(const PanelNode& n) const {
    Box b;
    b.node = &n;
    if (n.type == Type::kPicture && pictures_) b.picture = pictures_(n.picture);
    for (const PanelNode& child : n.children) b.children.push_back(Build(child));
    return b;
}

void PanelView::MeasureBox(Box& b, const Theme& t, float s) const {
    const PanelNode& n = *b.node;
    switch (n.type) {
        case Type::kRow:
        case Type::kColumn: {
            const bool row = n.type == Type::kRow;
            float      along = 0, across = 0, min_along = 0, min_across = 0;
            for (Box& child : b.children) {
                MeasureBox(child, t, s);
                along += row ? child.w : child.h;
                across = (std::max)(across, row ? child.h : child.w);
                min_along += child.min_w;
                min_across = (std::max)(min_across, child.min_w);
            }
            const float gaps = b.children.empty() ? 0.0f : static_cast<float>(n.gap) * s * static_cast<float>(b.children.size() - 1);
            const float pad  = 2 * static_cast<float>(n.pad) * s;
            along += gaps;
            b.min_w = (row ? min_along + gaps : min_across) + pad;
            b.w = (row ? along : across) + pad;
            b.h = (row ? across : along) + pad;
            break;
        }
        case Type::kText: {
            b.text = MakeText(t, n, n.font.empty() ? layout_.font : n.font, s);
            const TextMetrics m = b.text ? b.text->Measure() : TextMetrics{};
            b.w = (std::max)(std::ceil(m.width_trailing), static_cast<float>(n.min_width) * s);
            if (n.max_width > 0) b.w = (std::min)(b.w, static_cast<float>(n.max_width) * s);
            b.h = std::ceil(m.height);
            b.min_w = static_cast<float>(n.min_width) * s;  // the rest ends in "..."
            break;
        }
        case Type::kIcon:
            b.w = b.h = b.min_w = static_cast<float>(n.size) * s;
            break;
        case Type::kButton: {
            const float icon = n.icon.empty() ? 0.0f : static_cast<float>(n.size) * s;
            if (!n.text.empty()) b.text = MakeText(t, n, n.font.empty() ? layout_.font : n.font, s);
            const TextMetrics m = b.text ? b.text->Measure() : TextMetrics{};
            const float text = std::ceil(m.width_trailing);
            const float gap  = icon > 0 && text > 0 ? kButtonGapDip * s : 0.0f;
            // With text of the default size as tall as with an icon of its default size.
            b.h     = (std::max)({icon + 2 * kButtonPadDip * s, std::ceil(m.height) + 2 * kButtonTextPadYDip * s, kButtonDip * s});
            b.w     = (std::max)(icon + gap + text + 2 * (text > 0 ? kButtonTextPadDip : kButtonPadDip) * s, b.h);
            // A long text gives way as one beside it would, not the buttons after it.
            b.min_w = b.w - text + (std::min)(text, kButtonTextMinDip * s);
            break;
        }
        case Type::kPicture:
        case Type::kBar:
        case Type::kGraph:
            b.w = (n.width > 0 ? static_cast<float>(n.width) : kStretchMinDip) * s;
            b.h = static_cast<float>(n.height) * s;
            b.min_w = Stretches(n) ? 0.0f : b.w;
            break;
    }
}

D2D1_SIZE_F PanelView::Measure(const Theme& t, float s) {
    if (!root_.node) return {};
    MeasureBox(root_, t, s);
    const float pad = 2 * static_cast<float>(layout_.pad.value_or(t.size.space_md())) * s;
    return {(std::min)(std::ceil(root_.w + pad), std::floor(static_cast<float>(ombra::kPanelMaxWidth) * s)),
            (std::min)(std::ceil(root_.h + pad), std::floor(static_cast<float>(ombra::kPanelMaxHeight) * s))};
}

D2D1_COLOR_F PanelView::Surface(const Theme& t, bool attached) const {
    D2D1_COLOR_F c = layout_.background ? ColorOf(*layout_.background, t, false) : attached ? t.color.panel : t.color.raised;
    c.a *= static_cast<float>(layout_.opacity);
    return c;
}

D2D1_RECT_F PanelView::Inside(const Theme& t, float s, const D2D1_RECT_F& card) const {
    const float pad = static_cast<float>(layout_.pad.value_or(t.size.space_md())) * s;
    return D2D1::RectF(card.left + pad, card.top + pad, card.right - pad, card.bottom - pad);
}

std::vector<PanelView::Button> PanelView::Buttons(const Theme& t, float s, const D2D1_RECT_F& card) {
    std::vector<Button> out;
    if (!root_.node) return out;
    Arrange(root_, s, Inside(t, s, card));
    const auto add = [&](const auto& self, const Box& b) -> void {
        const PanelNode& n = *b.node;
        if (n.opacity <= 0) return;
        for (const Box& child : b.children) self(self, child);
        if (n.type != Type::kButton || !n.enabled) return;
        const auto r = D2D1::RectF((std::max)(b.at.left, card.left), (std::max)(b.at.top, card.top),
                                   (std::min)(b.at.right, card.right), (std::min)(b.at.bottom, card.bottom));
        if (r.left < r.right && r.top < r.bottom) out.push_back({n.button, r});
    };
    add(add, root_);
    return out;
}

bool PanelView::Point(std::string_view button, bool down) {
    down = down && !button.empty();
    if (pointed_ == button && down_ == down) return false;
    pointed_ = button;
    down_    = down;
    return true;
}

float PanelView::Radius(const Theme& t, float s, const D2D1_RECT_F& card) const {
    return paint::Paint::Cap(card, static_cast<float>(layout_.radius.value_or(t.size.radius_panel())) * s);
}

void PanelView::Draw(Canvas& canvas, const Theme& t, float s, const D2D1_RECT_F& card, const Path* shape) {
    if (!root_.node) return;
    const paint::Paint p{&canvas, t, s};
    const float radius = static_cast<float>(layout_.radius.value_or(t.size.radius_panel())) * s;
    if (!shape) {
        p.Fill(card, radius, Surface(t, false));
        if (!layout_.background) {
            D2D1_COLOR_F line = t.color.line_strong;
            line.a *= static_cast<float>(layout_.opacity);
            p.Stroke(card, radius, line);
        }
    }
    const float pad = static_cast<float>(layout_.pad.value_or(t.size.space_md())) * s;
    // More than the largest panel holds is cut at the card, never drawn over the game. Its round corners
    // cut too, by a layer, only where something can reach them.
    const float corner = shape ? static_cast<float>(t.size.radius_panel()) * s : paint::Paint::Cap(card, radius);
    const bool  round  = corner > 0 && (pad < 0.3f * corner || root_.min_w + 2 * pad > card.right - card.left ||
                                      root_.h + 2 * pad > card.bottom - card.top);
    Arrange(root_, s, Inside(t, s, card));
    const auto inside = canvas.Clip(card, Edge::Smooth);
    if (!round) return DrawBox(canvas, t, s, root_);
    if (shape) {
        const auto corners = canvas.ClipPath(*shape, card);
        return DrawBox(canvas, t, s, root_);
    }
    const auto corners = canvas.ClipRound(card, corner);
    DrawBox(canvas, t, s, root_);
}

void PanelView::Arrange(Box& b, float s, const D2D1_RECT_F& r) const {
    b.at = r;
    if (b.children.empty()) return;
    const PanelNode& n   = *b.node;
    const bool       row = n.type == Type::kRow;
    const float      w = (std::max)(0.0f, r.right - r.left), h = (std::max)(0.0f, r.bottom - r.top);
    const float pad = static_cast<float>(n.pad) * s, gap = static_cast<float>(n.gap) * s;
    const float across = (std::max)(0.0f, (row ? h : w) - 2 * pad);
    float       left   = (row ? w : h) - 2 * pad - gap * static_cast<float>(b.children.size() - 1);
    double      grow   = 0;
    float       shrink = 0;  // what the children can give up
    int         stretching = 0;
    for (const Box& child : b.children) {
        left -= row ? child.w : child.h;
        grow += child.node->grow;
        shrink += child.w - (std::min)(child.w, child.min_w);
        if (Stretches(*child.node)) ++stretching;
    }
    float at = (row ? r.left : r.top) + pad;
    for (Box& child : b.children) {
        const PanelNode& c    = *child.node;
        float            size = row ? child.w : child.h;
        if (left > 0 && grow > 0) size += left * static_cast<float>(c.grow / grow);
        else if (left > 0 && row && Stretches(c)) size += left / static_cast<float>(stretching);
        else if (left < 0 && row && shrink > 0) size -= (std::min)(-left, shrink) * (child.w - (std::min)(child.w, child.min_w)) / shrink;
        float side = row ? child.h : child.w;
        if (n.align == Align::kStretch || (!row && FillsWidth(c))) side = across;
        side = (std::min)(side, across);
        const float off = (row ? r.top : r.left) + pad +
                          (n.align == Align::kCenter ? (across - side) / 2 : n.align == Align::kEnd ? across - side : 0.0f);
        Arrange(child, s, row ? D2D1::RectF(at, off, at + size, off + side) : D2D1::RectF(off, at, off + side, at + size));
        at += size + gap;
    }
}

// In dips.
static float CornerOf(const PanelNode& n, const Theme& t) {
    return n.theme_radius ? t.size.radius_control() : static_cast<float>(n.radius);
}

void PanelView::DrawButton(Canvas& canvas, const Theme& t, float s, const Box& b) const {
    const PanelNode&   n = *b.node;
    const paint::Paint p{&canvas, t, s};
    const bool         over = n.enabled && pointed_ == n.button, down = over && down_;
    const float        h = b.at.bottom - b.at.top;
    const float        radius = t.size.control_radius(h, s);
    D2D1_COLOR_F ink = ColorOf(n.color, t, true);
    if (n.primary) {
        p.Fill(b.at, radius, !n.enabled ? t.color.PressedLayer() : down ? t.color.accent_pressed : over ? t.color.accent_hover : t.color.accent);
        ink = t.color.on_accent;
    } else if (over) {  // stronger than the overlay's layers: a panel's card is see-through
        p.Fill(b.at, radius, D2D1::ColorF(t.color.text.r, t.color.text.g, t.color.text.b, down ? 0.18f : 0.10f));
    }
    if (!n.enabled) ink = t.color.text_off;
    const float icon = n.icon.empty() ? 0.0f : static_cast<float>(n.size) * s;
    if (b.text) b.text->SetWidth(1.0e6f);  // as MeasureBox had it
    const TextMetrics m = b.text ? b.text->Measure() : TextMetrics{};
    const float gap  = icon > 0 && m.width > 0 ? kButtonGapDip * s : 0.0f;
    const float room = (std::max)(0.0f, b.at.right - b.at.left - icon - gap - 2 * kButtonTextPadDip * s);
    const float text = (std::min)(std::ceil(m.width_trailing), room);
    if (b.text) b.text->SetWidth(text);  // the rest ends in "..."
    const float left = (b.at.left + b.at.right - icon - gap - text) / 2, middle = (b.at.top + b.at.bottom) / 2;
    if (icon > 0) DrawIcon(canvas, t, PanelIcon(n.icon), left + icon / 2, middle, icon, p.A(ink));
    if (!b.text) return;
    if (g_draw_probe) g_draw_probe->Note(canvas.Origin(), ombra::WideFromUtf8(n.text), b.at);
    canvas.Text(*b.text, {std::round(left + icon + gap), std::round(middle - std::ceil(m.height) / 2)}, p.A(ink), false);
}

void PanelView::DrawBox(Canvas& canvas, const Theme& t, float s, Box& b) const {
    const double opacity = b.node->opacity;
    if (opacity <= 0) return;  // it keeps its place
    if (opacity >= 1) return DrawSolid(canvas, t, s, b);
    const auto faded = canvas.Fade(static_cast<float>(opacity));
    DrawSolid(canvas, t, s, b);
}

void PanelView::DrawSolid(Canvas& canvas, const Theme& t, float s, Box& b) const {
    const PanelNode&  n = *b.node;
    const D2D1_RECT_F r = b.at;
    const paint::Paint p{&canvas, t, s};
    const float        w = (std::max)(0.0f, r.right - r.left), h = (std::max)(0.0f, r.bottom - r.top);
    switch (n.type) {
        case Type::kRow:
        case Type::kColumn:
            if (n.background) p.Fill(r, CornerOf(n, t) * s, ColorOf(*n.background, t, false));
            for (Box& child : b.children) DrawBox(canvas, t, s, child);
            break;
        case Type::kButton:
            DrawButton(canvas, t, s, b);
            break;
        case Type::kText: {
            if (!b.text) break;
            // Its place can be wider than it may be: a stretched one's, or with `grow`.
            const float most = n.max_width > 0 ? (std::min)(w, static_cast<float>(n.max_width) * s) : w;
            const float left = r.left + (n.text_align == Align::kCenter ? (w - most) / 2 : n.text_align == Align::kEnd ? w - most : 0.0f);
            b.text->SetWidth(most);
            b.text->SetHeight((std::max)(h, b.h));
            if (g_draw_probe) g_draw_probe->Note(canvas.Origin(), ombra::WideFromUtf8(n.text), r);
            // Whole pixels, or small text blurs.
            canvas.Text(*b.text, {std::round(left), std::round(r.top + (h - b.h) / 2)}, p.A(ColorOf(n.color, t, true)), true);
            break;
        }
        case Type::kIcon:
            DrawIcon(canvas, t, PanelIcon(n.icon), (r.left + r.right) / 2, (r.top + r.bottom) / 2, static_cast<float>(n.size) * s,
                     p.A(ColorOf(n.color, t, true)));
            break;
        case Type::kPicture: {
            if (!b.picture || b.picture->bgra.empty()) break;
            // Whole, in the middle of its place.
            const Size  size{static_cast<float>(b.picture->w), static_cast<float>(b.picture->h)};
            const float fit = (std::min)(w / size.width, h / size.height);
            const float pw = size.width * fit / 2, ph = size.height * fit / 2;
            const float cx = (r.left + r.right) / 2, cy = (r.top + r.bottom) / 2;
            const Rect  at{cx - pw, cy - ph, cx + pw, cy + ph};
            const auto  draw = [&] { return b.image && canvas.Draw(*b.image, at, paint::Paint::Cap(at, CornerOf(n, t) * s), 1, Scaling::Smooth); };
            if (draw()) break;
            // Not made yet, or its device is gone. `picture` keeps the pixels, so the image needn't.
            b.image = Image::FromPixels(b.picture->w, b.picture->h, b.picture->bgra, false, false);
            draw();
            break;
        }
        case Type::kBar: {
            D2D1_COLOR_F track = n.track ? ColorOf(*n.track, t, false) : t.color.text;
            if (!n.track) track.a *= 0.16f;
            p.Fill(r, h / 2, track);
            const float fill = w * static_cast<float>(n.value);
            if (fill > 0) p.Fill(D2D1::RectF(r.left, r.top, r.left + (std::max)(fill, (std::min)(h, w)), r.bottom), h / 2, ColorOf(n.color, t, false));
            break;
        }
        case Type::kGraph:
            DrawGraph(p, n, r, ColorOf(n.color, t, false), s);
            break;
    }
}

Path DrawAttachedShape(Canvas& canvas, ToastSpot spot, const Rect& card, float radius, const std::vector<AttachedBand>& bands) {
    Path path = AttachedToastPath(spot, card, radius);
    for (const AttachedBand& band : bands) {
        // The fillets, beside the card and past its end, belong to the panel they touch.
        const Rect across{card.left - radius, band.top <= card.top ? card.top - radius : band.top, card.right + radius,
                          band.bottom >= card.bottom ? card.bottom + radius : band.bottom};
        canvas.FillPath(path, band.color, &across);
    }
    return path;
}

}  // namespace ombra_ui
