#include "ombra-ui/hud_screen.h"

#include "ombra-ui/toast_window.h"
#include "ombra-ui/ui/draw_probe.h"
#include "ombra-ui/ui/paint.h"
#include "ombra/config.h"
#include "ombra/hud_layout.h"
#include "ombra/i18n.h"
#include "ombra/log.h"
#include "ombra/panel_layout.h"
#include "ombra/util.h"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <utility>

namespace ombra_ui {

using ombra::JsonValue;
using ombra::Tr;
using ombra::TrC;
using ombra::TrF;
using paint::Paint;

namespace {

struct Spot {
    const char*    key;  // as ui.toast_position
    ToastSpot      spot;
    const wchar_t* name;
};
// By column, then row: kSpots[column * 2 + bottom].
constexpr Spot kSpots[] = {
    {"top_left", ToastSpot::TopLeft, N_(L"Top left")},         {"bottom_left", ToastSpot::BottomLeft, N_(L"Bottom left")},
    {"top_center", ToastSpot::TopCenter, N_(L"Top middle")},   {"bottom_center", ToastSpot::BottomCenter, N_(L"Bottom middle")},
    {"top_right", ToastSpot::TopRight, N_(L"Top right")},      {"bottom_right", ToastSpot::BottomRight, N_(L"Bottom right")},
};
int IndexOf(ToastSpot spot) {
    for (int i = 0; i < static_cast<int>(std::size(kSpots)); ++i)
        if (kSpots[i].spot == spot) return i;
    return 0;
}

// DIPs. The card's rows; FitCard adds up the same ones DrawCard draws.
constexpr float kCardW = 440, kCardPad = 20, kCardTop = 16, kHead = 56, kGameRow = 42, kFoot = 60;
constexpr float kNameRow = 26, kTabRow = 36, kRow = 35, kNote = 20, kListHead = 22, kListRow = 40, kGap = 12, kAfter = 6;
constexpr float kInner = kCardW - 2 * kCardPad;
constexpr int   kOptionRows = 6, kToastRows = 5, kListMax = 6;
constexpr float kSpotW = 200, kSpotH = 64, kDragStart = 4;

constexpr D2D1_POINT_2F kNowhere{-1.0e6f, -1.0e6f};

// The notification's keys that can be changed here.
constexpr const char* kToastKeys[] = {"ui.toast_position", "ui.toast_attach", "ui.toast_style", "ui.toast_details", "ui.toast_time_bar",
                                      "ui.toast_with_panel"};

float Width(const D2D1_RECT_F& r) { return r.right - r.left; }
float Height(const D2D1_RECT_F& r) { return r.bottom - r.top; }
RECT  Rounded(const D2D1_RECT_F& r) { return {std::lround(r.left), std::lround(r.top), std::lround(r.right), std::lround(r.bottom)}; }
bool  SameArea(const D2D1_RECT_F& a, const D2D1_RECT_F& b) {
    return a.left == b.left && a.top == b.top && a.right == b.right && a.bottom == b.bottom;
}
bool  Overlap(const D2D1_RECT_F& a, const D2D1_RECT_F& b) {
    return a.left < b.right && b.left < a.right && a.top < b.bottom && b.top < a.bottom;
}

std::string Str(const JsonValue& o, const char* key) {
    const JsonValue* v = o.Find(key);
    return v && v->type == JsonValue::Type::String ? v->str : std::string();
}

// A panel that has nothing to show yet: its add-on's name in a plain box.
JsonValue NameBox(const std::string& id, const std::string& name) {
    JsonValue text = JsonValue::MakeObject();
    text.Set("text", JsonValue::MakeStr(name));
    JsonValue children = JsonValue::MakeArray();
    children.arr.push_back(std::move(text));
    JsonValue layout = JsonValue::MakeObject();
    layout.Set("column", std::move(children));
    JsonValue panel = JsonValue::MakeObject();
    panel.Set("panel", JsonValue::MakeStr(id));
    panel.Set("layout", std::move(layout));
    return panel;
}

// An add-on hears of its settings when it next looks, which may take it a second or two.
constexpr int kLooks = 10;

}  // namespace

bool HudScreen::ReadContent(const JsonValue& entry, Panel& panel) {
    std::string      error;
    const JsonValue* holds  = entry.Find("panel");
    auto             parsed = holds ? ombra::ParsePanelLayout(*holds, error) : std::nullopt;
    if (parsed) {
        panel.panel = *holds;
    } else {
        panel.panel = NameBox(panel.id, Str(entry, "name"));
        parsed      = ombra::ParsePanelLayout(panel.panel, error);
    }
    if (!parsed) {
        ombra::Log::Warn("hud: %s/%s can't be arranged: %s", panel.addon.c_str(), panel.id.c_str(), error.c_str());
        return false;
    }
    const double card = parsed->background ? (parsed->background->rgba & 0xFF) / 255.0 : 1.0;
    panel.own_background = std::round(100 * parsed->opacity * card);
    panel.own_opacity    = std::round(100 * (std::max)(ombra::kHudContentOpacityMin, parsed->root.opacity));
    return true;
}

void HudScreen::TakeContent(const JsonValue& reply) {
    const JsonValue* list = reply.Find("panels");
    if (!list || list->type != JsonValue::Type::Array) return;
    bool changed = false;
    for (const JsonValue& entry : list->arr) {
        const auto it = std::find_if(panels_.begin(), panels_.end(), [&](const Panel& p) { return p.addon == Str(entry, "addon") && p.id == Str(entry, "id"); });
        if (it == panels_.end()) continue;
        Panel now = *it;
        now.dir   = ombra::WideFromUtf8(Str(entry, "folder"));
        if (!entry.Find("panel") || !ReadContent(entry, now) || (now.dir == it->dir && ombra::JsonEquals(now.panel, it->panel))) continue;
        *it     = std::move(now);
        changed = true;
    }
    if (changed) host_->RequestRepaint();
}

void HudScreen::OnStatusTick() {
    if (looks_left_ <= 0 || looking_ || drag_) return;  // a panel being dragged keeps its size
    looking_ = true;
    JsonValue req = JsonValue::MakeObject();
    req.Set("type", JsonValue::MakeStr("addon_panels"));
    host_->RequestAsync(std::move(req), 1000, [this, opened = opened_](std::optional<JsonValue> reply) {
        if (opened != opened_) return;
        looking_ = false;
        if (!reply || drag_) return;  // the next tick asks again
        --looks_left_;
        TakeContent(*reply);
    });
}

void HudScreen::LookAgain() {
    looks_left_ = kLooks;
    OnStatusTick();
}

bool HudScreen::Open(const JsonValue& reply, const JsonValue& config_reply, const JsonValue* addons_reply) {
    const JsonValue* list   = reply.Find("panels");
    const JsonValue* config = config_reply.Find("config");
    if (!list || list->type != JsonValue::Type::Array || !config || config->type != JsonValue::Type::Object) {
        ombra::Log::Warn("hud: the engine's answer has no %s", !list || list->type != JsonValue::Type::Array ? "panels" : "config");
        return false;
    }
    // The reply leaves it out until one was saved.
    const JsonValue  none   = JsonValue::MakeArray();
    const JsonValue* layout = config->Find("ui.hud_layout");
    if (!layout) layout = &none;
    // One this version can't read would be overwritten by Save.
    std::string error;
    if (!ombra::ValidateHudLayout(*layout, error)) {
        ombra::Log::Warn("hud: the saved layout can't be edited: %s", error.c_str());
        return false;
    }

    Close();
    looks_left_ = kLooks;  // settings may have been saved just before
    panels_.clear();
    std::vector<HudEdit::Name> names;
    for (const JsonValue& p : list->arr) {
        Panel panel;
        panel.addon = Str(p, "addon");
        panel.id    = Str(p, "id");
        panel.name  = ombra::WideFromUtf8(Str(p, "name"));
        panel.title = ombra::WideFromUtf8(Str(p, "title"));
        panel.dir   = ombra::WideFromUtf8(Str(p, "folder"));
        const JsonValue* desktop = p.Find("desktop");
        panel.desktop = desktop && desktop->type == JsonValue::Type::Bool && desktop->b;
        if (!ReadContent(p, panel)) continue;
        names.emplace_back(panel.addon, panel.id);
        panels_.push_back(std::move(panel));
    }
    const JsonValue* game = reply.Find("game");
    game_      = game ? Str(*game, "exe") : std::string();
    game_name_ = game ? ombra::WideFromUtf8(Str(*game, "name")) : std::wstring();
    if (game_name_.empty()) game_name_ = ombra::WideFromUtf8(game_);
    const JsonValue* window = game ? game->Find("window") : nullptr;
    game_window_ = window && window->type == JsonValue::Type::Number
                       ? reinterpret_cast<HWND>(static_cast<uintptr_t>(window->num)) : nullptr;
    target_ = Str(*config, "capture.target");
    const JsonValue defaults = ombra::SerializeConfigFlat(ombra::Config{});
    const auto      setting  = [&](const char* key) {
        const JsonValue *now = config->Find(key), *usual = defaults.Find(key);
        return now && now->type == usual->type ? *now : *usual;
    };
    toast_ = JsonValue::MakeObject();
    for (const char* key : kToastKeys) toast_.Set(key, setting(key));
    toast_saved_    = toast_;
    toast_on_       = setting("ui.toast_enabled").b;
    replay_seconds_ = setting("buffer.seconds");
    edit_           = HudEdit(ombra::ParseHudLayout(*layout), game_, std::move(names));

    std::vector<AddonView> addons;
    if (const JsonValue* all = addons_reply ? addons_reply->Find("addons") : nullptr; all && all->type == JsonValue::Type::Array) {
        for (const JsonValue& o : all->arr) {
            AddonView a;
            a.id = Str(o, "addon");
            ReadAddonSettings(o, a);
            addons.push_back(std::move(a));
        }
    } else {
        ombra::Log::Warn("hud: no list of add-ons, so their settings aren't offered");
    }
    const JsonValue* values = config->Find("addons");
    settings_ = AddonEdits(std::move(addons), values ? *values : JsonValue::MakeObject());
    return true;
}

void HudScreen::Close() {
    ++opened_;
    saving_ = leaving_ = false;
    looks_left_ = 0;
    looking_ = false;
    problem_.clear();
    drag_.reset();
    aimed_.reset();
    to_room_.reset();
    selected_.reset();
    focused_.reset();
    shown_.clear();
    no_room_.clear();
    sample_shown_ = floats_for_now_ = panel_in_spot_ = false;
    live_.clear();
    controls_.clear();
    card_ = view_ = {};
    settings_tab_ = false;
    bar_.Release();
}

ToastSpot HudScreen::SpotOf(const ombra::HudPanel& how) const {
    return how.spot.empty() ? DefaultSpot() : ParseToastSpot(how.spot);
}

HudScreen::Where HudScreen::WhereOf(const ombra::HudPanel& how) const {
    if (how.display.empty() || shows_.on.empty()) return {shows_.game, false};
    const int at = ombra::FindDisplay(shows_.on, how.display, how.display_alike);
    if (at < 0) return {shows_.game, true};
    for (size_t i = 0; i < shows_.sides.size(); ++i)
        if (shows_.sides[i].device == shows_.on[static_cast<size_t>(at)].device) return {i, false};
    return {shows_.game, false};  // on, but nothing could be put on it to arrange panels on
}

size_t HudScreen::SideAt(D2D1_POINT_2F pt) const {
    size_t nearest = 0;
    float  least   = FLT_MAX;
    for (size_t i = 0; i < shows_.sides.size(); ++i) {
        const D2D1_RECT_F& r    = shows_.sides[i].bounds;
        const float        away = std::hypot((std::max)({r.left - pt.x, 0.0f, pt.x - r.right + 1}),
                                             (std::max)({r.top - pt.y, 0.0f, pt.y - r.bottom + 1}));
        if (away < least) {
            least   = away;
            nearest = i;
        }
    }
    return nearest;
}

const ombra::ActiveDisplay* HudScreen::DisplayOf(size_t side) const {
    for (const ombra::ActiveDisplay& d : shows_.on)
        if (d.device == shows_.sides[side].device) return &d;
    return nullptr;
}

std::wstring HudScreen::DisplayLabel(size_t side) const {
    const auto name = [&](size_t i) {
        const ombra::ActiveDisplay* d = DisplayOf(i);
        return !d ? std::wstring() : !d->name.empty() ? ombra::WideFromUtf8(d->name) : d->internal ? Tr(L"Laptop screen") : std::wstring();
    };
    const auto before = [&](size_t a, size_t b) {
        const D2D1_RECT_F &l = shows_.sides[a].bounds, &r = shows_.sides[b].bounds;
        return l.left != r.left ? l.left < r.left : l.top < r.top;
    };
    const std::wstring own = name(side);
    size_t             same = 0, place = 1;  // among those of its name, left to right
    for (size_t i = 0; i < shows_.sides.size(); ++i) {
        if (name(i) != own) continue;
        ++same;
        if (before(i, side)) ++place;
    }
    if (own.empty()) return TrF(L"Display {0}", {std::to_wstring(place)});
    return same > 1 ? own + L" (" + std::to_wstring(place) + L")" : own;
}

void HudScreen::NameDisplay(ombra::HudPanel& how, size_t side) const {
    const ombra::ActiveDisplay* d = side == shows_.game ? nullptr : DisplayOf(side);
    how.display       = d ? d->id : std::string();
    how.display_alike = d && ombra::HasTwin(shows_.on, d->id);
    how.display_name  = d ? d->name : std::string();
}

// The named display, also when the game is on it by now: an open menu outlives a change of the displays.
void HudScreen::StayOn(ombra::HudPanel& how, const std::string& id) const {
    for (const ombra::ActiveDisplay& d : shows_.on) {
        if (d.id != id) continue;
        how.display       = d.id;
        how.display_alike = ombra::HasTwin(shows_.on, d.id);
        how.display_name  = d.name;
        return;
    }
}

// Where it is already it goes on as it is: a panel whose own display is off keeps it, moved to another spot.
void HudScreen::PutOn(HudEdit& edit, size_t panel, size_t side) const {
    if (WhereOf(edit.Get(panel)).side != side) edit.Change(panel, [&](ombra::HudPanel& how) { NameDisplay(how, side); });
}

std::vector<HudScreen::DisplayChoice> HudScreen::DisplayChoices(const ombra::HudPanel& how, int& selected) const {
    const Where at = WhereOf(how);
    if (shows_.on.empty() || (shows_.sides.size() < 2 && !at.missing)) return {};
    std::vector<size_t> sides;
    for (size_t i = 0; i < shows_.sides.size(); ++i) sides.push_back(i);
    std::sort(sides.begin(), sides.end(), [&](size_t a, size_t b) {
        const D2D1_RECT_F &l = shows_.sides[a].bounds, &r = shows_.sides[b].bounds;
        return l.left != r.left ? l.left < r.left : l.top < r.top;
    });
    std::vector<DisplayChoice> out;
    out.push_back({Tr(L"Game's display"), [this](ombra::HudPanel& h) { NameDisplay(h, shows_.game); }});
    selected = 0;
    for (size_t side : sides) {
        const ombra::ActiveDisplay* d = DisplayOf(side);
        const bool here = !how.display.empty() && !at.missing && at.side == side;
        if (here) selected = static_cast<int>(out.size());
        // The game's own only for a panel that stays there when the game moves.
        if (here || (d && side != shows_.game))
            out.push_back({DisplayLabel(side), here ? std::function<void(ombra::HudPanel&)>([](ombra::HudPanel&) {})
                                                    : [this, id = d->id](ombra::HudPanel& h) { StayOn(h, id); }});
    }
    if (at.missing) {
        selected = static_cast<int>(out.size());
        out.push_back({how.display_name.empty() ? Tr(L"Another display") : ombra::WideFromUtf8(how.display_name), [](ombra::HudPanel&) {}});
    }
    return out;
}

std::wstring HudScreen::MissingNote(const ombra::HudPanel& how) const {
    if (!WhereOf(how).missing) return {};
    return how.display_name.empty() ? Tr(L"Its display is off. Shown on the game's display for now.")
                                    : TrF(L"{0} is off. Shown on the game's display for now.",
                                          {ombra::WideFromUtf8(how.display_name)});
}

HudScreen::Edits HudScreen::Unsaved() const {
    Edits out;
    if (edit_.Dirty()) out.layout = edit_;
    out.settings      = settings_;
    out.toast         = ToastPatch();
    out.notifications = selected_ == kToast;
    out.dirty         = Dirty();
    return out;
}

void HudScreen::Resume(const Edits& edits) {
    if (edits.layout) edit_.Resume(*edits.layout);
    settings_.Resume(edits.settings);
    for (const auto& [key, value] : edits.toast.obj) toast_.Set(key, value);
    if (edits.notifications && toast_on_) Select(kToast);
}

bool HudScreen::Has(const std::string& addon) const {
    return std::any_of(panels_.begin(), panels_.end(), [&](const Panel& p) { return p.addon == addon; });
}

void HudScreen::SelectAddon(const std::string& addon) {
    for (const ombra::HudPlace& p : edit_.Places())
        if (!p.how.hidden && panels_[p.panel].addon == addon) return Select(p.panel);
    Select(std::nullopt);  // all hidden: the card lists them
}

std::string HudScreen::ToastText(const char* key) const { return Str(toast_, key); }

bool HudScreen::ToastFlag(const char* key) const {
    const JsonValue* v = toast_.Find(key);
    return v && v->type == JsonValue::Type::Bool && v->b;
}

JsonValue HudScreen::ToastPatch() const {
    JsonValue out = JsonValue::MakeObject();
    for (const auto& [key, value] : toast_.obj)
        if (const JsonValue* was = toast_saved_.Find(key); !was || !ombra::JsonEquals(*was, value)) out.Set(key, value);
    return out;
}

ToastSpot HudScreen::ToastSpotNow() const {
    if (Dragging() && drag_->panel == kToast && !drag_->spot.empty()) return ParseToastSpot(drag_->spot);
    return ParseToastSpot(ToastText("ui.toast_position"));
}

ToastCard HudScreen::SampleCard(ToastSpot spot, bool attached) const {
    ToastCard card = SampleToastCard([this](const char* key) { return std::string_view(key) == "buffer.seconds" ? &replay_seconds_ : toast_.Find(key); });
    card.spot      = spot;
    card.attached  = attached;
    card.ShareBrand(sample_);
    return card;
}

void HudScreen::PlaceSample() {
    sample_shown_ = toast_on_;
    if (!toast_on_) {
        floats_for_now_ = panel_in_spot_ = false;
        return;
    }
    // It comes up on the game's display.
    const HudDisplay& at = shows_.sides[shows_.game];
    const float       s  = at.scale;
    theme_->SetFontScale(s);
    std::vector<RECT> panels;
    for (const StackWindow& w : boards_[shows_.game].Windows()) panels.push_back(w.bounds);
    const ToastSpot  spot     = ToastSpotNow();
    const bool       attached = ToastText("ui.toast_attach") == "attached";
    const auto       size     = [&](bool at_edge) -> SIZE {
        return {static_cast<LONG>(std::ceil(ToastCard::Width(*theme_, s))),
                static_cast<LONG>(std::ceil(SampleCard(spot, at_edge).FitHeight(*theme_, s, true)))};
    };
    const auto among = [&](const std::vector<RECT>& past) {
        return StandToast(past, spot, attached, Rounded(at.area), Rounded(at.work), size, ToastCard::EdgeRadius(*theme_, s), s);
    };
    const ToastStand     stand = among(panels);
    const ToastPlacement usual = among({}).at;
    const RECT           place{usual.x, usual.y, usual.x + usual.w, usual.y + usual.h};
    panel_in_spot_  = std::any_of(panels.begin(), panels.end(), [&](const RECT& p) { return PanelInWay(place, p, s); });
    floats_for_now_ = attached && !stand.attached;
    sample_         = SampleCard(spot, stand.attached);
    const D2D1_RECT_F& c  = stand.at.card;
    const float        dx = static_cast<float>(stand.at.x), dy = static_cast<float>(stand.at.y);
    sample_.bounds = D2D1::RectF(dx + c.left, dy + c.top, dx + c.right, dy + c.bottom);
    theme_->SetFontScale(s_);
}

std::optional<D2D1_RECT_F> HudScreen::ToastRect() const {
    return sample_shown_ ? std::optional(sample_.Shape()) : std::nullopt;
}

std::vector<HudScreen::Shown> HudScreen::Arrange(const HudEdit& edit, std::optional<size_t> ghost, std::optional<size_t> without) {
    struct Side {
        ombra::PanelFeed    feed;
        std::vector<size_t> order;
    };
    std::vector<Side>            sides(shows_.sides.size());
    std::vector<ombra::HudPlace> places = edit.Places();
    // One whose own display is off comes last, so it can't move those that belong there.
    std::stable_partition(places.begin(), places.end(), [&](const ombra::HudPlace& p) { return !WhereOf(p.how).missing; });
    for (const ombra::HudPlace& place : places) {
        if (place.how.hidden || place.panel == without) continue;
        const Panel& p = panels_[place.panel];
        const bool   invisible = place.panel == ghost;
        Side&        side = sides[WhereOf(place.how).side];
        side.feed.panels.push_back({p.addon, p.id, p.dir, kSpots[IndexOf(SpotOf(place.how))].key, place.how.attached, place.how.in_clips,
                               p.panel, ombra::HudScale(place.how.size), invisible ? 0.0 : place.how.opacity,
                               invisible ? 0.0 : place.how.content_opacity});
        side.order.push_back(place.panel);
    }
    no_room_.clear();
    std::vector<Shown> out;
    for (size_t n = 0; n < sides.size(); ++n) {
        const std::vector<size_t>& order = sides[n].order;
        const HudDisplay&          at    = shows_.sides[n];
        PanelBoard&                board = boards_[n];
        theme_->SetFontScale(at.scale);
        board.Set(sides[n].feed);
        board.Place(*theme_, Rounded(at.area), at.scale);
        for (size_t i : board.NoRoom()) no_room_.push_back(order[i]);
        for (const StackWindow& w : board.Windows())
            for (const StackWindow::Item& i : w.items)
                out.push_back({order[i.panel], n,
                               D2D1::RectF(static_cast<float>(w.bounds.left + i.rect.left), static_cast<float>(w.bounds.top + i.rect.top),
                                           static_cast<float>(w.bounds.left + i.rect.right), static_cast<float>(w.bounds.top + i.rect.bottom)),
                               w.spot, w.attached});
    }
    theme_->SetFontScale(s_);
    return out;
}

// Where the dragged panel would land: on the display the pointer is on, the spot of the sixth it is in, before
// the first panel there whose middle is further from the edge. A notification stays on the game's.
void HudScreen::Aim() {
    Drag& d = *drag_;
    const bool toast = d.panel == kToast;
    if (!d.others) d.others = toast ? std::vector<Shown>() : Arrange(edit_, std::nullopt, d.panel);
    d.side = toast ? shows_.game : SideAt(mouse_);
    const D2D1_RECT_F& area = shows_.sides[d.side].area;
    const float fx = (mouse_.x - area.left) / (std::max)(1.0f, Width(area));
    const bool  bottom = mouse_.y > (area.top + area.bottom) * 0.5f;
    const Spot& spot = kSpots[(fx < 1.0f / 3 ? 0 : fx < 2.0f / 3 ? 1 : 2) * 2 + (bottom ? 1 : 0)];
    d.spot = spot.key;
    d.before.reset();
    for (const Shown& o : *d.others) {  // nearest the edge first
        const float middle = (o.rect.top + o.rect.bottom) * 0.5f;
        if (o.side != d.side || o.spot != spot.spot || (bottom ? mouse_.y <= middle : mouse_.y >= middle)) continue;
        // Those whose own display is off are last whatever the order says.
        if (!WhereOf(edit_.Get(o.panel)).missing) d.before = o.panel;
        break;
    }
}

std::optional<std::string> HudScreen::SpotWithRoom(size_t panel) {
    for (const Spot& spot : kSpots) {
        HudEdit edit = edit_;
        edit.Move(panel, spot.key, std::nullopt);
        const size_t before = no_room_.size();
        const auto   saved  = no_room_;
        Arrange(edit, std::nullopt, std::nullopt);
        const bool fits = std::find(no_room_.begin(), no_room_.end(), panel) == no_room_.end() && no_room_.size() < before;
        no_room_ = saved;
        if (fits) return spot.key;
    }
    return std::nullopt;
}

template <class T> T& HudScreen::Get(const std::string& name) {
    auto& slot = controls_[name];
    if (!slot) slot = std::make_shared<T>();
    return *static_cast<T*>(slot.get());
}

D2D1_RECT_F HudScreen::R(float x, float y, float w, float h) const {
    return D2D1::RectF(card_.left + x * cs_, card_.top + y * cs_, card_.left + (x + w) * cs_, card_.top + (y + h) * cs_);
}

float HudScreen::PutLeft(Control& c, float x, float cy) {
    const LayoutContext ctx{cs_, theme_};
    const D2D1_SIZE_F   m  = c.Measure(LayoutConstraints{}, ctx);
    const float         px = std::round(card_.left + x * cs_), py = std::round(card_.top + cy * cs_ - m.height * 0.5f);
    c.Arrange(D2D1::RectF(px, py, px + m.width, py + m.height), ctx);
    c.Draw(*canvas_, *theme_, cs_);
    live_.push_back(&c);
    return m.width / cs_;
}

float HudScreen::PutRight(Control& c, float right, float cy) {
    return PutLeft(c, right - c.Measure(LayoutConstraints{}, LayoutContext{cs_, theme_}).width / cs_, cy);
}

void HudScreen::Text(const std::wstring& text, TypeRole role, float x, float y, float w, float h, const D2D1_COLOR_F& colour) {
    Paint{canvas_, *theme_, cs_}.Text(text, role, R(x, y, w, h), colour);
}

void HudScreen::Divider(float y) {
    const D2D1_RECT_F r = R(kCardPad, y, kInner, 0);
    Paint{canvas_, *theme_, cs_}.Line(r.left, r.top, r.right, r.top, theme_->color.line, 1.0f);
}

ButtonControl& HudScreen::Button(const std::string& name, const std::wstring& label, ButtonControl::Kind kind, std::function<void()> fn) {
    auto& c    = Get<ButtonControl>(name);
    c.label    = label;
    c.kind     = kind;
    c.on_click = std::move(fn);
    return c;
}

// Outlines stand on the dimmed game in both themes, where a near-black accent would vanish.
D2D1_COLOR_F HudScreen::Mark() const {
    const D2D1_COLOR_F& a = theme_->color.accent;
    return 0.2126f * a.r + 0.7152f * a.g + 0.0722f * a.b < 0.1f ? theme_->color.on_scrim : a;
}

// An empty spot, or where the dragged panel would land.
void HudScreen::DrawSpot(const D2D1_RECT_F& r, float s, const std::wstring& name, bool target) {
    const Paint p{canvas_, *theme_, s};
    const float radius = theme_->size.radius_card() * s;
    const D2D1_COLOR_F c = target ? Mark() : theme_->color.on_scrim;
    p.Fill(r, radius, D2D1::ColorF(c.r, c.g, c.b, target ? 0.22f : 0.06f));
    if (target) {
        p.Stroke(r, radius, c, 2.0f);
    } else {
        Microsoft::WRL::ComPtr<ID2D1Factory> factory;
        dc_->GetFactory(&factory);
        Microsoft::WRL::ComPtr<ID2D1StrokeStyle> dash;
        const float dashes[] = {4.0f, 3.0f};
        factory->CreateStrokeStyle(D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_FLAT, D2D1_CAP_STYLE_FLAT, D2D1_CAP_STYLE_FLAT,
                                                               D2D1_LINE_JOIN_ROUND, 10.0f, D2D1_DASH_STYLE_CUSTOM),
                                   dashes, 2, &dash);
        dc_->DrawRoundedRectangle(D2D1::RoundedRect(r, radius, radius), p.B(D2D1::ColorF(c.r, c.g, c.b, 0.55f)).Get(), 1.25f * s,
                                  dash.Get());
    }
    // On its own dark chip: the game shows through the spot.
    const float cx = (r.left + r.right) * 0.5f, cy = (r.top + r.bottom) * 0.5f;
    const float half = p.TextW(name, TypeRole::Caption) * 0.5f + 8 * s, h = 11 * s;
    const D2D1_RECT_F chip = D2D1::RectF(cx - half, cy - h, cx + half, cy + h);
    p.Fill(chip, h, D2D1::ColorF(0, 0, 0, 0.72f));
    p.Text(name, TypeRole::Caption, chip, theme_->color.on_scrim, {TextAlign::Center});
}

