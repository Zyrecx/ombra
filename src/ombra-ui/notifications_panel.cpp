#include "ombra-ui/notifications_panel.h"

#include "ombra-ui/screens.h"
#include "ombra-ui/toast_window.h"
#include "ombra-ui/ui/paint.h"
#include "ombra/brand.h"
#include "ombra/displays_down.h"
#include "ombra/i18n.h"
#include "ombra/paths.h"

#include <algorithm>
#include <cmath>
#include <cwchar>
#include <cwctype>

namespace ombra_ui {

using namespace paint;
using ombra::Tr;

namespace {

// A section's heading in capitals, whatever the language's own case.
std::wstring Heading(const wchar_t* en) {
    std::wstring s = Tr(en);
    for (auto& ch : s) ch = static_cast<wchar_t>(std::towupper(ch));
    return s;
}

D2D1_COLOR_F ToneColor(const Theme& t, ToastCard::Tone tone) {
    switch (tone) {
        case ToastCard::Tone::Danger:  return t.color.danger;
        case ToastCard::Tone::Warning: return t.color.warning;
        case ToastCard::Tone::Success: return t.color.success;
        default:                       return t.color.text3;
    }
}

// A chevron pointing right, glyph-sized, centred at (cx, cy).
void RightChevron(const Paint& p, float cx, float cy, const D2D1_COLOR_F& c) {
    const float w = p.t.size.glyph() * 0.2f * p.s, h = p.t.size.glyph() * 0.4f * p.s;
    p.Line(cx - w, cy - h, cx + w, cy, c);
    p.Line(cx + w, cy, cx - w, cy + h, c);
}

float Line(TypeRole r, float s) { return LineHeight(r) * s; }

// Pixels: the theme's fonts are already at the drawing scale `s`.
float TextWidth(const Theme& t, const std::wstring& str, TypeRole role, float s) {
    (void)s;
    return t.MeasureText(t.Font(role), str).width;
}

// A frame condition (frames_dropped, source_fps) as one line, empty for another kind.
std::wstring FrameConditionText(const ombra::JsonValue& c) {
    const auto num = [&c](const char* key) {
        const auto* v = c.Find(key);
        return v && v->type == ombra::JsonValue::Type::Number ? v->num : 0.0;
    };
    const auto str = [&c](const char* key) {
        const auto* v = c.Find(key);
        return v && v->type == ombra::JsonValue::Type::String ? v->str : std::string();
    };
    const auto text = [](double v) {
        wchar_t b[32];
        swprintf(b, std::size(b), L"%.0f", v);
        return std::wstring(b);
    };
    const double seconds = num("seconds");
    const std::wstring span = seconds >= 90 ? ombra::TrF(L"Last {0} min", {text(std::round(seconds / 60))})
                                            : ombra::TrF(L"Last {0} s", {text(seconds)});
    const std::string kind = str("kind");
    if (kind == "preset_slow") {
        // The engine sends it for an explicit preset only (Auto would step), as the encoder's name: "p7".
        return ombra::TrF(L"Encoder preset {0} can't keep up", {PresetLabel(str("preset"))});
    }
    if (kind == "frames_dropped")
        return ombra::TrF(L"{0}: " OMBRA_PRODUCT_NAME " dropped {1}% of frames, so clips may stutter",
                          {span, text(num("dropped_pct"))});
    if (kind != "source_fps") return {};
    // The engine judges a source only when it is a game: a still window or display repeats frames
    // as a matter of course, and its clip doesn't stutter.
    const std::wstring game = ombra::TrC(L"frame notice: the {1}", L"game");
    return ombra::TrF(num("dropped_pct") == 0 ? L"{0}: the {1} sent {2} of {3} fps; " OMBRA_PRODUCT_NAME " dropped none"
                                              : L"{0}: the {1} sent {2} of {3} fps",
                      {span, game, text(num("sent_fps")), text(num("fps"))});
}

}  // namespace

std::vector<NowItem> NowItemsFromStatus(const ombra::JsonValue& status) {
    std::vector<NowItem> items;
    // Home's plate words it the same way (screens.cpp UpdateHeadline); the sheet behind "How to fix"
    // is Home's too.
    if (const ExclusiveView ex = ParseExclusiveView(status); !ex.game.empty()) {
        NowItem item;
        item.title = ex.fixed ? ombra::TrF(L"Restart {0} to record it", {ex.game})
                              : ombra::TrF(L"{0} can't be recorded in this fullscreen mode", {ex.game});
        item.detail = Tr(ex.fixed ? L"It takes effect the next time you start the game." : L"It runs in exclusive fullscreen.");
        if (!ex.fixed) item.primary = NowAction::ExclusiveHowTo;  // a restart is all that's left
        items.push_back(std::move(item));
    }
    const auto* list = status.Find("conditions");
    if (!list || list->type != ombra::JsonValue::Type::Array) return items;
    for (const auto& c : list->arr) {
        NowItem item;
        if (const auto* kind = c.Find("kind"); kind && kind->str == "recording_down") {
            const auto* cause = c.Find("cause");
            const ombra::DisplaysDown displays = ombra::DisplaysDownFromJson(c.Find("displays"));
            item.tone = displays.Partial() ? ToastCard::Tone::Warning : ToastCard::Tone::Danger;
            item.title = displays.Partial() ? ombra::DisplaysNotRecordingText(displays) : std::wstring(Tr(L"Not recording"));
            item.detail = Tr(cause && cause->str == "gpu"
                ? L"The GPU stopped responding. " OMBRA_PRODUCT_NAME L" keeps trying to start again."
                : L"Capture keeps failing. " OMBRA_PRODUCT_NAME L" keeps trying to start again.");
            items.push_back(std::move(item));
            continue;
        }
        item.title = FrameConditionText(c);
        if (item.title.empty()) continue;
        const auto* sev = c.Find("severity");
        item.tone = sev && sev->type == ombra::JsonValue::Type::String && sev->str == "danger" ? ToastCard::Tone::Danger
                                                                                               : ToastCard::Tone::Warning;
        if (const auto* kind = c.Find("kind"); kind && kind->type == ombra::JsonValue::Type::String &&
                                               kind->str == "preset_slow") {
            // It stands in for the drops it causes (the engine sends one entry per stutter).
            const auto* pct = c.Find("dropped_pct");
            const double dropped = pct && pct->type == ombra::JsonValue::Type::Number ? pct->num : 0;
            wchar_t b[16];
            swprintf(b, std::size(b), L"%.0f", dropped);
            item.detail = dropped >= 0.5
                ? ombra::TrF(L"Encoding fell behind and " OMBRA_PRODUCT_NAME " dropped {0}% of frames. "
                             L"Auto switches to a faster preset when that happens.", {b})
                : Tr(L"Encoding takes most of each frame's time, so a busy scene can stutter. "
                     L"Auto switches to a faster preset when that happens.");
            item.primary = NowAction::UseAutoPreset;
        }
        items.push_back(std::move(item));
    }
    return items;
}

std::wstring NowActionLabel(NowAction a) {
    switch (a) {
        case NowAction::ExclusiveHowTo: return Tr(L"How to fix");
        case NowAction::UseAutoPreset:  return Tr(L"Use Auto");
        default:                        return {};
    }
}

std::wstring NoticeActionLabel(NoticeAction a) {
    switch (a) {
        case NoticeAction::ShowLog:    return Tr(L"See the log");
        case NoticeAction::OpenFolder: return Tr(L"Open folder");
        default:                       return {};
    }
}

bool EarlierItemFor(const ombra::Notice& n, EarlierItem* out) {
    ToastCard card;
    if (!ToastCardFor(n.event, n.params, &card)) return false;
    *out = {};
    out->id = n.id;
    out->title = card.title;
    // The toast's "See the log" is the link here, not a second line saying it.
    out->detail = !card.note.empty() ? card.note
                  : card.detail == NoticeActionLabel(NoticeAction::ShowLog) ? std::wstring{} : card.detail;
    if (!card.app.empty()) out->detail = out->detail.empty() ? card.app : card.app + L" · " + out->detail;
    out->tone = card.tone == ToastCard::Tone::Warning ? ToastCard::Tone::Warning : ToastCard::Tone::Danger;
    out->when = FormatWhen(n.unix_time, /*bare_today=*/true);
    // Where the file went instead, when it went somewhere else; else the log says what failed.
    if (!n.params.last_resort.folder.empty()) {
        out->action = NoticeAction::OpenFolder;
        out->folder = n.params.last_resort.folder;
    } else if (n.event == L"save_elsewhere" || n.event == L"shot_elsewhere") {
        out->action = NoticeAction::OpenFolder;
        out->folder = ombra::FallbackClipsDir();
        if (out->folder.empty()) out->action = NoticeAction::None;
    } else if (card.tone == ToastCard::Tone::Danger || n.event == L"save_partly") {
        out->action = NoticeAction::ShowLog;
    }
    return true;
}

// --- Geometry ---------------------------------------------------------------------------------

namespace {

constexpr TextOpts kWrapped{TextAlign::Leading, /*wrap=*/true, /*trim=*/false, /*vcenter=*/false};

// At least one line, so an empty string still holds its line.
float WrappedHeight(const Theme& t, const std::wstring& str, TypeRole role, float width, float s) {
    if (str.empty()) return 0;
    return (std::max)(Line(role, s), t.MeasureText(t.Font(role, kWrapped), str, (std::max)(1.0f, width)).height);
}

}  // namespace

float NotificationsPanel::TitleReserve(const Theme& t, float s, const EarlierItem& e) const {
    const Sizes& z = t.size;
    const float time = TextWidth(t, e.when, TypeRole::Caption, s) + z.space_md() * s;
    const float x = z.control_xs() * s + 2 * z.space_xs() * s - z.space_sm() * s;  // see Layout's dismiss box
    return (std::max)(time, x);
}

void NotificationsPanel::MeasureRows(const Theme& t, float s) {
    const Sizes& z = t.size;
    const float pad = z.space_lg() * s;
    const float inner = bounds.right - bounds.left - 2 * pad;
    const float now_w = inner - 2 * z.space_md() * s - 3 * s - z.space_md() * s;  // card padding, bar, gap
    now_m_.clear();
    for (const auto& n : now)
        now_m_.push_back({WrappedHeight(t, n.title, TypeRole::Label, now_w, s),
                          WrappedHeight(t, n.detail, TypeRole::Body, now_w, s)});
    now_primary_.resize(now.size());  // the same cards poll after poll: their hover carries on
    now_secondary_.assign(now.size(), D2D1_RECT_F{});
    for (size_t i = 0; i < now.size(); ++i) {
        ButtonControl& b = now_primary_[i];
        b.label = NowActionLabel(now[i].primary);
        b.kind = ButtonControl::Kind::Primary;
        b.in_row = true;
        b.visible = now[i].primary != NowAction::None;
        if (!b.visible) b.hovered = false;
    }
    const float row_w = inner - z.space_lg() * s;  // past the tone dot's lane
    earlier_m_.clear();
    for (const auto& e : earlier)
        earlier_m_.push_back({WrappedHeight(t, e.title, TypeRole::Label, row_w - TitleReserve(t, s, e), s),
                              WrappedHeight(t, e.detail, TypeRole::Body, row_w, s)});
}

float NotificationsPanel::NowItemHeight(const Theme& t, float s, size_t i) const {
    const Sizes& z = t.size;
    const Measured m = i < now_m_.size() ? now_m_[i] : Measured{Line(TypeRole::Label, s), 0};
    float h = 2 * z.space_md() * s + m.title;
    if (m.detail > 0) h += z.space_xxs() * s + m.detail;
    if (i < now.size() && (now[i].primary != NowAction::None || now[i].secondary != NowAction::None))
        h += z.space_md() * s + z.control_sm() * s;  // the buttons' row
    return h;
}

float NotificationsPanel::EarlierRowHeight(const Theme& t, float s, size_t i) const {
    const Sizes& z = t.size;
    const Measured m = i < earlier_m_.size() ? earlier_m_[i] : Measured{Line(TypeRole::Label, s), 0};
    float h = 2 * z.space_sm() * s + m.title;
    if (m.detail > 0) h += z.space_xxs() * s + m.detail;
    if (earlier[i].action != NoticeAction::None) h += z.space_xs() * s + Line(TypeRole::Label, s);
    return h;
}

float NotificationsPanel::ContentHeight(const Theme& t, float s) const {
    const Sizes& z = t.size;
    float h = Line(TypeRole::Caption, s) + z.space_sm() * s;  // NOW
    if (now.empty()) {
        h += z.control_xs() * s;
    } else {
        for (size_t i = 0; i < now.size(); ++i) h += NowItemHeight(t, s, i) + (i ? z.space_sm() * s : 0.0f);
    }
    h += z.space_xl() * s + Line(TypeRole::Caption, s) + z.space_xs() * s;  // EARLIER
    if (earlier.empty()) {
        h += z.control_sm() * s;
    } else {
        for (size_t i = 0; i < earlier.size(); ++i) h += EarlierRowHeight(t, s, i);
    }
    return h;
}

void NotificationsPanel::Place(const D2D1_RECT_F& anchor, const D2D1_RECT_F& view, const Theme& t, float s) {
    anchor_ = anchor;
    view_ = view;
    scroll_y_ = 0;
    Relayout(t, s);
    Opened();
}

void NotificationsPanel::Relayout(const Theme& t, float s) {
    const Sizes& z = t.size;
    theme_ = &t;
    s_ = s;
    const float pad = z.space_lg() * s, margin = z.space_md() * s, gap = z.space_xs() * s;
    const float w = z.S(WidthDip()) * s;
    const float right = (std::min)(anchor_.right, view_.right - margin);
    bounds.left = (std::max)(view_.left + margin, right - w);
    bounds.right = right;
    MeasureRows(t, s);  // needs the width only
    content_h_ = ContentHeight(t, s);
    const float head = pad + Line(TypeRole::Title, s) + z.space_md() * s;
    const float top = anchor_.bottom + gap;
    const float most = (std::max)(head + pad, view_.bottom - margin - top);
    const float h = (std::min)(head + content_h_ + pad, most);
    bounds.top = top;
    bounds.bottom = top + h;
    if (key_) {
        const std::vector<Stop> stops = KeyStops();
        const auto it = std::find(stops.begin(), stops.end(), *key_);
        if (it == stops.end()) {
            key_.reset();  // not onto whatever took its place: Enter would act on that unasked
        } else {
            key_ = *it;
            key_place_ = static_cast<size_t>(it - stops.begin());
        }
    }
    title_ = D2D1::RectF(bounds.left + pad, bounds.top + pad, bounds.right - pad, bounds.top + pad + Line(TypeRole::Title, s));
    body_ = D2D1::RectF(bounds.left, bounds.top + head, bounds.right, bounds.bottom - pad);
    scroll_y_ = std::clamp(scroll_y_, 0.0f, (std::max)(0.0f, content_h_ - (body_.bottom - body_.top)));
    Layout(t, s);
}

void NotificationsPanel::Layout(const Theme& t, float s) {
    const Sizes& z = t.size;
    const float pad = z.space_lg() * s;
    const float l = bounds.left + pad, r = bounds.right - pad;
    float y = body_.top - scroll_y_;
    y += Line(TypeRole::Caption, s) + z.space_sm() * s;
    if (now.empty()) y += z.control_xs() * s;
    const LayoutContext ctx{s, &t};
    for (size_t i = 0; i < now.size(); ++i) {
        if (i) y += z.space_sm() * s;
        const float h = NowItemHeight(t, s, i);
        // The buttons' row closes the card, right-aligned: the primary at the edge, the secondary before it.
        const float in = z.space_md() * s, row_h = z.control_sm() * s;
        const float by = y + h - in - row_h;
        float x = r - in;
        ButtonControl& b = now_primary_[i];
        if (b.visible) {
            const float bw = b.Measure({}, ctx).width;
            b.Arrange(D2D1::RectF(x - bw, by, x, by + row_h), ctx);
            x -= bw + z.space_sm() * s;
        } else {
            b.bounds = {};
        }
        b.focused = b.focus_visible = KeyOn(Part::NowPrimary, i);
        now_secondary_[i] = {};
        if (now[i].secondary != NowAction::None) {
            const float sw = TextWidth(t, NowActionLabel(now[i].secondary), TypeRole::Label, s) + 2 * z.space_md() * s;
            now_secondary_[i] = D2D1::RectF(x - sw, by, x, by + row_h);
        }
        y += h;
    }
    y += z.space_xl() * s;
    clear_ = {};
    if (!earlier.empty()) {
        const float cw = TextWidth(t, Tr(L"Clear"), TypeRole::Caption, s);
        clear_ = D2D1::RectF(r - cw, y, r, y + Line(TypeRole::Caption, s));
    }
    y += Line(TypeRole::Caption, s) + z.space_xs() * s;
    rows_.clear();
    const float inset = z.space_sm() * s;  // the hover fill reaches past the text
    const float lane = z.space_lg() * s;   // the tone dot's column
    for (size_t i = 0; i < earlier.size(); ++i) {
        const EarlierItem& e = earlier[i];
        const Measured& m = earlier_m_[i];
        RowBoxes b;
        const float h = EarlierRowHeight(t, s, i);
        b.row = D2D1::RectF(l - inset, y, r + inset, y + h);
        const float x = l + lane;
        float ty = y + z.space_sm() * s;
        const float xs = z.control_xs() * s;
        b.dismiss = D2D1::RectF(r + inset - z.space_xs() * s - xs, ty + (Line(TypeRole::Label, s) - xs) * 0.5f,
                                r + inset - z.space_xs() * s, ty + (Line(TypeRole::Label, s) + xs) * 0.5f);
        ty += m.title;
        if (m.detail > 0) ty += z.space_xxs() * s + m.detail;
        if (e.action != NoticeAction::None) {
            ty += z.space_xs() * s;
            const float aw = TextWidth(t, NoticeActionLabel(e.action), TypeRole::Label, s) + z.space_md() * s;
            b.action = D2D1::RectF(x, ty, x + aw, ty + Line(TypeRole::Label, s));
        }
        rows_.push_back(b);
        y += h;
    }
}

// --- Drawing ----------------------------------------------------------------------------------

void NotificationsPanel::Draw(Canvas& canvas, const Theme& t, float s) {
    ID2D1DeviceContext* const dc = canvas.native();
    if (!visible) return;
    if (theme_ != &t || s_ != s) Relayout(t, s);
    else Layout(t, s);
    const Sizes& z = t.size;
    const ColorRoles& c = t.color;
    DrawSurface(canvas, t, s);
    const Paint p{&canvas, t, s};
    p.Text(Tr(L"Notifications"), TypeRole::Title, title_, c.text);

    dc->PushAxisAlignedClip(body_, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    const float pad = z.space_lg() * s;
    const float l = bounds.left + pad, r = bounds.right - pad;
    float y = body_.top - scroll_y_;
    const float cap = Line(TypeRole::Caption, s), lab = Line(TypeRole::Label, s);

    p.Text(Heading(N_(L"Now")), TypeRole::Caption, D2D1::RectF(l, y, r, y + cap), c.text3);
    y += cap + z.space_sm() * s;
    if (now.empty()) {
        const float h = z.control_xs() * s, rad = h * 0.4f;
        p.Circle(l + rad, y + h * 0.5f, rad, Faded(c.success, 0.2f));
        p.Check(l + rad, y + h * 0.5f, c.success);
        p.Text(Tr(L"Nothing is affecting your clips"), TypeRole::Label,
               D2D1::RectF(l + 2 * rad + z.space_sm() * s, y, r, y + h), c.text, {TextAlign::Leading, false, true});
        y += h;
    }
    for (size_t i = 0; i < now.size(); ++i) {
        if (i) y += z.space_sm() * s;
        const NowItem& item = now[i];
        const Measured& m = now_m_[i];
        const float h = NowItemHeight(t, s, i);
        const D2D1_RECT_F card = D2D1::RectF(l, y, r, y + h);
        p.Fill(card, z.radius_card() * s, c.card);
        p.Stroke(card, z.radius_card() * s, c.line);
        const float in = z.space_md() * s, bar = 3 * s;
        const float text_h = m.title + (m.detail > 0 ? z.space_xxs() * s + m.detail : 0.0f);
        // The bar marks the text; the buttons' row sits under it, apart.
        p.Fill(D2D1::RectF(card.left + in, card.top + in, card.left + in + bar, card.top + in + text_h), bar * 0.5f,
               ToneColor(t, item.tone));
        const float tx = card.left + in + bar + z.space_md() * s, tr = card.right - in;
        float ty = card.top + in;
        p.Text(item.title, TypeRole::Label, D2D1::RectF(tx, ty, tr, ty + m.title), c.text, kWrapped);
        ty += m.title + z.space_xxs() * s;
        if (m.detail > 0) p.Text(item.detail, TypeRole::Body, D2D1::RectF(tx, ty, tr, ty + m.detail), c.text2, kWrapped);
        if (i < now_primary_.size()) now_primary_[i].Draw(canvas, t, s);
        if (i < now_secondary_.size() && item.secondary != NowAction::None) {
            const bool on = hovered_now_ == static_cast<int>(i) && hovered_part_ == Part::NowSecondary;
            p.Text(NowActionLabel(item.secondary), TypeRole::Label, now_secondary_[i], on ? c.text : c.text2,
                   {TextAlign::Center});
            if (KeyOn(Part::NowSecondary, i))
                p.Focus(now_secondary_[i], z.control_radius(now_secondary_[i].bottom - now_secondary_[i].top, s));
        }
        y += h;
    }
    y += z.space_xl() * s;

    p.Text(Heading(N_(L"Earlier")), TypeRole::Caption, D2D1::RectF(l, y, r, y + cap), c.text3);
    if (!earlier.empty())
        p.Text(Tr(L"Clear"), TypeRole::Caption, clear_, hovered_part_ == Part::Clear ? c.text : c.text2,
               {TextAlign::Trailing});
    if (KeyOn(Part::Clear, 0)) p.Focus(clear_, z.radius_inner() * s);
    y += cap + z.space_xs() * s;
    if (earlier.empty() && earlier_loaded) {
        p.Text(Tr(L"Nothing earlier"), TypeRole::Body, D2D1::RectF(l, y, r, y + z.control_sm() * s), c.text3,
               {TextAlign::Center});
    }
    const float lane = z.space_lg() * s;
    for (size_t i = 0; i < earlier.size() && i < rows_.size(); ++i) {
        const EarlierItem& e = earlier[i];
        const Measured& m = earlier_m_[i];
        const RowBoxes& b = rows_[i];
        const bool hot = static_cast<int>(i) == hovered_row_;
        if (hot) p.Fill(b.row, z.radius_control() * s, c.HoverLayer());
        float ty = b.row.top + z.space_sm() * s;
        p.Circle(l + z.space_xs() * s, ty + lab * 0.5f, 3.5f * s, ToneColor(t, e.tone));
        const float x = l + lane;
        const float title_r = r - TitleReserve(t, s, e);  // the same width it was measured at
        const bool key_x = KeyOn(Part::Dismiss, i);
        if (hot || key_x) {
            const bool on = key_x || hovered_part_ == Part::Dismiss;
            if (on) p.Fill(b.dismiss, t.size.control_radius(b.dismiss.bottom - b.dismiss.top, s), c.HoverLayer());
            const float cx = (b.dismiss.left + b.dismiss.right) * 0.5f, cy = Cy(b.dismiss), u = z.glyph() * 0.35f * s;
            const D2D1_COLOR_F ink = on ? c.text : c.text2;
            p.Line(cx - u, cy - u, cx + u, cy + u, ink);
            p.Line(cx - u, cy + u, cx + u, cy - u, ink);
            if (key_x) p.Focus(b.dismiss, z.control_radius(b.dismiss.bottom - b.dismiss.top, s));
        } else {
            const float ww = TextWidth(t, e.when, TypeRole::Caption, s);
            p.Text(e.when, TypeRole::Caption, D2D1::RectF(r - ww - 1, ty, r, ty + lab), c.text3, {TextAlign::Trailing});
        }
        p.Text(e.title, TypeRole::Label, D2D1::RectF(x, ty, title_r, ty + m.title), c.text, kWrapped);
        ty += m.title;
        if (m.detail > 0) {
            ty += z.space_xxs() * s;
            p.Text(e.detail, TypeRole::Body, D2D1::RectF(x, ty, r, ty + m.detail), c.text2, kWrapped);
        }
        if (e.action != NoticeAction::None) {
            const bool on = hot && hovered_part_ == Part::Action;
            const D2D1_COLOR_F ink = on ? c.accent_text : c.text;
            const std::wstring label = NoticeActionLabel(e.action);
            const float lw = TextWidth(t, label, TypeRole::Label, s);
            p.Text(label, TypeRole::Label, D2D1::RectF(b.action.left, b.action.top, b.action.left + lw + 1, b.action.bottom), ink);
            RightChevron(p, b.action.left + lw + z.space_sm() * s, Cy(b.action), ink);
            if (KeyOn(Part::Action, i)) p.Focus(b.action, z.radius_inner() * s);
        }
    }
    dc->PopAxisAlignedClip();
    p.ScrollThumb(bounds.right - z.space_xs() * s, body_.top, body_.bottom - body_.top, content_h_, scroll_y_);
}

// --- Input ------------------------------------------------------------------------------------

int NotificationsPanel::RowAt(D2D1_POINT_2F pt) const {
    if (!InBody(pt)) return -1;
    for (size_t i = 0; i < rows_.size(); ++i)
        if (PointIn(rows_[i].row, pt)) return static_cast<int>(i);
    return -1;
}

int NotificationsPanel::NowButtonAt(D2D1_POINT_2F pt, Part* part) const {
    if (!InBody(pt)) return -1;
    for (size_t i = 0; i < now_primary_.size() && i < now_secondary_.size(); ++i) {
        if (now_primary_[i].visible && PointIn(now_primary_[i].bounds, pt)) {
            *part = Part::NowPrimary;
            return static_cast<int>(i);
        }
        if (PointIn(now_secondary_[i], pt)) {
            *part = Part::NowSecondary;
            return static_cast<int>(i);
        }
    }
    return -1;
}

CursorKind NotificationsPanel::CursorAt(D2D1_POINT_2F pt) const {
    if (InBody(pt) && PointIn(clear_, pt)) return CursorKind::Hand;
    Part now_part = Part::None;
    if (NowButtonAt(pt, &now_part) >= 0) return CursorKind::Hand;
    const int row = RowAt(pt);
    if (row < 0) return CursorKind::Arrow;
    const RowBoxes& b = rows_[row];
    return PointIn(b.action, pt) || PointIn(b.dismiss, pt) ? CursorKind::Hand : CursorKind::Arrow;
}

bool NotificationsPanel::OnMouseMove(D2D1_POINT_2F pt) {
    const int row = RowAt(pt);
    Part part = Part::None;
    const int now_i = NowButtonAt(pt, &part);
    if (now_i < 0) {
        if (InBody(pt) && PointIn(clear_, pt)) part = Part::Clear;
        else if (row >= 0 && PointIn(rows_[row].dismiss, pt)) part = Part::Dismiss;
        else if (row >= 0 && PointIn(rows_[row].action, pt)) part = Part::Action;
    }
    for (size_t i = 0; i < now_primary_.size(); ++i)
        now_primary_[i].hovered = static_cast<int>(i) == now_i && part == Part::NowPrimary;
    if (row == hovered_row_ && now_i == hovered_now_ && part == hovered_part_) return false;
    hovered_row_ = row;
    hovered_now_ = now_i;
    hovered_part_ = part;
    return true;
}

bool NotificationsPanel::OnMouseDown(D2D1_POINT_2F pt) {
    if (!PointIn(bounds, pt)) {
        Close();
        return true;
    }
    key_.reset();
    key_place_.reset();
    OnMouseMove(pt);
    const bool on_now = hovered_part_ == Part::NowPrimary || hovered_part_ == Part::NowSecondary;
    const bool dismiss = hovered_part_ == Part::Dismiss;
    Activate(hovered_part_, on_now ? hovered_now_ : hovered_row_);
    if (dismiss) OnMouseMove(pt);  // the row now under the mouse lights
    return true;
}

void NotificationsPanel::Activate(Part part, int index) {
    if (part == Part::Clear) {
        earlier.clear();
        hovered_row_ = -1;
        hovered_part_ = Part::None;
        if (theme_) Relayout(*theme_, s_);
        if (on_clear) on_clear();
        return;
    }
    const auto within = [index](size_t n) { return index >= 0 && index < static_cast<int>(n); };
    if (part == Part::NowPrimary || part == Part::NowSecondary) {
        if (!within(now.size())) return;
        const NowAction action = part == Part::NowPrimary ? now[index].primary : now[index].secondary;
        Close();
        if (on_now_action) on_now_action(action);
    } else if (part == Part::Dismiss && within(earlier.size())) {
        const uint64_t gone = earlier[index].id;
        earlier.erase(earlier.begin() + index);
        if (theme_) Relayout(*theme_, s_);
        if (on_dismiss) on_dismiss(gone);
    } else if (part == Part::Action && within(earlier.size())) {
        const EarlierItem item = earlier[index];
        Close();
        if (on_action) on_action(item);
    }
}

std::vector<NotificationsPanel::Stop> NotificationsPanel::KeyStops() const {
    std::vector<Stop> stops;
    for (size_t i = 0; i < now.size(); ++i) {
        const int at = static_cast<int>(i);
        // As they stand on the card, left to right.
        if (now[i].secondary != NowAction::None) stops.push_back({Part::NowSecondary, static_cast<uint64_t>(now[i].secondary), at});
        if (now[i].primary != NowAction::None) stops.push_back({Part::NowPrimary, static_cast<uint64_t>(now[i].primary), at});
    }
    if (!earlier.empty()) stops.push_back({Part::Clear, 0, 0});
    for (size_t i = 0; i < earlier.size(); ++i) {
        const int at = static_cast<int>(i);
        stops.push_back({Part::Dismiss, earlier[i].id, at});
        if (earlier[i].action != NoticeAction::None) stops.push_back({Part::Action, earlier[i].id, at});
    }
    return stops;
}

D2D1_RECT_F NotificationsPanel::StopRect(const Stop& stop) const {
    const size_t i = static_cast<size_t>(stop.index);
    switch (stop.part) {
        case Part::NowPrimary: return i < now_primary_.size() ? now_primary_[i].bounds : D2D1_RECT_F{};
        case Part::NowSecondary: return i < now_secondary_.size() ? now_secondary_[i] : D2D1_RECT_F{};
        case Part::Clear: return clear_;
        case Part::Action:
        case Part::Dismiss: return i < rows_.size() ? rows_[i].row : D2D1_RECT_F{};  // its words too
        case Part::None: break;
    }
    return {};
}

void NotificationsPanel::SetKey(const std::vector<Stop>& stops, size_t place) {
    key_ = stops[place];
    key_place_ = place;
    if (!theme_) return;
    const float room = theme_->size.space_sm() * s_, most = (std::max)(0.0f, content_h_ - (body_.bottom - body_.top));
    const D2D1_RECT_F r = StopRect(*key_);
    if (place == 0) scroll_y_ = 0;  // with the heading above it
    else if (r.top - room < body_.top) scroll_y_ -= body_.top - (r.top - room);
    else if (r.bottom + room > body_.bottom) scroll_y_ += r.bottom + room - body_.bottom;
    scroll_y_ = std::clamp(scroll_y_, 0.0f, most);
    Layout(*theme_, s_);
    // The rows moved under a mouse that didn't.
    hovered_row_ = hovered_now_ = -1;
    hovered_part_ = Part::None;
    for (auto& b : now_primary_) b.hovered = false;
}

void NotificationsPanel::MoveKey(bool back) {
    const std::vector<Stop> stops = KeyStops();
    if (stops.empty()) return;
    const size_t n = stops.size();
    size_t to = back ? n - 1 : 0;
    if (key_place_) {
        const size_t at = (std::min)(*key_place_, n);
        if (back) to = at ? at - 1 : n - 1;
        else to = (key_ ? at + 1 : at) % n;
    }
    SetKey(stops, to);
}

std::wstring NotificationsPanel::KeyForTest() const {
    if (!key_) return {};
    static constexpr const wchar_t* kNames[] = {L"none", L"action", L"dismiss", L"clear", L"now", L"now2"};
    return std::wstring(kNames[static_cast<int>(key_->part)]) + L" " + std::to_wstring(key_->id);
}

bool NotificationsPanel::OnKeyDown(UINT vk) {
    if (vk == VK_ESCAPE) {
        Close();
    } else if (vk == VK_TAB) {
        if (const UINT mods = HeldMods(); !(mods & MOD_CONTROL)) MoveKey(mods & MOD_SHIFT);
    } else if ((vk == VK_SPACE || vk == VK_RETURN) && key_) {
        const Stop on = *key_;
        // The wheel or a new entry took it out of view: show it first, never act on it unseen.
        const size_t row = static_cast<size_t>(on.index);
        const D2D1_RECT_F r = on.part == Part::Dismiss && row < rows_.size()  ? rows_[row].dismiss
                              : on.part == Part::Action && row < rows_.size() ? rows_[row].action
                                                                              : StopRect(on);
        if (r.top < body_.top || r.bottom > body_.bottom) {
            const float was = scroll_y_;
            SetKey(KeyStops(), *key_place_);
            if (scroll_y_ != was) return true;
        }
        Activate(on.part, on.index);
        if (on.part == Part::Dismiss && !earlier.empty()) {  // on to the entry that took its place, or the last
            const uint64_t next = earlier[(std::min)(static_cast<size_t>(on.index), earlier.size() - 1)].id;
            const std::vector<Stop> stops = KeyStops();
            const auto it = std::find(stops.begin(), stops.end(), Stop{Part::Dismiss, next});
            if (it != stops.end()) SetKey(stops, static_cast<size_t>(it - stops.begin()));
        }
    }
    return true;
}

void NotificationsPanel::OnMouseWheel(float delta) {
    const float most = (std::max)(0.0f, content_h_ - (body_.bottom - body_.top));
    scroll_y_ = std::clamp(scroll_y_ - delta * Line(TypeRole::Body, s_) * 3.0f, 0.0f, most);
    if (theme_) Layout(*theme_, s_);  // a key before the next draw goes by where things are
    hovered_row_ = hovered_now_ = -1;
    hovered_part_ = Part::None;
    for (auto& b : now_primary_) b.hovered = false;
}

}  // namespace ombra_ui
