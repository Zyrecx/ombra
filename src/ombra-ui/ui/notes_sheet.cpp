#include "ombra-ui/ui/notes_sheet.h"

#include "ombra-ui/ui/draw_probe.h"
#include "ombra-ui/ui/paint.h"
#include "ombra/util.h"

#include <algorithm>
#include <cmath>

namespace ombra_ui {

using namespace paint;

namespace {

// `code`, **bold**, __bold__ and [words](link) as plain words.
std::string PlainInline(const std::string& s) {
    std::string out;
    for (size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        if (c == '`') continue;
        if ((c == '*' || c == '_') && i + 1 < s.size() && s[i + 1] == c) {
            ++i;
            continue;
        }
        if (c == '[') {
            const size_t close = s.find("](", i);
            const size_t end = close == std::string::npos ? close : s.find(')', close);
            if (end != std::string::npos && s.find('\n', i) > end) {
                out += s.substr(i + 1, close - i - 1);
                i = end;
                continue;
            }
        }
        out.push_back(c);
    }
    return out;
}

std::string Trim(const std::string& s) {
    const size_t a = s.find_first_not_of(" \t");
    if (a == std::string::npos) return {};
    return s.substr(a, s.find_last_not_of(" \t") - a + 1);
}

}  // namespace

std::vector<NoteBlock> ParseReleaseNotes(const std::string& markdown) {
    std::vector<NoteBlock> out;
    std::string cur;
    NoteBlock::Kind kind = NoteBlock::Kind::Text;
    bool open = false;
    const auto flush = [&] {
        if (open && !Trim(cur).empty()) out.push_back({kind, ombra::WideFromUtf8(PlainInline(Trim(cur)))});
        cur.clear();
        open = false;
    };
    size_t pos = 0;
    while (pos <= markdown.size()) {
        size_t nl = markdown.find('\n', pos);
        if (nl == std::string::npos) nl = markdown.size();
        std::string line = markdown.substr(pos, nl - pos);
        pos = nl + 1;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const std::string t = Trim(line);
        const bool indented = !line.empty() && (line[0] == ' ' || line[0] == '\t');
        if (t.empty()) {
            flush();
        } else if (t[0] == '#' && !(open && indented) &&
                   (t.find_first_not_of('#') == std::string::npos || t[t.find_first_not_of('#')] == ' ')) {
            // "### Fixed", not "#123 fixed the crash" or a wrapped bullet line starting with '#'.
            flush();
            const size_t text_at = t.find_first_not_of('#');
            const std::string words = text_at == std::string::npos ? std::string() : PlainInline(Trim(t.substr(text_at)));
            if (!words.empty()) out.push_back({NoteBlock::Kind::Heading, ombra::WideFromUtf8(words)});
        } else if (!indented && t.size() > 1 && (t[0] == '-' || t[0] == '*') && t[1] == ' ') {
            flush();
            kind = NoteBlock::Kind::Bullet;
            cur = t.substr(2);
            open = true;
        } else if (open) {
            cur += ' ' + t;  // a wrapped line of the bullet or paragraph above
        } else {
            kind = NoteBlock::Kind::Text;
            cur = t;
            open = true;
        }
        if (nl == markdown.size()) break;
    }
    flush();
    return out;
}

float NotesSheet::Flow(Canvas* canvas, const Theme& t, float s, float x, float top, float w) const {
    const Paint p{canvas, t, s};
    const ColorRoles& c = t.color;
    const Sizes& z = t.size;
    const TextOpts wrap{TextAlign::Leading, true, false, false};
    const float label = LineHeight(TypeRole::Label) * s, cap = LineHeight(TypeRole::Caption) * s;
    const float body_line = LineHeight(TypeRole::Body) * s, bullet_in = z.space_md() * s;
    float y = top;
    for (size_t i = 0; i < sections.size(); ++i) {
        const Section& sec = sections[i];
        if (i > 0) y += z.space_lg() * s;
        if (canvas) p.Text(sec.heading, TypeRole::Label, D2D1::RectF(x, y, x + w, y + label), c.text, {TextAlign::Leading, false, true});
        y += label + z.space_xs() * s;
        for (size_t b = 0; b < sec.blocks.size(); ++b) {
            const NoteBlock& blk = sec.blocks[b];
            if (blk.kind == NoteBlock::Kind::Heading) {
                if (b > 0) y += z.space_xs() * s;
                if (canvas) p.Text(blk.text, TypeRole::Caption, D2D1::RectF(x, y, x + w, y + cap), c.text3, {TextAlign::Leading, false, true});
                y += cap + z.space_xxs() * s;
                continue;
            }
            const float in = blk.kind == NoteBlock::Kind::Bullet ? bullet_in : 0.0f;
            const float h = std::ceil(t.MeasureText(t.Font(TypeRole::Body, wrap), blk.text, w - in).height);
            if (canvas) {
                if (in > 0) p.Circle(x + 4 * s, y + body_line * 0.5f, 2 * s, c.text2);
                p.Text(blk.text, TypeRole::Body, D2D1::RectF(x + in, y, x + w, y + h + 1), c.text2, wrap);
            }
            y += h + z.space_xs() * s;
        }
    }
    if (!after.empty()) {
        y += z.space_sm() * s;
        const float h = std::ceil(t.MeasureText(t.Font(TypeRole::Caption, wrap), after, w).height);
        if (canvas) p.Text(after, TypeRole::Caption, D2D1::RectF(x, y, x + w, y + h + 1), c.text3, wrap);
        y += h;
    }
    return y - top;
}

// As ModalDialog, wider, with the notes between the title and the buttons. The card grows with
// them up to the window less a margin; past that the notes scroll and the rest stays put.
void NotesSheet::Draw(Canvas& canvas, const Theme& t, float s) {
    ID2D1DeviceContext* const dc = canvas.native();
    if (!visible) return;
    const Paint p{&canvas, t, s};
    const ColorRoles& c = t.color;
    const Sizes& z = t.size;
    s_ = s;
    p.Fill(bounds, 0, D2D1::ColorF(0, 0, 0, 0.6f));
    if (g_draw_probe) g_draw_probe->Occlude(canvas.Origin(), bounds);

    const float margin = z.space_xl() * s, pad = z.card_padding() * 1.25f * s;
    const float view_w = bounds.right - bounds.left, view_h = bounds.bottom - bounds.top;
    const float card_w = (std::min)(560 * s, view_w - 2 * margin), text_w = card_w - 2 * pad;
    const float bar_room = z.space_md() * s;  // the scroll thumb's lane, right of the text
    const float title_h = LineHeight(TypeRole::Title) * s, cap = LineHeight(TypeRole::Caption) * s;
    const LayoutContext ctx{s, &t};
    PrepareButtons();
    if (confirm_secondary) confirm_.kind = ButtonControl::Kind::Secondary;
    const D2D1_SIZE_F cm = confirm_.Measure({}, ctx), xm = cancel_.Measure({}, ctx);
    const float head_h = title_h + (subtitle.empty() ? 0.0f : cap) + z.space_md() * s;
    const float foot_h = z.space_md() * s + 1 * s + z.space_md() * s + cm.height;
    content_h_ = Flow(nullptr, t, s, 0, 0, text_w - bar_room);
    const float room = view_h - 2 * margin - 2 * pad - head_h - foot_h;
    const float body_h = (std::max)(0.0f, (std::min)(content_h_, room));
    const float card_h = 2 * pad + head_h + body_h + foot_h;
    const float cx = (bounds.left + bounds.right) / 2, cy = Cy(bounds);
    const auto card = D2D1::RectF(std::round(cx - card_w / 2), std::round(cy - card_h / 2), std::round(cx + card_w / 2),
                                  std::round(cy + card_h / 2));
    const float rad = z.radius_card() * s;
    shadow_.Draw(canvas, t, s, card, rad);
    p.Fill(card, rad, c.card);
    p.CardEdge(card, rad);

    const float left = card.left + pad, right = card.right - pad;
    float y = card.top + pad;
    p.Text(title, TypeRole::Title, D2D1::RectF(left, y, right, y + title_h), c.text, {TextAlign::Leading, false, true});
    y += title_h;
    if (!subtitle.empty()) {
        p.Text(subtitle, TypeRole::Caption, D2D1::RectF(left, y, right, y + cap), c.text2, {TextAlign::Leading, false, true});
        y += cap;
    }
    y += z.space_md() * s;

    view_ = D2D1::RectF(left, y, right, y + body_h);
    scroll_ = std::clamp(scroll_, 0.0f, MaxScroll());
    dc->PushAxisAlignedClip(view_, D2D1_ANTIALIAS_MODE_ALIASED);
    const size_t probe_first = g_draw_probe ? g_draw_probe->texts.size() : 0;
    Flow(&canvas, t, s, left, view_.top - scroll_, text_w - bar_room);
    if (g_draw_probe) g_draw_probe->ClipSince(probe_first, canvas.Origin(), view_);
    dc->PopAxisAlignedClip();
    const float bar_cx = right - bar_room * 0.5f + z.space_xs() * s;
    bar_.Place(bar_cx, view_.top, body_h, content_h_, z.control_xs() * s, bar_room * 0.5f);
    p.ScrollThumb(bar_cx, view_.top, body_h, content_h_, scroll_);
    y = view_.bottom + z.space_md() * s;
    p.Fill(D2D1::RectF(card.left, y, card.right, y + 1 * s), 0, c.line);
    y += 1 * s + z.space_md() * s;

    confirm_.Arrange(D2D1::RectF(right - cm.width, y, right, y + cm.height), ctx);
    const float xr = confirm_.bounds.left - z.space_sm() * s;
    cancel_.Arrange(cancel_.visible ? D2D1::RectF(xr - xm.width, y, xr, y + xm.height) : D2D1::RectF(0, 0, 0, 0), ctx);
    const float foot_r = (cancel_.visible ? cancel_.bounds.left : confirm_.bounds.left) - z.space_md() * s;
    if (!foot.empty() && foot_r > left) {
        const TextOpts wrap{TextAlign::Leading, true, false, true};
        p.Text(foot, TypeRole::Caption, D2D1::RectF(left, y - cap, foot_r, y + cm.height + cap), c.text2, wrap);
    }
    cancel_.Draw(canvas, t, s);
    confirm_.Draw(canvas, t, s);
}

bool NotesSheet::SetScroll(float y) {
    const float clamped = std::clamp(y, 0.0f, MaxScroll());
    if (clamped == scroll_) return false;
    scroll_ = clamped;
    return true;
}

CursorKind NotesSheet::CursorAt(D2D1_POINT_2F pt) const { return ModalDialog::CursorAt(pt); }

bool NotesSheet::OnMouseMove(D2D1_POINT_2F pt) {
    if (!visible) return false;
    float y = scroll_;
    if (bar_.Drag(pt, y)) {
        SetScroll(y);
        return true;
    }
    return ModalDialog::OnMouseMove(pt);
}

bool NotesSheet::OnMouseDown(D2D1_POINT_2F pt) {
    if (!visible) return false;
    float y = scroll_;
    if (bar_.Press(pt, y)) {
        SetScroll(y);
        return true;
    }
    return ModalDialog::OnMouseDown(pt);
}

bool NotesSheet::OnMouseUp(D2D1_POINT_2F pt) {
    bar_.Release();
    return ModalDialog::OnMouseUp(pt);
}

bool NotesSheet::OnKeyDown(UINT vk) {
    if (!visible) return false;
    const float page = (std::max)(0.0f, view_.bottom - view_.top - LineHeight(TypeRole::Body) * s_);
    switch (vk) {
        case VK_DOWN:  SetScroll(scroll_ + 40.0f * s_); return true;
        case VK_UP:    SetScroll(scroll_ - 40.0f * s_); return true;
        case VK_NEXT:  SetScroll(scroll_ + page); return true;
        case VK_PRIOR: SetScroll(scroll_ - page); return true;
        case VK_HOME:  SetScroll(0); return true;
        case VK_END:   SetScroll(MaxScroll()); return true;
        default:       return ModalDialog::OnKeyDown(vk);
    }
}

bool NotesSheet::OnWheel(D2D1_POINT_2F, float delta) {
    return visible && SetScroll(scroll_ - delta * 40.0f * s_);
}

}  // namespace ombra_ui