void HudScreen::Draw(Canvas& canvas, Theme& theme, const D2D1_RECT_F& area, const D2D1_RECT_F& work, float s) {
    const D2D1_RECT_F all = D2D1::RectF((std::min)(area.left, work.left), (std::min)(area.top, work.top),
                                        (std::max)(area.right, work.right), (std::max)(area.bottom, work.bottom));
    Draw(canvas, theme, {{{std::string(), all, area, work, s}}, 0, {}});
}

void HudScreen::Draw(Canvas& canvas, Theme& theme, HudDisplays displays) {
    ID2D1DeviceContext* const dc = canvas.native();
    if (displays.sides.empty()) return;
    if (displays.game >= displays.sides.size()) displays.game = 0;
    // One went or came: what a drag knows about the others is about places that are gone.
    const auto same = [](const HudDisplay& a, const HudDisplay& b) {
        return a.device == b.device && a.scale == b.scale && SameArea(a.area, b.area);
    };
    if (drag_ && !std::equal(displays.sides.begin(), displays.sides.end(), shows_.sides.begin(), shows_.sides.end(), same)) drag_->others.reset();
    canvas_ = &canvas;
    dc_    = dc;
    theme_ = &theme;
    shows_ = std::move(displays);
    area_  = shows_.sides[0].area;
    s_     = shows_.sides[0].scale;
    std::erase_if(boards_, [&](const auto& b) { return b.first >= shows_.sides.size(); });
    live_.clear();
    view_          = {};
    in_view_first_ = in_view_end_ = 0;
    const D2D1_RECT_F last_card = std::exchange(card_, {});

    const bool moving = Dragging(), moving_toast = moving && drag_->panel == kToast;
    std::optional<HudEdit> preview;
    if (moving) Aim();
    if (moving && !moving_toast) {
        preview = edit_;
        preview->Move(drag_->panel, drag_->spot, drag_->before);
        PutOn(*preview, drag_->panel, drag_->side);
    }
    shown_ = Arrange(preview ? *preview : edit_, preview ? std::optional(drag_->panel) : std::nullopt, std::nullopt);
    if (to_room_ && !moving) {
        if (const auto spot = SpotWithRoom(*to_room_)) {
            edit_.Move(*to_room_, *spot, std::nullopt);
            Select(to_room_);
        } else {
            problem_ = Tr(L"No spot has room for it. Hide another panel first.");
        }
        to_room_.reset();
        shown_ = Arrange(edit_, std::nullopt, std::nullopt);
    }
    // Discard, Reset or the other layout may have hidden it.
    const auto gone = [&](const std::optional<size_t>& i) { return i && (*i == kToast ? !toast_on_ : edit_.Get(*i).hidden); };
    if (gone(selected_)) selected_.reset();
    if (gone(focused_)) focused_.reset();
    PlaceSample();

    aimed_.reset();
    if (moving) {
        const bool room = std::none_of(no_room_.begin(), no_room_.end(), [&](size_t i) { return i == drag_->panel; });
        aimed_ = Target{drag_->side, drag_->spot, room};
        if (!room) drag_->spot.clear();
    }
    if (moving && !moving_toast) {  // as big as it is on the display it is held over
        const Panel&          p   = panels_[drag_->panel];
        const ombra::HudPanel how = edit_.Get(drag_->panel);
        const float           s   = shows_.sides[drag_->side].scale;
        theme.SetFontScale(s);
        carried_.Set({0, {{p.addon, p.id, p.dir, "top_left", false, true, p.panel, ombra::HudScale(how.size), how.opacity, how.content_opacity}}});
        carried_.Place(theme, RECT{0, 0, 1 << 16, 1 << 16}, s);
        theme.SetFontScale(s_);
    }

    DrawStage(0, last_card);
    if (!moving) {
        DrawCard();
        // One that went away or off mustn't come back with the keys.
        for (auto& [name, control] : controls_)
            if (!control->enabled || std::find(live_.begin(), live_.end(), control.get()) == live_.end()) control->focused = control->focus_visible = false;
        // The spots were drawn around the card as it was.
        if (card_.top != last_card.top || card_.bottom != last_card.bottom || card_.left != last_card.left) host_->RequestRepaint();
    }
    theme.SetFontScale(s_);
    canvas_ = nullptr;
    dc_    = nullptr;
    theme_ = nullptr;
}

