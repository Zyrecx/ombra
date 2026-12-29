#include "ombra-ui/hud_edit.h"

#include <algorithm>

namespace ombra_ui {

using ombra::HudGame;
using ombra::HudLayout;
using ombra::HudPanel;
using ombra::HudPlace;

namespace {

auto Find(std::vector<HudPanel>& list, const HudEdit::Name& name) {
    return std::find_if(list.begin(), list.end(),
                        [&](const HudPanel& p) { return p.addon == name.first && p.id == name.second; });
}

}  // namespace

HudEdit::HudEdit(HudLayout saved, std::string game, std::vector<Name> panels)
    : saved_(std::move(saved)), layout_(saved_), game_(std::move(game)), panels_(std::move(panels)) {}

const HudGame* HudEdit::FindOwn(const HudLayout& layout) const {
    if (game_.empty()) return nullptr;
    for (const HudGame& g : layout)
        if (!g.game.empty() && ombra::SameHudGame(g.game, game_)) return &g;
    return nullptr;
}

// The list for this game or for all, naming every panel there is to arrange. The ones it didn't name go
// last in the order they are shown in, so writing them down moves nothing.
std::vector<HudPanel>& HudEdit::Filled(HudLayout& layout, bool own) const {
    const std::vector<HudPlace> places = ombra::ArrangeHud(layout, own ? game_ : std::string(), panels_);
    auto it = std::find_if(layout.begin(), layout.end(), [&](const HudGame& g) {
        return own ? !g.game.empty() && ombra::SameHudGame(g.game, game_) : g.game.empty();
    });
    if (it == layout.end()) it = layout.insert(layout.end(), HudGame{own ? game_ : std::string(), {}});
    for (const HudPlace& place : places)
        if (Find(it->panels, panels_[place.panel]) == it->panels.end()) it->panels.push_back(place.how);
    return it->panels;
}

void HudEdit::SetOnlyThisGame(bool on) {
    if (game_.empty() || on == OnlyThisGame()) return;
    if (!on) {
        const auto own = layout_.begin() + (FindOwn(layout_) - layout_.data());
        dropped_ = std::move(*own);
        layout_.erase(own);
        return;
    }
    HudGame own{game_, {}};
    if (dropped_) {
        own = std::move(*dropped_);
        dropped_.reset();
    } else {
        own.panels = Filled(layout_, false);
    }
    layout_.push_back(std::move(own));
}

HudPanel HudEdit::Get(size_t panel) const {
    for (HudPlace& place : Places())
        if (place.panel == panel) return std::move(place.how);
    return {};
}

void HudEdit::Change(size_t panel, const std::function<void(HudPanel&)>& change) {
    if (panel >= panels_.size()) return;
    change(*Find(Edited(), panels_[panel]));
}

void HudEdit::Move(size_t panel, const std::string& spot, std::optional<size_t> before) {
    if (panel >= panels_.size()) return;
    std::vector<HudPanel>& list = Edited();
    const auto             from = Find(list, panels_[panel]);
    if (!spot.empty()) from->spot = spot;
    if (before == panel) return;
    HudPanel moved = std::move(*from);
    list.erase(from);
    const auto to = before && *before < panels_.size() ? Find(list, panels_[*before]) : list.end();
    list.insert(to, std::move(moved));
}

void HudEdit::Step(size_t panel, const std::string& spot, const std::string& unnamed) {
    if (panel >= panels_.size()) return;
    Move(panel, spot, std::nullopt);
    if (spot != unnamed) return;
    for (const HudPlace& was : ombra::ArrangeHud(saved_, game_, panels_))
        if (was.panel == panel && was.how.spot.empty()) Find(Edited(), panels_[panel])->spot.clear();
}

void HudEdit::Swap(size_t a, size_t b) {
    if (a >= panels_.size() || b >= panels_.size()) return;
    std::vector<HudPanel>& list = Edited();
    std::iter_swap(Find(list, panels_[a]), Find(list, panels_[b]));
}

void HudEdit::Reset() {
    std::vector<HudPanel>& list = Edited();
    std::erase_if(list, [&](const HudPanel& p) {
        return std::find(panels_.begin(), panels_.end(), Name{p.addon, p.id}) != panels_.end();
    });
    for (const Name& name : panels_) {
        HudPanel& p = list.emplace_back();
        p.addon = name.first;
        p.id    = name.second;
    }
}

// Written down in full and in one order, so that only what the user would see differs counts.
HudLayout HudEdit::Comparable(HudLayout layout) const {
    Filled(layout, false);
    if (FindOwn(layout)) Filled(layout, true);
    std::sort(layout.begin(), layout.end(), [](const HudGame& a, const HudGame& b) { return a.game < b.game; });
    return layout;
}

bool HudEdit::Dirty() const {
    return ombra::WriteJsonCompact(ombra::SerializeHudLayout(Comparable(layout_))) !=
           ombra::WriteJsonCompact(ombra::SerializeHudLayout(Comparable(saved_)));
}

void HudEdit::Discard() {
    layout_ = saved_;
    dropped_.reset();
}

void HudEdit::Resume(const HudEdit& was) {
    layout_ = was.layout_;
    dropped_.reset();
    if (was.dropped_ && ombra::SameHudGame(was.dropped_->game, game_)) dropped_ = was.dropped_;
}

}  // namespace ombra_ui
