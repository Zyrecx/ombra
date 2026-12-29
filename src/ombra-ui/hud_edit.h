// What the user is changing while they arrange the on-screen panels: the saved layout (hud_layout.h) with
// their edits, until it is saved or thrown away. No drawing, no pipe.
#pragma once

#include "ombra/hud_layout.h"

#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace ombra_ui {

class HudEdit {
public:
    using Name = std::pair<std::string, std::string>;  // add-on, panel

    HudEdit() = default;
    // `game`: the exe running, or empty. `panels`: the ones there are to arrange. Entries of `saved` for
    // others (an add-on that is off, another game) are kept as they are.
    HudEdit(ombra::HudLayout saved, std::string game, std::vector<Name> panels);

    // The game's own layout is edited, not the one for all games.
    bool OnlyThisGame() const { return FindOwn(layout_) != nullptr; }
    // On: the game gets a layout of its own, a copy of the one for all games, or the one it had when this
    // was last turned off. Off: it goes back to the one for all games. Nothing without a game.
    void SetOnlyThisGame(bool on);

    // Every panel in stacking order, hidden ones too; `panel` indexes the constructor's `panels`.
    std::vector<ombra::HudPlace> Places() const { return ombra::ArrangeHud(layout_, game_, panels_); }
    ombra::HudPanel              Get(size_t panel) const;
    // Changes one panel's options (not its names).
    void Change(size_t panel, const std::function<void(ombra::HudPanel&)>& change);
    // Puts a panel in `spot` (empty: it keeps its own), right before the panel `before` in stacking order, or
    // last. One dropped before itself stays.
    void Move(size_t panel, const std::string& spot, std::optional<size_t> before);
    // Puts a panel last in `spot`. One saved without a spot is without one again in `unnamed`, where such
    // panels are shown: moved away and back, it still follows the notifications' corner.
    void Step(size_t panel, const std::string& spot, const std::string& unnamed);
    // Two panels trade places in the stacking order; each keeps its spot.
    void Swap(size_t a, size_t b);
    // The panels there are to arrange, as if never touched, in the layout being edited.
    void Reset();

    bool Dirty() const;
    // Back to what was saved.
    void Discard();
    const ombra::HudLayout& Layout() const { return layout_; }
    // The edits made in an earlier HudEdit, over what is saved now.
    void Resume(const HudEdit& was);
    // `layout` is what is saved now; the edits may have gone on meanwhile.
    void Saved(ombra::HudLayout layout) { saved_ = std::move(layout); }

private:
    const ombra::HudGame*         FindOwn(const ombra::HudLayout& layout) const;
    std::vector<ombra::HudPanel>& Filled(ombra::HudLayout& layout, bool own) const;
    std::vector<ombra::HudPanel>& Edited() { return Filled(layout_, OnlyThisGame()); }
    ombra::HudLayout              Comparable(ombra::HudLayout layout) const;

    ombra::HudLayout               saved_, layout_;
    std::string                    game_;
    std::vector<Name>              panels_;
    std::optional<ombra::HudGame>  dropped_;  // the game's own, while turned off
};

}  // namespace ombra_ui