void HudScreen::DrawSide(Canvas& canvas, Theme& theme, size_t side) {
    ID2D1DeviceContext* const dc = canvas.native();
    if (side >= shows_.sides.size()) return;
    canvas_ = &canvas;
    dc_    = dc;
    theme_ = &theme;
    const D2D1_RECT_F& at = shows_.sides[side].bounds;
    {
        const auto beside = canvas.Offset(-at.left, -at.top);
        DrawStage(side, card_);
    }
    theme.SetFontScale(s_);
    canvas_ = nullptr;
    dc_    = nullptr;
    theme_ = nullptr;
}

void HudScreen::DrawStage(size_t side, const D2D1_RECT_F& card) {
    ID2D1DeviceContext* const dc    = dc_;
    Theme&                    theme = *theme_;
    const HudDisplay&         at    = shows_.sides[side];
    const D2D1_RECT_F&        area  = at.area;
    const float               s     = at.scale;
    const bool moving = aimed_.has_value(), moving_toast = moving && drag_ && drag_->panel == kToast;
    const bool sample = sample_shown_ && side == shows_.game;
    theme.SetFontScale(s);

    const auto draw = [&](PanelBoard& board, const StackWindow& w, float x, float y, float scale) {
        const auto place = canvas_->Offset(x, y);
        board.Draw(*canvas_, theme, scale, w);
    };
    PanelBoard& board = boards_[side];
    for (const StackWindow& w : board.Windows()) draw(board, w, static_cast<float>(w.bounds.left), static_cast<float>(w.bounds.top), s);
    if (sample) {
        // Drawn while dragged too, for its shape; then only the outline of where it lands shows.
        if (moving_toast) {
            D2D1_LAYER_PARAMETERS nothing = D2D1::LayerParameters();
            nothing.opacity = 0;
            dc->PushLayer(nothing, nullptr);
        }
        sample_.Draw(*canvas_, theme, s);
        if (moving_toast) dc->PopLayer();
    }

    for (const Spot& spot : kSpots) {
        const float edge = kPanelMarginDip * s, w = kSpotW * s, h = kSpotH * s;
        const float x = ToastSpotCenter(spot.spot)  ? (area.left + area.right - w) * 0.5f
                        : ToastSpotRight(spot.spot) ? area.right - edge - w
                                                    : area.left + edge;
        const float y = ToastSpotTop(spot.spot) ? area.top + edge : area.bottom - edge - h;
        const D2D1_RECT_F r = D2D1::RectF(std::round(x), std::round(y), std::round(x + w), std::round(y + h));
        if (moving && aimed_->side == side && aimed_->spot == spot.key) {
            if (!aimed_->room) DrawSpot(r, s, Tr(L"No room here"), true);
            continue;
        }
        // Its name under the card (a small display at a high scale) would show in part.
        if (!moving && Overlap(card, D2D1::RectF(r.left, (r.top + r.bottom) * 0.5f - 11 * s, r.right, (r.top + r.bottom) * 0.5f + 11 * s)))
            continue;
        if (std::none_of(shown_.begin(), shown_.end(), [&](const Shown& o) { return Overlap(o.rect, r); }) &&
            !(sample && Overlap(sample_.Shape(), r)))
            DrawSpot(r, s, Tr(spot.name), false);
    }

    const float radius = theme.size.radius_card() * s;
    const auto outline = [&](const ToastCard& toast, float width) {
        const D2D1_RECT_F r = toast.Shape();
        Paint{canvas_, theme, s}.Stroke(r, toast.Pill() || theme.size.pill ? Height(r) * 0.5f : radius, Mark(), width);
    };
    if (moving_toast) {
        if (!sample) return;
        DrawSpot(sample_.Shape(), s, Tr(kSpots[IndexOf(sample_.spot)].name), true);
        ToastCard   carried = SampleCard(sample_.spot, false);
        const float w = Width(sample_.bounds), h = Height(sample_.bounds);
        // Held where it was pressed; `grab` is in its shape, which in a pill's bounds stands to a side.
        const float x = std::round(mouse_.x - (std::min)(drag_->grab.x, w)), y = std::round(mouse_.y - (std::min)(drag_->grab.y, h));
        carried.spot   = ToastSpot::TopLeft;
        carried.bounds = D2D1::RectF(x, y, x + w, y + h);
        carried.Draw(*canvas_, theme, s);
        outline(carried, 2.0f);
    } else if (moving) {
        if (!drag_) return;
        for (const Shown& o : shown_)
            if (o.panel == drag_->panel && o.side == side) DrawSpot(o.rect, s, Tr(kSpots[IndexOf(o.spot)].name), true);
        // Across the edge between two displays each shows its part.
        const float held = shows_.sides[aimed_->side].scale;
        theme.SetFontScale(held);
        for (const StackWindow& w : carried_.Windows()) {
            const float pw = static_cast<float>(w.bounds.right - w.bounds.left), ph = static_cast<float>(w.bounds.bottom - w.bounds.top);
            const float x = std::round(mouse_.x - (std::min)(drag_->grab.x, pw)), y = std::round(mouse_.y - (std::min)(drag_->grab.y, ph));
            draw(carried_, w, x, y, held);
            Paint{canvas_, theme, held}.Stroke(D2D1::RectF(x, y, x + pw, y + ph), theme.size.radius_card() * held, Mark(), 2.0f);
        }
    } else {
        for (const Shown& o : shown_) {
            if (o.side != side) continue;
            // Mark for both, not the theme's focus color: it is dark in the light theme, and so is many a game.
            if (o.panel == focused_) Paint{canvas_, theme, s}.Stroke(o.rect, radius, Mark(), 3.5f);
            else if (o.panel == selected_) Paint{canvas_, theme, s}.Stroke(o.rect, radius, Mark(), 2.0f);
        }
        if (sample && focused_ == kToast) outline(sample_, 3.5f);
        else if (sample && selected_ == kToast) outline(sample_, 2.0f);
    }
}

