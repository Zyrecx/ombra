// The open clip's sidebar, beside the video: what a save will contain (each track's level, the
// shape, the file size), the add-ons, and at its foot, always in view, the save itself.

#include "ombra-ui/clips_screen.h"

#include "ombra-ui/ui/draw_probe.h"
#include "ombra-ui/ui/paint.h"
#include "ombra/i18n.h"

#include <algorithm>
#include <cmath>

namespace ombra_ui {

using ombra::Tr;
using ombra::TrF;

namespace {
constexpr TextOpts kSideWrapped{TextAlign::Leading, /*wrap=*/true, /*trim=*/false, /*vcenter=*/false};
}  // namespace

float ClipsScreen::SidebarColumn(float width, const Theme& theme, float dpi_scale) const {
    if (selected_ < 0 || full_screen_) return 0.0f;
    const Sizes& z = theme.size;
    const float inner = width - 2.0f * z.card_padding() * dpi_scale;
    // Narrower where the panel can't grow for it (1080p at 200%): the video keeps most of it.
    return std::round((std::min)(300.0f * dpi_scale, inner * 0.3f) + z.space_md() * dpi_scale);
}

void ClipsScreen::InitSidebar() {
    shape_tiles_.options = {Tr(L"Original"), L"9:16", L"1:1", Tr(L"Free")};
    shape_tiles_.shapes = {16.0f / 9.0f, 9.0f / 16.0f, 1.0f, 0.0f};
    shape_tiles_.on_change = [this](int i) { SetShape(static_cast<ombra::CropShape>(i)); };
    size_tiles_.options = {Tr(L"Full quality"), L"Discord", Tr(L"Custom")};
    size_tiles_.on_change = [this](int i) {
        const SizeGoal was = size_goal_;
        size_goal_ = static_cast<SizeGoal>(i);
        if (JoinRefused(edit_)) size_goal_ = was;  // it would mix a track that can't be
        if (host_) host_->RequestRepaint();
    };
    size_mb_.min = 1;
    size_mb_.max = 2000;
    size_mb_.unit = Tr(L"MB");
    size_mb_.value = 50;
    size_mb_.on_change = [this](double v) {
        size_mb_.value = v;
        ombra::SizeChoice size = edits_.Size();
        size.mb = static_cast<uint32_t>(v);
        edits_.SetSize(size);
        if (host_) host_->RequestRepaint();
    };
    format_.options = {L"H.264", L"AV1"};
    format_.on_change = [this](int i) {
        ombra::SizeChoice size = edits_.Size();
        size.codec = i == 1 ? ombra::VideoCodec::AV1 : ombra::VideoCodec::H264;
        edits_.SetSize(size);
        if (host_) host_->RequestRepaint();
    };
    save_as_.options = {Tr(L"New clip"), Tr(L"Replace original")};
    save_as_.fill = true;
    save_as_.on_change = [this](int i) {
        save_as_.selected = i;
        if (host_) host_->RequestRepaint();
    };
    save_btn_.label = Tr(L"Save");
    save_btn_.kind = ButtonControl::Kind::Primary;
    save_btn_.on_click = [this] {
        if (save_as_.selected == 1) ReplaceOriginal();
        else SaveTrimmed(SaveMode::Copy);
    };
}

std::vector<Control*> ClipsScreen::SidebarControls() {
    std::vector<Control*> out;
    if (selected_ < 0 || addon_view_.right <= addon_view_.left) return out;
    for (const auto& r : audio_rows_) {
        out.push_back(&r->mute);
        out.push_back(&r->level);
    }
    for (Control* c : std::initializer_list<Control*>{&shape_tiles_, &size_tiles_, &size_mb_, &format_}) out.push_back(c);
    for (const auto& r : addon_rows_) {
        for (const auto& b : r->buttons) out.push_back(b.get());
        out.push_back(&r->cancel);
        out.push_back(&r->setting);
    }
    return out;
}

void ClipsScreen::SetShape(ombra::CropShape shape) {
    if (selected_ < 0 || !clip_w_ || !clip_h_ || drag_ != Drag::None) return;
    edit_.crop = ombra::CropFor(shape, clip_w_, clip_h_, edit_.crop);
    ApplyEdit();
    KeepEdit();
    if (host_) host_->RequestRepaint();
}

void ClipsScreen::SyncAudioRows() {
    while (audio_rows_.size() < track_names_.size()) {
        const size_t i = audio_rows_.size();
        auto row = std::make_unique<AudioRow>();
        row->mute.glyph = IconButtonControl::Glyph::Icon;
        row->mute.on_click = [this, i] {
            if (i >= edit_.tracks.size()) return;
            ombra::ClipEdit to = edit_;
            to.tracks[i] = !to.tracks[i];
            if (JoinRefused(to)) return;
            edit_ = std::move(to);
            ApplyEdit();
            KeepEdit();
            if (host_) host_->RequestRepaint();
        };
        SliderControl& l = row->level;
        l.min = 0;
        l.max = ombra::kMaxTrackGain * 100.0;
        l.step = 5;
        l.mark = 100;
        l.plain = true;
        l.live = true;  // heard while it moves; OnMouseUp keeps the edit, so a drag is one undo step
        l.on_change = [this, i](double v) {
            if (i >= edit_.tracks.size()) return;
            ombra::ClipEdit to = edit_;
            to.SetGain(i, static_cast<float>(v / 100.0));
            to.tracks[i] = true;  // moving a muted track's level is asking to hear it
            if (JoinRefused(to)) return;
            edit_ = std::move(to);
            ApplyEdit();
            if (host_) host_->RequestRepaint();
        };
        audio_rows_.push_back(std::move(row));
    }
    audio_rows_.resize(track_names_.size());
}

void ClipsScreen::SyncAddonRows() {
    const auto same = [&] {
        if (addon_rows_.size() != addon_actions_.size()) return false;
        for (size_t i = 0; i < addon_rows_.size(); ++i) {
            const AddonRow& r = *addon_rows_[i];
            const ClipAddonActions& a = addon_actions_[i];
            if (r.addon != a.addon || r.ids.size() != a.actions.size()) return false;
            for (size_t k = 0; k < r.ids.size(); ++k)
                if (r.ids[k] != a.actions[k].first) return false;
        }
        return true;
    };
    if (!same()) {
        addon_rows_.clear();
        for (const ClipAddonActions& a : addon_actions_) {
            auto row = std::make_unique<AddonRow>();
            row->addon = a.addon;
            for (const auto& [id, title] : a.actions) {
                row->ids.push_back(id);
                auto b = std::make_unique<ButtonControl>();
                b->trim = true;
                b->on_click = [this, addon = a.addon, id = id] {
                    for (const ClipAddonActions& x : addon_actions_)
                        if (x.addon == addon && CanStart(x)) {
                            StartAddonAction(addon, id, clips_[selected_].path);
                            break;
                        }
                    if (host_) host_->RequestRepaint();
                };
                row->buttons.push_back(std::move(b));
            }
            row->cancel.glyph = IconButtonControl::Glyph::Icon;
            row->cancel.icon = IconType::Close;
            row->cancel.tooltip = Tr(L"Cancel");
            row->cancel.on_click = [this, addon = a.addon] {
                if (selected_ < 0) return;
                for (const ClipAddonRun& r : runs_)
                    if (r.addon == addon && _wcsicmp(r.path.c_str(), clips_[selected_].path.c_str()) == 0) {
                        AskCancelRun(r);
                        return;
                    }
            };
            row->setting.label = AddonWhy("needs_setting");
            row->setting.on_click = [this, addon = a.addon] {
                const std::string id = addon;  // leaving closes the clip, and its rows may go with it
                if (host_ && selected_ >= 0) host_->OpenAddonSetting(id, clips_[selected_].path);
            };
            addon_rows_.push_back(std::move(row));
        }
    }
    const std::wstring& path = clips_[selected_].path;
    const ClipAddonRun* here = RunOn(path);
    for (size_t i = 0; i < addon_rows_.size(); ++i) {
        AddonRow& r = *addon_rows_[i];
        const ClipAddonActions& a = addon_actions_[i];
        r.name = a.name;
        r.usable = a.state == "ready" || a.state == "needs_setting";
        if (const auto image = AddonImage(a); image != r.picture.picture || r.picture.tint.a == 0.0f)
            r.picture = PictureBox(image, IconType::Puzzle, AddonTint(a.addon));
        const ClipAddonRun* run = nullptr;
        for (const ClipAddonRun& x : runs_)
            if (x.addon == a.addon && (!run || _wcsicmp(x.path.c_str(), path.c_str()) == 0)) run = &x;
        const bool mine = run && _wcsicmp(run->path.c_str(), path.c_str()) == 0;
        r.running = -1;
        r.fraction = -1;
        r.cancel.visible = mine;
        r.setting.visible = false;
        if (mine) {
            r.running = 0;
            for (size_t k = 0; k < r.ids.size(); ++k)
                if (r.ids[k] == run->action) r.running = static_cast<int>(k);
            r.fraction = run->fraction;
            r.cancel.enabled = !Cancelling(*run);
            r.note = !r.cancel.enabled ? std::wstring(Tr(L"Stopping…")) : run->text.empty() ? std::wstring(Tr(L"Running")) : run->text;
        } else if (IsStarting(a.addon)) {
            r.note = Tr(L"Starting…");
        } else if (const std::wstring why = AddonWhy(a.state); !why.empty()) {
            r.setting.visible = a.state == "needs_setting";
            r.note = r.setting.visible ? std::wstring() : why;
        } else if (run) {
            r.note = Tr(L"Working on another clip");
        } else if (here || export_.active || busy_) {
            r.note = Tr(L"The clip is in use");
        } else {
            r.note.clear();
        }
        r.failure.clear();
        r.failed = -1;
        for (const ClipAddonFailure& f : addon_failures_) {
            if (mine || IsStarting(a.addon) || f.addon != a.addon || _wcsicmp(f.path.c_str(), path.c_str()) != 0) continue;
            r.failure = !f.reason.empty() ? f.reason : std::wstring(Tr(L"Add-on failed")) + L"  ·  " + Tr(L"See the log");
            for (size_t k = 0; k < r.ids.size(); ++k)
                if (r.ids[k] == f.action) r.failed = static_cast<int>(k);
        }
        const bool can = CanStart(a), blocked = !AddonWhy(a.state).empty();
        for (size_t k = 0; k < r.buttons.size(); ++k) {
            r.buttons[k]->label = a.actions[k].second;
            r.buttons[k]->enabled = can;
            r.buttons[k]->visible = static_cast<int>(k) != r.running && !blocked;
        }
    }
}

// ---- layout --------------------------------------------------------------------------------

void ClipsScreen::LayoutSidebar(const D2D1_RECT_F& card, const LayoutContext& ctx) {
    SyncAudioRows();
    SyncAddonRows();
    const Theme& t = *ctx.theme;
    const Sizes& z = t.size;
    const float s = ctx.dpi_scale, ch = z.control() * s, xs = z.space_xs() * s, sm = z.space_sm() * s, md = z.space_md() * s;
    const float lb = LineHeight(TypeRole::Label) * s, cb = LineHeight(TypeRole::Caption) * s, bb = LineHeight(TypeRole::Body) * s;
    const float l = card.left + md, r = card.right - md, w = r - l;
    side_card_ = card;
    side_texts_.clear();
    side_lines_.clear();
    const auto measure = [&](Control& c) {
        return c.Measure(LayoutConstraints::Available(w), ctx);
    };

    // The foot: always in view, and as tall during a save as before it.
    const float foot_h = md + z.control_sm() * s + sm + bb + sm + ch + md;
    side_foot_ = D2D1::RectF(l, card.bottom - foot_h, r, card.bottom);
    {
        float y = side_foot_.top + md;
        save_as_.bounds = D2D1::RectF(l, y, r, y + z.control_sm() * s);
        y += z.control_sm() * s + sm;
        side_summary_ = D2D1::RectF(l, y, r, y + bb);
        y += bb + sm;
        const float half = (w - sm) * 0.5f;
        copy_btn_.bounds = D2D1::RectF(l, y, l + half, y + ch);
        save_btn_.bounds = D2D1::RectF(r - half, y, r, y + ch);
        const float cw = (std::min)(half, cancel_export_btn_.Measure(LayoutConstraints{}, ctx).width);
        cancel_export_btn_.bounds = D2D1::RectF(r - cw, y, r, y + ch);
    }

    addon_view_ = D2D1::RectF(card.left, card.top, card.right, side_foot_.top);
    const float view_h = addon_view_.bottom - addon_view_.top;
    const auto place = [&](float top) {
        float y = top + md;
        side_texts_.clear();
        side_lines_.clear();
        const auto text = [&](const std::wstring& str, TypeRole role, float h, SideText::Tone tone = SideText::Tone::Quiet) {
            side_texts_.push_back({str, D2D1::RectF(l, y, r, y + h), role, tone});
            y += h;
        };
        const auto divider = [&] {
            y += md;
            side_lines_.push_back(std::round(y));
            y += md;
        };
        if (!audio_rows_.empty()) {
            text(Tr(L"Audio"), TypeRole::Label, lb, SideText::Tone::Plain);
            y += xs;
            const float ih = z.control_sm() * s;
            for (size_t i = 0; i < audio_rows_.size(); ++i) {
                AudioRow& a = *audio_rows_[i];
                const bool on = i >= edit_.tracks.size() || edit_.tracks[i];
                const bool mic = track_names_[i].find(L"Mic") != std::wstring::npos;
                a.mute.icon = !on ? IconType::VolumeOff : mic ? IconType::Mic : IconType::Volume;
                a.mute.tooltip = on ? Tr(L"Leave this track out") : Tr(L"Include this track");
                a.mute.ring_inside = true;
                // The icon and the track's ends stand on the column's edges, their boxes past them.
                const float past = 7.0f * s;
                a.mute.bounds = D2D1::RectF(l - past, y, l - past + ih, y + ih);
                a.name = D2D1::RectF(l - past + ih + xs, y, r, y + ih);
                if (!a.level.pressed) a.level.value = std::round(edit_.Gain(i) * 100.0);
                a.level.bounds = D2D1::RectF(l - past, y + ih, r + past, y + 2 * ih);
                y += 2 * ih + (i + 1 < audio_rows_.size() ? xs : 0.0f);
            }
            divider();
        }
        text(Tr(L"Shape"), TypeRole::Label, lb, SideText::Tone::Plain);
        y += sm;
        shape_tiles_.selected = static_cast<int>(edit_.crop.shape);
        {
            const float h = measure(shape_tiles_).height;
            shape_tiles_.bounds = D2D1::RectF(l, y, r, y + h);
            y += h;
        }
        divider();
        text(Tr(L"File size"), TypeRole::Label, lb, SideText::Tone::Plain);
        y += sm;
        size_tiles_.selected = static_cast<int>(size_goal_);
        size_tiles_.lines = {SizeText(SizeGoal::Full), SizeText(SizeGoal::Discord), SizeText(SizeGoal::Custom)};
        {
            const float h = measure(size_tiles_).height;
            size_tiles_.bounds = D2D1::RectF(l, y, r, y + h);
            y += h + sm;
        }
        size_mb_.visible = size_goal_ == SizeGoal::Custom;
        format_.visible = size_goal_ != SizeGoal::Full && can_av1_;
        format_.selected = SizeCodec() == ombra::VideoCodec::AV1 ? 1 : 0;
        if (size_mb_.visible || format_.visible) {
            // The format keeps its place at the right, whichever size is chosen.
            const float mw = measure(size_mb_).width, fw = measure(format_).width;
            const bool stacked = size_mb_.visible && format_.visible && mw + sm + fw > w;
            if (size_mb_.visible) size_mb_.bounds = D2D1::RectF(l, y, l + (std::min)(w, mw), y + ch);
            else side_texts_.push_back({Tr(L"Format"), D2D1::RectF(l, y, r - fw - sm, y + ch), TypeRole::Body, SideText::Tone::Quiet});
            if (stacked) y += ch + sm;
            if (format_.visible) format_.bounds = D2D1::RectF(r - (std::min)(w, fw), y, r, y + ch);
            y += ch + sm;
        }
        if (SizeRefused()) text(Tr(L"The clip is too long for that size"), TypeRole::Caption, cb, SideText::Tone::Warning);
        else text(SizeDetail(), TypeRole::Caption, cb);
        if (!addon_rows_.empty()) {
            divider();
            text(Tr(L"Add-ons"), TypeRole::Label, lb, SideText::Tone::Plain);
            text(Tr(Edited() ? L"They use the saved clip, not your edits" : L"This clip stays as it is"), TypeRole::Caption, cb,
                 Edited() ? SideText::Tone::Warning : SideText::Tone::Quiet);
            y += md;
            for (const auto& row : addon_rows_) {
                row->head = D2D1::RectF(l, y, r, y + z.space_xl() * s);
                if (row->setting.visible) {  // its chevron on the column's edge, the box past it
                    const D2D1_SIZE_F link = measure(row->setting);
                    const float mid = (row->head.top + row->head.bottom) * 0.5f, end = r + sm;
                    row->setting.bounds = D2D1::RectF(end - link.width, std::round(mid - link.height * 0.5f), end, std::round(mid + link.height * 0.5f));
                }
                y = row->head.bottom;
                // Under the button that was pressed, where its progress was; under the name without one.
                const auto failure = [&] {
                    const float h = std::ceil(t.MeasureText(t.Font(TypeRole::Caption, kSideWrapped), row->failure, w).height);
                    y += xs;
                    side_texts_.push_back({row->failure, D2D1::RectF(l, y, r, y + h), TypeRole::Caption, SideText::Tone::Danger, true});
                    y += h;
                };
                const bool placed = row->failed >= 0 && row->buttons[static_cast<size_t>(row->failed)]->visible;
                if (!row->failure.empty() && !placed) failure();
                for (size_t k = 0; k < row->buttons.size(); ++k) {
                    ButtonControl& b = *row->buttons[k];
                    if (!b.visible && static_cast<int>(k) != row->running) continue;  // one that can't run has none
                    y += xs;
                    b.bounds = D2D1::RectF(l, y, r, y + ch);
                    const bool fits = t.MeasureText(t.Font(TypeRole::Label), b.label).width <= w - 2.0f * sm;
                    b.tooltip = fits ? std::wstring() : b.label;
                    if (static_cast<int>(k) == row->running) row->cancel.bounds = D2D1::RectF(r - ch, y, r, y + ch);
                    y += ch;
                    if (!row->failure.empty() && placed && static_cast<int>(k) == row->failed) {
                        failure();
                        if (k + 1 < row->buttons.size()) y += xs;  // nearer its own button than the next
                    }
                }
                y += md;
            }
            y -= md;
        }
        return y + md - top;
    };
    addon_content_h_ = place(0.0f);
    addon_scroll_ = std::clamp(addon_scroll_, 0.0f, (std::max)(0.0f, addon_content_h_ - view_h));
    place(std::round(addon_view_.top - addon_scroll_));
    addon_bar_.Place(card.right - md * 0.5f, addon_view_.top, view_h, addon_content_h_, md, md * 0.5f);
}

// ---- what a save comes to --------------------------------------------------------------------

std::wstring ClipsScreen::SizeText(SizeGoal goal) const {
    if (goal == SizeGoal::Discord) return TrF(L"{0} MB", {L"20"});
    if (goal == SizeGoal::Custom) return TrF(L"{0} MB", {ombra::FormatDecimal(size_mb_.value, 0)});
    return FormatClipBytes(FullBytes());
}

uint64_t ClipsScreen::FullBytes() const {
    const ClipEntry& c = clips_[selected_];
    if (c.duration_s <= 0.0) return c.bytes;
    double part = ombra::RangesLength(Kept()) / c.duration_s;
    if (edit_.crop.On() && clip_w_ && clip_h_) part *= double(edit_.crop.w) * edit_.crop.h / (double(clip_w_) * clip_h_);
    return static_cast<uint64_t>(c.bytes * std::clamp(part, 0.0, 1.0));
}

uint64_t ClipsScreen::MaxBytes(SizeGoal goal) const {
    // Discord takes 20 MiB from anyone; a megabyte is a million here, so it fits however it is counted.
    const uint64_t mb = goal == SizeGoal::Discord ? 20 : goal == SizeGoal::Custom ? static_cast<uint64_t>(std::llround(size_mb_.value)) : 0;
    return mb * 1000000;
}

ombra::VideoCodec ClipsScreen::SizeCodec() const {
    return can_av1_ && edits_.Size().codec.value_or(info_.codec) == ombra::VideoCodec::AV1 ? ombra::VideoCodec::AV1 : ombra::VideoCodec::H264;
}

ombra::SmallFilePlan ClipsScreen::SizePlan() const {
    const bool crop = edit_.crop.On();
    const bool audio = std::find(edit_.tracks.begin(), edit_.tracks.end(), true) != edit_.tracks.end();
    return ombra::PlanSmallClip(info_, crop ? edit_.crop.w : clip_w_, crop ? edit_.crop.h : clip_h_, ombra::RangesLength(Kept()), MaxBytes(),
                                SizeCodec(), audio);
}

void ClipsScreen::SetCanEncodeAv1(bool can) {
    if (can == can_av1_) return;
    can_av1_ = can;
    if (host_) host_->RequestRepaint();
}

std::wstring ClipsScreen::SizeDetail() const {
    if (!clip_w_ || !clip_h_) return {};
    uint32_t w = edit_.crop.On() ? edit_.crop.w : clip_w_, h = edit_.crop.On() ? edit_.crop.h : clip_h_;
    if (MaxBytes()) {
        const ombra::SmallFilePlan plan = SizePlan();
        w = plan.width;
        h = plan.height;
    }
    const std::wstring dims = std::to_wstring(w) + L"×" + std::to_wstring(h), fps = std::to_wstring(std::lround(fps_));
    if (MaxBytes() && std::count(edit_.tracks.begin(), edit_.tracks.end(), true) > 1)
        return TrF(L"{0}, {1} fps, audio as one track", {dims, fps});
    return TrF(L"{0}, {1} fps", {dims, fps});
}

// ---- drawing ---------------------------------------------------------------------------------

// A bar that fills, its label in on_accent over the fill and in text over the rest, so it reads
// across the edge. `fraction` < 0: not known.
static void DrawProgressBar(ID2D1DeviceContext* dc, const paint::Paint& p, const Theme& theme, const D2D1_RECT_F& bar, float radius,
                            double fraction, const std::wstring& label, float inset) {
    const ColorRoles& c = theme.color;
    const float x = bar.left + (bar.right - bar.left) * static_cast<float>(std::clamp(fraction, 0.0, 1.0));
    const D2D1_RECT_F text = D2D1::RectF(bar.left + inset, bar.top, bar.right - inset, bar.bottom);
    p.Fill(bar, radius, c.accent_soft);
    dc->PushAxisAlignedClip(D2D1::RectF(bar.left, bar.top, x, bar.bottom), D2D1_ANTIALIAS_MODE_ALIASED);
    p.Fill(bar, radius, c.accent);
    p.Text(label, TypeRole::Label, text, c.on_accent, {TextAlign::Center, false, inset > 0.0f});
    dc->PopAxisAlignedClip();
    dc->PushAxisAlignedClip(D2D1::RectF(x, bar.top, bar.right, bar.bottom), D2D1_ANTIALIAS_MODE_ALIASED);
    p.Text(label, TypeRole::Label, text, c.text, {TextAlign::Center, false, inset > 0.0f});
    dc->PopAxisAlignedClip();
}

void ClipsScreen::DrawSidebar(Canvas& canvas, const Theme& theme) {
    ID2D1DeviceContext* const dc = canvas.native();
    if (addon_view_.right <= addon_view_.left) return;
    const float s = s_;
    const paint::Paint p{&canvas, theme, s};
    const Sizes& z = theme.size;
    const ColorRoles& c = theme.color;
    const float sm = z.space_sm() * s;
    const TextOpts line{TextAlign::Leading, false, true};
    const float rad = z.radius_card() * s;
    p.Fill(side_card_, rad, c.card);
    p.Stroke(side_card_, rad, c.line);

    const bool exporting = export_.active, idle = !busy_ && !exporting, ready = PlayerReady();
    dc->PushAxisAlignedClip(addon_view_, D2D1_ANTIALIAS_MODE_ALIASED);
    const size_t probe_first = g_draw_probe ? g_draw_probe->texts.size() : 0;
    for (const SideText& t : side_texts_)
        p.Text(t.text, t.role, t.r,
               t.tone == SideText::Tone::Plain ? c.text : t.tone == SideText::Tone::Warning ? c.warning : t.tone == SideText::Tone::Danger ? c.danger : c.text3,
               t.wrap ? kSideWrapped : line);
    for (float y : side_lines_) p.Line(side_foot_.left, y, side_foot_.right, y, c.line, 1.0f);
    for (size_t i = 0; i < audio_rows_.size() && i < edit_.tracks.size(); ++i) {
        AudioRow& a = *audio_rows_[i];
        const bool on = edit_.tracks[i];
        a.mute.enabled = a.level.enabled = ready;
        a.mute.Draw(canvas, theme, s);
        const std::wstring value = on ? std::to_wstring(std::lround(a.level.value)) + L"%" : std::wstring(Tr(L"Off"));
        const float vw = p.TextW(value, TypeRole::Body);
        p.Text(Tr(track_names_[i]), TypeRole::Body, D2D1::RectF(a.name.left, a.name.top, a.name.right - vw - sm, a.name.bottom), on ? c.text : c.text3, line);
        p.Text(value, TypeRole::Body, D2D1::RectF(a.name.right - vw - 1.0f, a.name.top, a.name.right, a.name.bottom), on ? c.text2 : c.text3, {TextAlign::Trailing});
        a.level.Draw(canvas, theme, s);
    }
    shape_tiles_.enabled = ready && clip_w_ > 0;
    size_tiles_.enabled = size_mb_.enabled = format_.enabled = ready;
    for (Control* b : std::initializer_list<Control*>{&shape_tiles_, &size_tiles_, &size_mb_, &format_}) b->Draw(canvas, theme, s);
    for (const auto& r : addon_rows_) {
        const float box = std::round(z.app_icon_sm() * s), top = std::round(paint::Cy(r->head) - box * 0.5f);
        r->picture.Draw(canvas, theme, s, D2D1::RectF(r->head.left, top, r->head.left + box, top + box), c.card, r->usable ? 1.0f : 0.4f);
        const float x = r->head.left + box + sm;
        const D2D1_COLOR_F ink = r->usable ? c.text : c.text3;
        // The note keeps its width up to 60% of the line; the name trims.
        const float room = r->head.right - x;
        const float name_end = r->setting.visible ? r->setting.bounds.left : r->head.right;
        const float nw = r->note.empty() ? 0.0f : (std::min)(p.TextW(r->note, TypeRole::Caption) + 1.0f, room * 0.6f);
        p.Text(r->name, TypeRole::Label, D2D1::RectF(x, r->head.top, name_end - (nw > 0.0f ? nw + sm : 0.0f), r->head.bottom), ink, line);
        if (nw > 0.0f)
            p.Text(r->note, TypeRole::Caption, D2D1::RectF(r->head.right - nw, r->head.top, r->head.right, r->head.bottom), c.text3, {TextAlign::Trailing, false, true});
        r->setting.Draw(canvas, theme, s);
        for (size_t k = 0; k < r->buttons.size(); ++k) {
            ButtonControl& b = *r->buttons[k];
            if (static_cast<int>(k) != r->running) {
                b.Draw(canvas, theme, s);
                continue;
            }
            const D2D1_RECT_F bar = D2D1::RectF(b.bounds.left, b.bounds.top, r->cancel.bounds.left - z.space_xs() * s, b.bounds.bottom);
            std::wstring label = b.label;
            if (r->fraction >= 0) {
                const std::wstring pct = std::to_wstring(static_cast<int>(r->fraction * 100.0 + 0.5)) + L"%";
                label += L"  " + pct;
                if (p.TextW(label, TypeRole::Label) > bar.right - bar.left - 2.0f * sm) label = pct;
            }
            DrawProgressBar(dc, p, theme, bar, z.control_radius(bar.bottom - bar.top, s), r->fraction, label, sm);
            r->cancel.Draw(canvas, theme, s);
        }
    }
    dc->PopAxisAlignedClip();
    if (g_draw_probe) g_draw_probe->ClipSince(probe_first, canvas.Origin(), addon_view_);
    p.ScrollThumb(side_card_.right - z.space_md() * s * 0.5f, addon_view_.top + sm, addon_view_.bottom - addon_view_.top - 2.0f * sm,
                  addon_content_h_, addon_scroll_);

    // The foot.
    p.Line(side_card_.left, side_foot_.top, side_card_.right, side_foot_.top, c.line, 1.0f);
    const bool changed = SaveChanges();
    save_as_.enabled = idle;
    save_as_.Draw(canvas, theme, s);
    const std::wstring length = FormatClipLength(ombra::RangesLength(Kept()));
    // A clip well inside the limit already is saved at its own rate.
    uint64_t bytes = FullBytes();
    if (MaxBytes()) {
        const ombra::SmallFilePlan plan = SizePlan();
        bytes = static_cast<uint64_t>((plan.video_kbps + plan.audio_kbps) * ombra::RangesLength(Kept()) * 125.0);
    }
    const bool at_limit = MaxBytes() && bytes > MaxBytes() * 0.85;
    const std::wstring size = at_limit ? TrF(L"under {0}", {SizeText(size_goal_)})
                              : changed ? TrF(L"about {0}", {FormatClipBytes(bytes)}) : FormatClipBytes(bytes);
    const float split = side_summary_.right - p.TextW(size, TypeRole::Body) - 1.0f;
    p.Text(length, TypeRole::Body, D2D1::RectF(side_summary_.left, side_summary_.top, split - sm, side_summary_.bottom), c.text, line);
    p.Text(size, TypeRole::Body, D2D1::RectF(split, side_summary_.top, side_summary_.right, side_summary_.bottom), c.text2, {TextAlign::Trailing});
    save_btn_.visible = copy_btn_.visible = !exporting;
    save_btn_.enabled = idle && changed && !SizeRefused();
    copy_btn_.enabled = idle && !SizeRefused();
    cancel_export_btn_.visible = exporting;
    cancel_export_btn_.enabled = exporting && !export_.finishing;
    if (exporting) {
        // Save becomes a bar that fills as the frames are encoded.
        const D2D1_RECT_F& cancel = cancel_export_btn_.bounds;
        const D2D1_RECT_F bar = D2D1::RectF(side_foot_.left, cancel.top, cancel.left - sm, cancel.bottom);
        const uint32_t pct = export_.total ? export_.done * 100 / export_.total : 0;
        const bool another = selected_ < 0 || export_.src != clips_[selected_].path;
        const std::wstring what = another ? std::wstring(Tr(L"Working on another clip"))
                                : export_.finishing ? std::wstring(Tr(L"Finishing…"))
                                                    : TrF(export_.replace ? L"Replacing {0}%" : L"Saving {0}%", {std::to_wstring(pct)});
        DrawProgressBar(dc, p, theme, bar, z.control_radius(bar.bottom - bar.top, s), export_.total ? static_cast<double>(export_.done) / export_.total : 0.0, what, 0.0f);
    }
    for (Control* b : std::initializer_list<Control*>{&copy_btn_, &save_btn_, &cancel_export_btn_}) b->Draw(canvas, theme, s);
}

}  // namespace ombra_ui