void HudScreen::DrawCard() {
    struct Row {
        size_t panel;
        bool   no_room;
    };
    std::vector<Row> rows;
    if (!selected_) {
        if (!toast_on_) rows.push_back({kToast, false});
        for (size_t i : no_room_) rows.push_back({i, true});
        for (const ombra::HudPlace& p : edit_.Places())
            if (p.how.hidden) rows.push_back({p.panel, false});
    }
    const bool  panel = selected_ && *selected_ != kToast;
    const float fixed = kCardTop + kHead + (InGame() && !Alone() ? kGameRow : 0) + kFoot + (problem_.empty() ? 0 : kNote + kAfter);
    const float room  = Height(area_) / s_ - 2 * kPanelMarginDip;
    const size_t max_rows = static_cast<size_t>((std::clamp)((room - fixed - kGap - kListHead - kAfter - kNote) / kListRow, 1.0f, static_cast<float>(kListMax)));
    const size_t more     = rows.size() > max_rows ? rows.size() - max_rows : 0;
    rows.resize(rows.size() - more);

    float h = fixed;
    if (selected_ && !panel) h += ToastOptionsHeight();
    if (panel) h += kGap + (Configurable(*selected_) ? kTabRow : kNameRow) + OptionsHeight(*selected_) + kAfter;
    if (!rows.empty()) h += kGap + kListHead + kListRow * static_cast<float>(rows.size()) + (more ? kNote : 0) + kAfter;
    if (Alone()) h += kNote + kAfter;

    // Smaller, fonts too, on a display it wouldn't fit (1366x768 at 200%).
    cs_ = s_ * (std::min)({1.0f, room / h, (Width(area_) / s_ - 2 * kPanelMarginDip) / kCardW});
    theme_->SetFontScale(cs_);
    const float left = std::round((area_.left + area_.right - kCardW * cs_) * 0.5f), top = std::round((area_.top + area_.bottom - h * cs_) * 0.5f);
    card_ = D2D1::RectF(left, top, left + std::round(kCardW * cs_), top + std::round(h * cs_));

    const ColorRoles& c = theme_->color;
    const Paint p{canvas_, *theme_, cs_};
    const float radius = theme_->size.radius_panel() * cs_;
    card_shadow_.Draw(*canvas_, *theme_, cs_, card_, radius);
    p.Fill(card_, radius, c.panel);
    p.Stroke(card_, radius, c.line_strong);

    const float x = kCardPad, right = kCardW - kCardPad;
    float y = kCardTop;
    Text(Tr(L"Arrange your HUD"), TypeRole::Title, x, y, kInner - 40, 24, c.text);
    auto& close    = Get<IconButtonControl>("close");
    close.glyph    = IconButtonControl::Glyph::Icon;
    close.icon     = IconType::Close;
    close.on_click = [this] { Leave(); };
    const float close_w = close.Measure(LayoutConstraints{}, LayoutContext{cs_, theme_}).width / cs_;
    Text(Tr(L"Drag a panel to another spot, or click it to change it."), TypeRole::Caption, x, y + 24, kInner, 18, c.text3);
    y += kHead;
    if (InGame() && !Alone()) {
        const float label = p.TextW(Tr(L"Layout for"), TypeRole::Body) / cs_ + 1;
        Text(Tr(L"Layout for"), TypeRole::Body, x, y, label, 28, c.text);
        auto& seg = Get<SegmentedControl>("game");
        std::wstring name = game_name_;
        // A long game name gives way to the row's label.
        for (;;) {
            seg.options = {Tr(L"All games"), TrF(L"Only {0}", {name})};
            if (name.size() < 4 || seg.Measure(LayoutConstraints{}, LayoutContext{cs_, theme_}).width <= (kInner - label - 12) * cs_) break;
            if (name.back() == L'\u2026') name.pop_back();
            name.back() = L'\u2026';
        }
        seg.selected  = edit_.OnlyThisGame() ? 1 : 0;
        seg.on_change = [this](int i) { edit_.SetOnlyThisGame(i == 1); };
        PutRight(seg, right, y + 14);
        y += kGameRow;
    }
    if (Alone()) {
        Text(Tr(L"Add-ons can show panels here too."), TypeRole::Body, x, y, kInner, kNote, c.text2);
        y += kNote + kAfter;
    }
    if (panel) DrawOptions(y);
    else if (selected_) DrawToastOptions(y);
    if (!rows.empty()) {
        Divider(y);
        y += kGap;
        Text(Tr(L"Hidden"), TypeRole::Label, x, y, kInner, 20, c.text);
        y += kListHead;
        for (const Row& row : rows) {
            const size_t i  = row.panel;
            if (i == kToast) {
                auto& open  = Button("settings", Tr(L"Open settings"), ButtonControl::Kind::Secondary, [this] { host_->OpenNotificationSettings(); });
                open.in_row  = true;
                open.enabled = !saving_;
                const float w = kInner - PutRight(open, right, y + 20) - theme_->size.space_md();
                Text(Tr(L"Notifications"), TypeRole::Body, x, y + 3, w, 18, c.text);
                Text(Tr(L"Turned off in Settings"), TypeRole::Caption, x, y + 21, w, 16, c.text3);
                y += kListRow;
                continue;
            }
            const Panel& pl = panels_[i];
            auto& show = Button("show:" + pl.addon + "/" + pl.id, Tr(row.no_room ? N_(L"Move") : N_(L"Show")), ButtonControl::Kind::Secondary,
                                [this, i, move = row.no_room] {
                                    problem_.clear();
                                    if (move) {
                                        to_room_ = i;  // the next Draw can measure
                                        return;
                                    }
                                    edit_.Change(i, [](ombra::HudPanel& how) { how.hidden = false; });
                                    Select(i);
                                });
            show.in_row = true;
            show.icon   = row.no_room ? IconType::None : IconType::Plus;
            const float w = kInner - PutRight(show, right, y + 20) - theme_->size.space_md();
            const std::wstring under = row.no_room ? Tr(L"No room in its spot") : pl.title.empty() ? std::wstring() : pl.name;
            Text(Title(i), TypeRole::Body, x, under.empty() ? y + 11 : y + 3, w, 18, c.text);
            if (!under.empty()) Text(under, TypeRole::Caption, x, y + 21, w, 16, c.text3);
            y += kListRow;
        }
        if (more) {
            Text(TrF(L"And {0} more", {std::to_wstring(more)}), TypeRole::Caption, x, y, kInner, 16, c.text3);
            y += kNote;
        }
        y += kAfter;
    }
    if (!problem_.empty()) {
        Text(problem_, TypeRole::Caption, x, y, kInner, 16, c.danger);
        y += kNote + kAfter;
    }

    Divider(y);
    const float cy    = y + 28;
    const bool  dirty = Dirty();
    auto& reset     = Button("reset", Tr(L"Reset layout"), ButtonControl::Kind::Secondary, [this] {
        if (!Alone()) edit_.Reset();
        if (!toast_on_ || ForOneGame()) return;  // it isn't part of one game's layout
        const JsonValue usual = ombra::SerializeConfigFlat(ombra::Config{});
        for (const char* key : kToastKeys) toast_.Set(key, *usual.Find(key));
    });
    reset.enabled   = !Alone() || toast_on_;
    PutLeft(reset, x, cy);
    auto& discard   = Button("discard", Tr(L"Discard"), ButtonControl::Kind::Secondary, [this] {
        edit_.Discard();
        settings_.Discard();
        toast_ = toast_saved_;
        problem_.clear();
    });
    auto& save      = Button("save", Tr(L"Save"), ButtonControl::Kind::Primary, [this] { Save(); });
    discard.enabled = save.enabled = dirty && !saving_;
    const float save_w = save.Measure(LayoutConstraints{}, LayoutContext{cs_, theme_}).width / cs_;
    PutRight(discard, right - save_w - 8, cy);
    PutRight(save, right, cy);
    PutLeft(close, right - close_w + 6, kCardTop + 12);  // last in the Tab order
}

// Both are shown here: which one gives way is only said.
bool HudScreen::TakesPlace() const { return panel_in_spot_ && ToastText("ui.toast_with_panel") == "replace"; }

float HudScreen::ToastOptionsHeight() const {
    return kGap + kNameRow + kRow * kToastRows + (ForOneGame() ? kNote : 0) + (floats_for_now_ && !TakesPlace() ? kNote : 0) +
           (panel_in_spot_ ? kRow : 0) + (TakesPlace() ? kNote : 0) + kAfter;
}

void HudScreen::DrawToastOptions(float& y) {
    const ColorRoles& c = theme_->color;
    const float       x = kCardPad, right = kCardW - kCardPad;
    Divider(y);
    y += kGap;
    Text(Tr(L"Notifications"), TypeRole::Label, x, y, kInner, 20, c.text);
    y += kNameRow;
    const auto note = [&](const std::wstring& text) {
        Text(text, TypeRole::Caption, x, y - 5, kInner, 18, c.text3);
        y += kNote;
    };
    if (ForOneGame()) note(Tr(L"The same in every game."));
    const auto row = [&](const std::wstring& label, Control& control) {
        const float w = PutRight(control, right, y + 14);
        Text(label, TypeRole::Body, x, y, kInner - w - theme_->size.space_sm(), 28, control.enabled ? c.text2 : c.text3);
        y += kRow;
    };
    const auto choice = [&](const char* key, const char* first, const char* second, std::wstring first_label, std::wstring second_label) -> Control& {
        auto& seg     = Get<SegmentedControl>(key);
        seg.options   = {std::move(first_label), std::move(second_label)};
        seg.selected  = ToastText(key) == first ? 0 : 1;
        seg.on_change = [=, this](int i) { toast_.Set(key, JsonValue::MakeStr(i == 0 ? first : second)); };
        return seg;
    };
    const auto flag = [&](const char* key) -> Control& {
        auto& sw     = Get<SwitchControl>(key);
        sw.on        = ToastFlag(key);
        sw.on_change = [=, this](bool on) { toast_.Set(key, JsonValue::MakeBool(on)); };
        return sw;
    };
    row(Tr(L"Look"), choice("ui.toast_attach", "attached", "floating", Tr(L"Attached"), Tr(L"Floating")));
    if (floats_for_now_ && !TakesPlace()) note(Tr(L"Floating for now: a panel is at this edge."));
    if (panel_in_spot_)
        row(Tr(L"With a panel in this spot"), choice("ui.toast_with_panel", "beside", "replace", Tr(L"Beside it"), Tr(L"Take its place")));
    if (TakesPlace()) note(Tr(L"In a game the panel makes way until the notification is gone."));
    row(Tr(L"Style"), choice("ui.toast_style", "card", "compact", Tr(L"Card"), Tr(L"Compact")));
    row(Tr(L"Details line"), flag("ui.toast_details"));
    Control& bar = flag("ui.toast_time_bar");
    bar.enabled  = ToastText("ui.toast_style") != "compact";  // a pill has none
    row(Tr(L"Time bar"), bar);
    auto& open  = Button("settings", Tr(L"Open settings"), ButtonControl::Kind::Secondary, [this] { host_->OpenNotificationSettings(); });
    open.in_row  = true;
    open.enabled = !saving_;  // the answer is for this screen
    row(Tr(L"Duration, sounds and events"), open);
    y += kAfter;
}

std::wstring HudScreen::ClipsNote() const {
    return TrF(L"Not now: Record is set to {0}, which leaves panels out.", {Tr(target_ == "window" ? N_(L"One window") : N_(L"The game"))});
}

std::wstring HudScreen::AlwaysNote(size_t panel, const ombra::HudPanel& how) const {
    return AsksWhen(panel) && how.always ? Tr(L"Hides while another program is in fullscreen on its display.") : std::wstring();
}

float HudScreen::NoteHeight(const std::wstring& note) const {
    if (note.empty()) return 0;
    const float scale = card_.right > card_.left ? cs_ : s_;  // what the fonts are at
    return Paint{canvas_, *theme_, scale}.TextW(note, TypeRole::Caption) > (kInner - 4) * scale ? kNote * 2 - 4 : kNote;
}

float HudScreen::ClipsNoteHeight() const { return target_ == "monitor" ? 0 : NoteHeight(ClipsNote()); }

void HudScreen::Note(const std::wstring& note, float& y) {
    const float h = NoteHeight(note);
    if (h > 0) Paint{canvas_, *theme_, cs_}.Text(note, TypeRole::Caption, R(kCardPad, y - 5, kInner, h - 2), theme_->color.text3, {.wrap = true});
    y += h;
}

float HudScreen::OptionsHeight(size_t panel) const {
    const ombra::HudPanel how  = edit_.Get(panel);
    int                   at   = 0;
    const bool            full = std::find(no_room_.begin(), no_room_.end(), panel) != no_room_.end();
    return kRow * static_cast<float>(kOptionRows + (AsksWhen(panel) ? 1 : 0) + (DisplayChoices(how, at).empty() ? 0 : 1)) +
           NoteHeight(AlwaysNote(panel, how)) + NoteHeight(MissingNote(how)) + ClipsNoteHeight() +
           (full ? kListRow : 0);
}

Control& HudScreen::Choice(const std::string& name, const std::vector<std::wstring>& options, int selected, bool buttons, float widest,
                           std::function<void(int)> pick) {
    auto& seg     = Get<SegmentedControl>(name);
    seg.options   = options;
    seg.selected  = selected;
    seg.on_change = pick;
    if (buttons && seg.Measure(LayoutConstraints{}, LayoutContext{cs_, theme_}).width <= widest * cs_) return seg;
    const std::string menu = name + ":menu";
    auto& select     = Get<SelectControl>(menu);
    select.options   = options;
    select.selected  = selected;
    select.width_dip = 170;
    select.on_change = std::move(pick);
    select.on_open   = [this, weak = std::weak_ptr<Control>(controls_[menu])](SelectControl& from_field) {
        host_->ShowDropdown(from_field.bounds, from_field.options, from_field.selected, from_field.on_change, [this, weak] {
            if (const auto field = weak.lock()) static_cast<SelectControl*>(field.get())->open = false;
            host_->RequestRepaint();
        });
    };
    return select;
}

void HudScreen::DrawOptions(float& y) {
    const size_t          i   = *selected_;
    const Panel&          pl  = panels_[i];
    const ombra::HudPanel how = edit_.Get(i);
    const ColorRoles&     c   = theme_->color;
    const float           x = kCardPad, right = kCardW - kCardPad;
    Divider(y);
    y += kGap;
    const bool full = std::find(no_room_.begin(), no_room_.end(), i) != no_room_.end();
    if (const AddonView* a = Configurable(i)) {
        auto& tabs     = Get<SegmentedControl>("tabs");
        tabs.options   = {Tr(L"Panel"), Tr(L"Add-on settings")};
        tabs.selected  = settings_tab_ ? 1 : 0;
        tabs.on_change = [this](int v) {
            settings_tab_ = v == 1;
            scroll_       = 0;
        };
        const float w = PutRight(tabs, right, y + 14);
        Text(Title(i), TypeRole::Label, x, y + 4, kInner - w - theme_->size.space_md(), 20, c.text);
        y += kTabRow;
        if (settings_tab_) {
            // As high as the panel's options, so the tabs stay where they were clicked.
            const float h = OptionsHeight(i);
            DrawSettings(*a, y, h);
            y += h + kAfter;
            return;
        }
    } else {
        Text(Title(i), TypeRole::Label, x, y, kInner, 20, c.text);
        y += kNameRow;
    }
    if (full) {
        auto& move  = Button("move", Tr(L"Move"), ButtonControl::Kind::Secondary, [this, i] {
            problem_.clear();
            to_room_ = i;  // the next Draw can measure
        });
        move.in_row = true;
        const float w = kInner - PutRight(move, right, y + 14) - theme_->size.space_md();
        Paint{canvas_, *theme_, cs_}.Text(Tr(L"Not shown: its spot has no room for it."), TypeRole::Caption, R(x, y - 3, w, 34), c.warning, {.wrap = true});
        y += kListRow;
    }
    const auto row = [&](const std::wstring& label, Control& control) {
        const float w = PutRight(control, right, y + 14);
        Text(label, TypeRole::Body, x, y, kInner - w - theme_->size.space_sm(), 28, c.text2);
        y += kRow;
    };
    const auto change = [this, i](auto set) { edit_.Change(i, set); };

    if (AsksWhen(i)) {
        auto& when     = Get<SegmentedControl>("when");
        when.options   = {Tr(L"In games"), Tr(L"Always")};
        when.selected  = how.always ? 1 : 0;
        when.on_change = [change](int v) { change([v](ombra::HudPanel& h) { h.always = v == 1; }); };
        row(Tr(L"When"), when);
        Note(AlwaysNote(i, how), y);
    }

    int at = 0;
    if (const std::vector<DisplayChoice> displays = DisplayChoices(how, at); !displays.empty()) {
        std::vector<std::wstring> names;
        for (const DisplayChoice& d : displays) names.push_back(d.label);
        row(Tr(L"Display"), Choice("display", names, at, names.size() < 3, kInner * 0.72f, [change, displays](int v) {
                if (v >= 0 && v < static_cast<int>(displays.size())) change(displays[static_cast<size_t>(v)].put);
            }));
        Note(MissingNote(how), y);
    }

    auto& size     = Get<SegmentedControl>("size");
    size.options   = {Tr(L"Small"), TrC(L"panel size", L"Medium"), Tr(L"Large")};
    size.selected  = static_cast<int>(how.size);
    size.on_change = [change](int v) { change([v](ombra::HudPanel& h) { h.size = static_cast<ombra::HudSize>(v); }); };
    row(Tr(L"Size"), size);

    auto& look     = Get<SegmentedControl>("look");
    look.options   = {Tr(L"Attached"), Tr(L"Floating")};
    look.selected  = how.attached ? 0 : 1;
    look.on_change = [change](int v) { change([v](ombra::HudPanel& h) { h.attached = v == 0; }); };
    row(Tr(L"Look"), look);

    // Back on the add-on's own value, nothing is stored: it follows the add-on again.
    const auto percent = [&](const char* name, double min, double own, const std::optional<double>& set, std::optional<double> ombra::HudPanel::*field) -> SliderControl& {
        auto& slider     = Get<SliderControl>(name);
        slider.min       = min;
        slider.max       = 100;
        slider.step      = 1;
        slider.suffix    = L"%";
        slider.mark      = own;
        slider.live      = true;
        slider.width_dip = 170;
        slider.value     = set ? std::round(*set * 100) : own;
        slider.on_change = [change, own, field](double v) {
            change([&](ombra::HudPanel& h) { h.*field = v == own ? std::nullopt : std::optional(v / 100); });
        };
        return slider;
    };
    row(Tr(L"Background"), percent("background", 0, pl.own_background, how.opacity, &ombra::HudPanel::opacity));
    row(Tr(L"Opacity"), percent("opacity", 100 * ombra::kHudContentOpacityMin, pl.own_opacity, how.content_opacity, &ombra::HudPanel::content_opacity));

    auto& clips     = Get<SwitchControl>("clips");
    clips.on        = how.in_clips;
    clips.enabled   = target_ == "monitor";
    clips.on_change = [change](bool on) { change([on](ombra::HudPanel& h) { h.in_clips = on; }); };
    row(Tr(L"Show in clips"), clips);
    if (!clips.enabled) Note(ClipsNote(), y);
    auto& hide  = Button("hide", Tr(L"Hide"), ButtonControl::Kind::Secondary, [this, i] { Hide(i); });
    hide.in_row = true;
    hide.icon   = IconType::EyeOff;
    row(Tr(L"Take off the screen"), hide);
    y += kAfter;
}

std::vector<const AddonView::Setting*> HudScreen::SettingsHere(const AddonView& a) const {
    std::vector<const AddonView::Setting*> out;
    for (const AddonView::Setting& s : a.settings) {
        const bool elsewhere = std::any_of(a.game_settings.begin(), a.game_settings.end(), [&](const AddonView::Game& g) {
            return _stricmp(g.exe.c_str(), game_.c_str()) != 0 &&
                   (g.switch_id == s.id || std::find(g.settings.begin(), g.settings.end(), s.id) != g.settings.end());
        });
        if (!elsewhere) out.push_back(&s);
    }
    return out;
}

const AddonView* HudScreen::Configurable(size_t panel) const {
    const AddonView* a = settings_.Find(panels_[panel].addon);
    if (!a) return nullptr;
    const auto here = SettingsHere(*a);
    return std::any_of(here.begin(), here.end(), [](const auto* s) { return s->type != "info"; }) ? a : nullptr;
}

void HudScreen::DrawSettings(const AddonView& a, float top, float h) {
    constexpr TextOpts   kInfoText{.wrap = true, .vcenter = false};
    const ColorRoles&    c = theme_->color;
    const Paint          p{canvas_, *theme_, cs_};
    const LayoutContext  ctx{cs_, theme_};
    const float          x = kCardPad, right = kCardW - kCardPad;
    const JsonValue      values = settings_.Values(a.id);
    const auto           here   = SettingsHere(a);
    const auto           info_h = [&](const AddonView::Setting& s) {
        return std::ceil(theme_->MeasureText(theme_->Font(TypeRole::Caption, kInfoText), s.title, kInner * cs_).height / cs_) + 10;
    };
    // A template is as wide as the card, under its title.
    constexpr float kTitle = 26;
    const auto      template_h = [&](const AddonView::Setting& s) {
        TemplateFieldControl field;
        FillTemplateField(s, field);
        field.width_dip = kInner;
        return field.Measure(LayoutConstraints{}, ctx).height / cs_;
    };
    float content = 0;
    for (const auto* s : here) content += s->type == "info" ? info_h(*s) : s->type == "template" ? kTitle + template_h(*s) + 10 : kRow;
    if (template_undo_)
        if (const auto it = controls_.find(template_undo_->name); it == controls_.end() || !it->second->focused) template_undo_.reset();

    view_      = R(0, top, kCardW, h);
    content_h_ = content * cs_;
    scroll_    = std::clamp(scroll_, 0.0f, ScrollMax());

    // Room for a focus ring at the ends of the list.
    const float       ring = 4 * cs_;
    const D2D1_RECT_F clip = D2D1::RectF(view_.left, view_.top - (scroll_ <= 0 ? ring : 0), view_.right,
                                         view_.bottom + (scroll_ >= ScrollMax() ? ring : 0));
    dc_->PushAxisAlignedClip(&clip, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    const size_t probe_first = g_draw_probe ? g_draw_probe->texts.size() : 0;
    in_view_first_           = live_.size();

    float y = top - scroll_ / cs_;
    for (const auto* s : here) {
        if (s->type == "info") {
            const float ih = info_h(*s);
            p.Text(s->title, TypeRole::Caption, R(x, y + 4, kInner, ih - 6), c.text3, kInfoText);
            y += ih;
            continue;
        }
        const JsonValue*  v    = ValueOf(values, *s);
        const std::string text = v->type == JsonValue::Type::String ? v->str : std::string();
        const std::string name = "set:" + a.id + "/" + s->id + "#" + s->type;
        const auto        set  = [this, addon = a.id, id = s->id](JsonValue to) { settings_.Set(addon, id, std::move(to)); };
        const auto        pick = [set](std::vector<std::string> from) {
            return [set, from = std::move(from)](int i) {
                if (i >= 0 && i < static_cast<int>(from.size())) set(JsonValue::MakeStr(from[i]));
            };
        };
        std::wstring label = s->title;
        bool         on    = true;
        for (const AddonView::Game& g : a.game_settings) {
            if (_stricmp(g.exe.c_str(), game_.c_str()) != 0) continue;
            if (g.switch_id == s->id) {
                if (!g.title.empty()) label = g.title;
            } else if (std::find(g.settings.begin(), g.settings.end(), s->id) != g.settings.end()) {
                on = GameOn(a, g, values);
            }
        }

        if (s->type == "template") {
            auto& field     = Get<TemplateFieldControl>(name);
            field.width_dip = kInner;
            field.enabled   = on;
            FillTemplateField(*s, field);
            const std::wstring was = ombra::WideFromUtf8(text);
            if (field.text != was) {
                field.text = was;
                field.SetCaret(field.focused ? field.Caret() : was.size());
            }
            if (!field.focused) field.selected_chip = -1;
            const auto change = [this, set, name, text](const std::string& to) {  // Esc undoes a Reset too
                if (!template_undo_ || template_undo_->name != name) template_undo_ = TemplateUndo{name, [set, text] { set(JsonValue::MakeStr(text)); }};
                set(JsonValue::MakeStr(to));
            };
            field.on_change = [change](const std::wstring& to) { change(ombra::NarrowUtf8(to)); };
            field.on_reset = nullptr;
            if (const std::string def = s->def.type == JsonValue::Type::String ? s->def.str : std::string(); text != def)
                field.on_reset = [change, def] { change(def); };
            Text(label, TypeRole::Body, x, y, kInner, kTitle, on ? c.text2 : c.text3);
            const float fh = template_h(*s);
            PutLeft(field, x, y + kTitle + fh / 2);
            y += kTitle + fh + 10;
            continue;
        }

        Control* control = nullptr;
        if (s->type == "checkbox") {
            auto& sw     = Get<SwitchControl>(name);
            sw.on        = v->type == JsonValue::Type::Bool && v->b;
            sw.on_change = [set](bool to) { set(JsonValue::MakeBool(to)); };
            control      = &sw;
        } else if (s->type == "number") {
            auto& slider     = Get<SliderControl>(name);
            slider.min       = s->min;
            slider.max       = NearestFit(*s, s->max);
            slider.step      = s->step;
            slider.live      = true;
            slider.width_dip = 170;
            slider.value     = v->type == JsonValue::Type::Number ? v->num : s->min;
            slider.on_change = [set, s = *s](double to) { set(JsonValue::MakeNum(NearestFit(s, to))); };
            control          = &slider;
        } else if (s->type == "text") {
            auto& field       = Get<TextFieldControl>(name);
            field.width_dip   = 200;
            field.placeholder = s->required ? Tr(L"Required") : std::wstring();
            field.accept_char = [](wchar_t ch) { return ch >= 0x20 && ch != 0x7f; };
            field.max_length = field.max_paste_bytes = s->max_length;
            const std::wstring was = ombra::WideFromUtf8(text);
            if (ombra::NarrowUtf8(field.text) != text) field.text = was;
            field.on_edit = [this, set, was, max = s->max_length, &field](const std::wstring& to) {
                std::optional<std::string> utf8 = TextWithin(to, max);
                if (!utf8) {  // this edit doesn't land
                    const size_t added = to.size() - (std::min)(to.size(), was.size());
                    const size_t caret = field.Caret();
                    field.text         = was;
                    field.SetCaret(caret - (std::min)(caret, added));
                    return;
                }
                set(JsonValue::MakeStr(std::move(*utf8)));
            };
            field.on_commit = [&field](const std::wstring&) { field.focused = false; };
            control         = &field;
        } else {
            std::vector<std::string>  from;
            std::vector<std::wstring> shown;
            if (s->type == "event") {
                from  = {"off", "marker", "clip"};
                shown = {Tr(L"Off"), Tr(L"Marker"), Tr(L"Clip")};
            } else {
                for (const auto& [value, title] : s->options) {
                    from.push_back(value);
                    shown.push_back(title.empty() ? ombra::WideFromUtf8(value) : title);
                }
            }
            const int at = static_cast<int>(std::find(from.begin(), from.end(), text) - from.begin());
            control = &Choice(name, shown, at, s->type == "event" || shown.size() <= 3, s->type == "event" ? kInner : kInner * 0.55f, pick(from));
        }
        control->enabled = on;
        const float w = PutRight(*control, right, y + 14);
        Text(label, TypeRole::Body, x, y, kInner - w - theme_->size.space_sm(), 28, on ? c.text2 : c.text3);
        y += kRow;
    }

    in_view_end_ = live_.size();
    dc_->PopAxisAlignedClip();
    if (g_draw_probe) g_draw_probe->ClipSince(probe_first, canvas_->Origin(), clip);
    const float cx = card_.right - kCardPad * 0.5f * cs_, view_h = view_.bottom - view_.top;
    p.ScrollThumb(cx, view_.top, view_h, content_h_, scroll_);
    bar_.Place(cx, view_.top, view_h, content_h_, theme_->size.control_xs() * cs_, kCardPad * 0.5f * cs_);
}

bool HudScreen::Reaches(const Control& c, D2D1_POINT_2F pt) const {
    if (PointIn(view_, pt)) return true;
    for (size_t i = in_view_first_; i < in_view_end_ && i < live_.size(); ++i)
        if (live_[i] == &c) return c.pressed;  // a slider held goes on past the edge
    return true;
}

TextFieldControl* HudScreen::Typing() const {
    for (Control* c : live_)
        if (auto* field = dynamic_cast<TextFieldControl*>(c); field && field->focused) return field;
    return nullptr;
}

TemplateFieldControl* HudScreen::TypingTemplate() const {
    for (Control* c : live_)
        if (auto* field = dynamic_cast<TemplateFieldControl*>(c); field && field->focused) return field;
    return nullptr;
}

void HudScreen::Select(std::optional<size_t> panel) {
    if (selected_ != panel) {
        problem_.clear();
        settings_tab_ = false;
    }
    selected_ = panel;
}

void HudScreen::Hide(size_t panel) {
    edit_.Change(panel, [](ombra::HudPanel& how) { how.hidden = true; });
    if (focused_ == panel) focused_.reset();
    Select(std::nullopt);  // the list to put it back from
}

std::optional<size_t> HudScreen::Neighbour(size_t panel, bool to_edge) const {
    // One without room isn't in the stack: trading places could push out the one that is.
    if (std::find(no_room_.begin(), no_room_.end(), panel) != no_room_.end()) return std::nullopt;
    const ToastSpot       spot = SpotOf(edit_.Get(panel));
    const Where           at   = WhereOf(edit_.Get(panel));
    std::optional<size_t> last;
    bool                  past = false;
    // Order and spot are the edit's; only who is on screen comes from the last Draw.
    for (const ombra::HudPlace& p : edit_.Places()) {  // nearest the edge first
        if (p.panel == panel) {
            if (to_edge) return last;
            past = true;
            continue;
        }
        const bool seen = std::any_of(shown_.begin(), shown_.end(), [&](const Shown& o) { return o.panel == p.panel; });
        if (!seen || p.how.hidden || SpotOf(p.how) != spot || WhereOf(p.how) != at) continue;
        if (past) return p.panel;
        last = p.panel;
    }
    return std::nullopt;
}

bool HudScreen::OnMouseMove(D2D1_POINT_2F pt) {
    mouse_ = pt;
    if (drag_) {
        if (!drag_->moving && std::hypot(pt.x - drag_->from.x, pt.y - drag_->from.y) > kDragStart * s_) drag_->moving = true;
        return drag_->moving;
    }
    if (bar_.Drag(pt, scroll_)) return true;
    bool repaint = false;
    for (Control* c : live_) repaint |= c->OnMouseMove(Reaches(*c, pt) ? pt : kNowhere);
    return repaint;
}

bool HudScreen::OnMouseDown(D2D1_POINT_2F pt) {
    mouse_ = pt;
    focused_.reset();
    drag_.reset();
    if (PointIn(view_, pt) && bar_.Press(pt, scroll_)) return true;
    // A click may change what is there, or leave this screen.
    const std::vector<Control*> live = live_;
    const auto                  keep = controls_;
    bool hit = false;
    for (Control* c : live) {
        if (hit) c->focused = c->focus_visible = false;
        else hit = c->OnMouseDown(Reaches(*c, pt) ? pt : kNowhere);
    }
    if (hit || PointIn(card_, pt)) return true;
    if (const auto r = ToastRect(); r && PointIn(*r, pt)) {  // drawn over the panels
        Select(kToast);
        drag_ = Drag{kToast, pt, D2D1::Point2F(pt.x - r->left, pt.y - r->top)};
        return true;
    }
    for (const Shown& o : shown_) {
        if (!PointIn(o.rect, pt)) continue;
        Select(o.panel);
        drag_ = Drag{o.panel, pt, D2D1::Point2F(pt.x - o.rect.left, pt.y - o.rect.top)};
        return true;
    }
    Select(std::nullopt);
    return true;
}

bool HudScreen::OnMouseWheel(float delta) {
    if (drag_ || !PointIn(view_, mouse_)) return false;
    const float was = scroll_;
    scroll_ = std::clamp(scroll_ - delta * kRow * cs_, 0.0f, ScrollMax());
    // The rows move under a still mouse: hover follows, by where they are until the next Draw.
    for (size_t i = in_view_first_; i < in_view_end_ && i < live_.size(); ++i)
        live_[i]->OnMouseMove(D2D1::Point2F(mouse_.x, mouse_.y + scroll_ - was));
    return true;
}

bool HudScreen::OnChar(wchar_t ch) {
    if (TemplateFieldControl* field = TypingTemplate()) return field->OnChar(ch);
    TextFieldControl* field = Typing();
    return field && field->OnChar(ch);
}

bool HudScreen::OnPaste(const std::wstring& line) {
    if (TemplateFieldControl* field = TypingTemplate()) return field->Paste(line);
    TextFieldControl* field = Typing();
    return field && field->Paste(line);
}

void HudScreen::OnMouseUp(D2D1_POINT_2F pt) {
    if (bar_.Release()) return;
    const std::vector<std::shared_ptr<Control>> all = [&] {  // a slider's change may come now
        std::vector<std::shared_ptr<Control>> v;
        for (auto& [name, c] : controls_) v.push_back(c);
        return v;
    }();
    for (const auto& c : all) c->OnMouseUp(pt);
    if (!drag_) return;
    const Drag d = *std::exchange(drag_, std::nullopt);
    if (!d.moving || d.spot.empty() || (pt.x == -1 && pt.y == -1)) return;
    if (d.panel == kToast) {
        toast_.Set("ui.toast_position", JsonValue::MakeStr(d.spot));
        return;
    }
    // Put down in the spot it was in, one that names none goes on naming none.
    const bool same_spot = ParseToastSpot(d.spot) == SpotOf(edit_.Get(d.panel));
    const bool same      = same_spot && WhereOf(edit_.Get(d.panel)).side == d.side;
    HudEdit moved = edit_;
    moved.Move(d.panel, same_spot ? std::string() : d.spot, d.before);
    PutOn(moved, d.panel, d.side);
    // Back where it was isn't an edit, though the list behind the spots may differ.
    const auto in_spot = [&](const HudEdit& edit) {
        std::vector<size_t> order;
        for (const ombra::HudPlace& p : edit.Places())
            if (!p.how.hidden && SpotOf(p.how) == ParseToastSpot(d.spot) && WhereOf(p.how).side == d.side) order.push_back(p.panel);
        return order;
    };
    if (!same || in_spot(moved) != in_spot(edit_)) edit_ = std::move(moved);
}

CursorKind HudScreen::CursorAt(D2D1_POINT_2F pt) const {
    if (Dragging()) return CursorKind::Move;
    for (const Control* c : live_)
        if (const CursorKind k = c->CursorAt(Reaches(*c, pt) ? pt : kNowhere); k != CursorKind::Arrow) return k;
    if (PointIn(card_, pt)) return CursorKind::Arrow;
    if (const auto r = ToastRect(); r && PointIn(*r, pt)) return CursorKind::Move;
    for (const Shown& o : shown_)
        if (PointIn(o.rect, pt)) return CursorKind::Move;
    return CursorKind::Arrow;
}

void HudScreen::Escape() {
    if (drag_) {
        drag_.reset();
        return;
    }
    if (TemplateFieldControl* field = TypingTemplate()) {  // back to what it was, as on the settings pages
        field->focused = field->focus_visible = false;
        field->selected_chip = -1;
        if (const auto undo = std::exchange(template_undo_, std::nullopt)) undo->undo();
        return;
    }
    if (TextFieldControl* field = Typing()) {  // what was typed stays an edit
        field->focused = field->focus_visible = false;
        return;
    }
    Leave();
}

void HudScreen::Leave() {
    if (saving_) {  // the answer decides, also for a change undone since: it is being stored
        leaving_ = true;
        return;
    }
    if (!Dirty()) return host_->LeaveHud();
    host_->ShowModal(Tr(L"Leave without saving?"),
                     settings_.Dirty() || ToastDirty() ? Tr(L"Your changes will be lost.") : Tr(L"Your changes to the layout will be lost."), true,
                     [this] { host_->LeaveHud(); }, nullptr, ModalButtons{N_(L"Leave"), N_(L"Keep editing")});
}

void HudScreen::Save() {
    if (saving_) return;
    saving_ = true;
    problem_.clear();
    const ombra::HudLayout sent  = edit_.Layout();
    const JsonValue        value = ombra::SerializeHudLayout(sent);
    JsonValue              patch = JsonValue::MakeObject();
    const bool             arranged = edit_.Dirty(), set = settings_.Dirty();
    const JsonValue        settings = settings_.Patch(), all_settings = settings_.With(settings);
    if (arranged) patch.Set("ui.hud_layout", value);
    if (set) patch.Set("addons", settings);
    const JsonValue toast = ToastPatch();
    for (const auto& [key, to] : toast.obj) patch.Set(key, to);
    host_->RequestSetConfigAsync(patch, [=, this, opened = opened_](std::optional<JsonValue> reply) {
        const JsonValue* ok = reply ? reply->Find("ok") : nullptr;
        // The engine takes one key and refuses the other, and calls that ok.
        const auto took = [&](const char* key) {
            if (!ok || ok->type != JsonValue::Type::Bool || !ok->b) return false;
            const JsonValue* refused = reply->Find("rejected");
            return !refused || std::none_of(refused->arr.begin(), refused->arr.end(), [&](const JsonValue& r) { return Str(r, "key") == key; });
        };
        const bool layout_saved = arranged && took("ui.hud_layout"), settings_saved = set && took("addons");
        JsonValue  toast_took = JsonValue::MakeObject();
        for (const auto& [key, to] : toast.obj)
            if (took(key.c_str())) toast_took.Set(key, to);
        const bool layout_failed = layout_saved != arranged, settings_failed = settings_saved != set;
        const bool toast_failed = toast_took.obj.size() != toast.obj.size();
        const bool saved = !layout_failed && !settings_failed && !toast_failed;
        if (layout_saved && on_saved) on_saved("ui.hud_layout", value);
        if (settings_saved && on_saved) on_saved("addons", all_settings);
        for (const auto& [key, to] : toast_took.obj)
            if (on_saved) on_saved(key, to);
        if (opened != opened_) return;
        for (const auto& [key, to] : toast_took.obj) toast_saved_.Set(key, to);
        saving_ = false;
        const bool leave = std::exchange(leaving_, false);
        if (layout_saved) edit_.Saved(sent);
        if (settings_saved) {
            settings_.Saved(settings);
            looks_left_ = kLooks;
        }
        if (!saved)
            problem_ = layout_failed + settings_failed + toast_failed > 1 ? Tr(L"Your changes couldn't be saved. Try again.")
                       : layout_failed   ? Tr(L"The layout couldn't be saved. Try again.")
                       : settings_failed ? Tr(L"The add-on's settings couldn't be saved. Try again.")
                                         : Tr(L"The notification settings couldn't be saved. Try again.");
        host_->RequestRepaint();
        if (saved && leave) Leave();
    });
}

void HudScreen::MoveFocus(bool back) {
    std::vector<size_t>   panels;
    std::vector<Control*> controls;
    for (const Shown& o : shown_) panels.push_back(o.panel);
    if (sample_shown_) panels.push_back(kToast);
    for (Control* c : live_)
        if (c->enabled && c->visible) controls.push_back(c);
    const int n = static_cast<int>(panels.size() + controls.size());
    if (!n || drag_) return;
    int at = back ? 0 : -1;
    for (size_t i = 0; i < panels.size(); ++i)
        if (panels[i] == focused_) at = static_cast<int>(i);
    for (size_t i = 0; i < controls.size(); ++i)
        if (controls[i]->focused) at = static_cast<int>(panels.size() + i);
    const size_t to = static_cast<size_t>((at + (back ? n - 1 : 1)) % n);
    focused_.reset();
    for (Control* c : controls) c->focused = c->focus_visible = false;
    if (to < panels.size()) focused_ = panels[to];
    else {
        Control* c = controls[to - panels.size()];
        c->focused = c->focus_visible = true;
        const auto first = live_.begin() + static_cast<ptrdiff_t>((std::min)(in_view_first_, live_.size()));
        const auto end   = live_.begin() + static_cast<ptrdiff_t>((std::min)(in_view_end_, live_.size()));
        const auto it    = std::find(first, end, c);
        if (it == end) return;
        // At the ends, the lines of text past the control too, as far as it stays in view.
        const float gap      = 4 * cs_;
        const auto  can_take = [](const Control* o) { return o->enabled && o->visible; };
        if (std::none_of(first, it, can_take)) {
            scroll_ = (std::max)(0.0f, scroll_ + c->bounds.bottom - view_.bottom + gap);
            return;
        }
        if (std::none_of(it + 1, end, can_take)) {
            scroll_ = (std::min)(ScrollMax(), scroll_ + c->bounds.top - view_.top - gap);
            return;
        }
        if (c->bounds.top < view_.top) scroll_ -= view_.top - c->bounds.top + 4 * cs_;  // the next Draw clamps it
        else if (c->bounds.bottom > view_.bottom) scroll_ += c->bounds.bottom - view_.bottom + 4 * cs_;
    }
}

bool HudScreen::OnKeyDown(UINT vk) {
    if (drag_) return false;
    if (!focused_) {
        const std::vector<Control*> live = live_;
        const auto                  keep = controls_;  // a button may leave this screen
        if (TemplateFieldControl* field = TypingTemplate(); field && vk == VK_RETURN) {
            field->focused = field->focus_visible = false;
            field->selected_chip = -1;
            return true;
        }
        for (Control* c : live)
            if (c->focused && c->enabled) return c->OnKeyDown(vk);
        return false;
    }
    const size_t i = *focused_;
    if (vk == VK_RETURN || vk == VK_SPACE) {
        Select(i);
        return true;
    }
    const bool toast = i == kToast;
    if (vk == VK_DELETE) {
        if (!toast) Hide(i);  // turning them off is a setting
        return true;
    }
    int at = IndexOf(toast ? ToastSpotNow() : SpotOf(edit_.Get(i)));
    if (!toast && (vk == VK_UP || vk == VK_DOWN)) {
        // Past the next one in the stack; at its end, on to the other spot.
        const bool to_edge = (vk == VK_UP) == (at % 2 == 0);
        if (const auto next = Neighbour(i, to_edge)) {
            edit_.Swap(i, *next);
            return true;
        }
    }
    if (vk == VK_LEFT && at >= 2) at -= 2;
    else if (vk == VK_RIGHT && at < 4) at += 2;
    else if (vk == VK_UP && at % 2) --at;
    else if (vk == VK_DOWN && at % 2 == 0) ++at;
    else return vk == VK_LEFT || vk == VK_RIGHT || vk == VK_UP || vk == VK_DOWN;
    if (toast) toast_.Set("ui.toast_position", JsonValue::MakeStr(kSpots[at].key));
    else edit_.Step(i, kSpots[at].key, kSpots[IndexOf(DefaultSpot())].key);
    return true;
}

Control* HudScreen::FocusedForTest() const {
    for (Control* c : live_)
        if (c->focused) return c;
    return nullptr;
}

Control* HudScreen::ControlForTest(const std::string& name) const {
    const auto it = controls_.find(name);
    return it != controls_.end() && std::find(live_.begin(), live_.end(), it->second.get()) != live_.end() ? it->second.get() : nullptr;
}

std::optional<D2D1_RECT_F> HudScreen::PanelRect(const std::string& id) const {
    for (const Shown& o : shown_)
        if (panels_[o.panel].id == id) return o.rect;
    return std::nullopt;
}

}  // namespace ombra_ui
