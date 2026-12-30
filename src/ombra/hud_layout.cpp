#include "ombra/hud_layout.h"

#include "ombra/panel_layout.h"
#include "ombra/util.h"

#include <algorithm>
#include <iterator>
#include <set>

namespace ombra {

namespace {

using Type = JsonValue::Type;

constexpr size_t kMaxGames = 256, kMaxPanels = 256, kMaxNameBytes = 260;

constexpr const char* kSpots[] = {"top_left", "top_center", "top_right", "bottom_left", "bottom_center", "bottom_right"};
constexpr const char* kSizes[] = {"small", "medium", "large"};  // by HudSize

template <size_t N>
bool OneOf(const char* const (&names)[N], const std::string& s) {
    return std::find(std::begin(names), std::end(names), s) != std::end(names);
}

bool ValidatePanel(const JsonValue& p, std::string& err) {
    if (p.type != Type::Object) { err = "every panel must be an object"; return false; }
    const JsonValue *addon = p.Find("addon"), *id = p.Find("id");
    if (!addon || addon->type != Type::String || addon->str.empty() || addon->str.size() > kMaxNameBytes) {
        err = "each panel needs its add-on's id as \"addon\"";
        return false;
    }
    if (!id || id->type != Type::String || !ValidPanelId(id->str)) {
        err = "each panel needs its name as \"id\"";
        return false;
    }
    if (const JsonValue* spot = p.Find("spot"); spot && (spot->type != Type::String || !OneOf(kSpots, spot->str))) {
        err = "\"spot\" must be one of: top_left|top_center|top_right|bottom_left|bottom_center|bottom_right";
        return false;
    }
    for (const char* key : {"attached", "in_clips", "hidden", "always", "display_alike"})
        if (const JsonValue* b = p.Find(key); b && b->type != Type::Bool) {
            err = "\"" + std::string(key) + "\", if present, must be a bool";
            return false;
        }
    if (const JsonValue* size = p.Find("size"); size && (size->type != Type::String || !OneOf(kSizes, size->str))) {
        err = "\"size\" must be one of: small|medium|large";
        return false;
    }
    if (const JsonValue* o = p.Find("opacity"); o && (o->type != Type::Number || !(o->num >= 0 && o->num <= 1))) {
        err = "\"opacity\", if present, must be a number from 0 to 1";
        return false;
    }
    if (const JsonValue* o = p.Find("content_opacity");
        o && (o->type != Type::Number || !(o->num >= kHudContentOpacityMin && o->num <= 1))) {
        err = "\"content_opacity\", if present, must be a number from 0.1 to 1";
        return false;
    }
    for (const char* key : {"display", "display_name"})
        if (const JsonValue* d = p.Find(key); d && (d->type != Type::String || d->str.empty() || d->str.size() > kMaxNameBytes)) {
            err = "\"" + std::string(key) + "\", if present, must be text of 1 to 260 bytes";
            return false;
        }
    return true;
}

}  // namespace

bool SameHudGame(std::string_view a, std::string_view b) {
    return SameIgnoringCase(WideFromUtf8(std::string(a)), WideFromUtf8(std::string(b)));
}

double HudScale(HudSize size) {
    switch (size) {
        case HudSize::kSmall:  return 0.85;
        case HudSize::kMedium: return 1.0;
        case HudSize::kLarge:  return 1.25;
    }
    return 1.0;
}

bool ValidateHudLayout(const JsonValue& v, std::string& err) {
    if (v.type != Type::Array || v.arr.size() > kMaxGames) { err = "must be an array of layouts"; return false; }
    std::vector<std::string> games;
    for (const JsonValue& g : v.arr) {
        if (g.type != Type::Object) { err = "every layout must be an object"; return false; }
        const JsonValue *game = g.Find("game"), *panels = g.Find("panels");
        if (!game || game->type != Type::String || game->str.size() > kMaxNameBytes ||
            game->str.find_first_of("\\/") != std::string::npos) {
            err = "each layout needs \"game\", an exe's name or \"\" for all games";
            return false;
        }
        if (std::any_of(games.begin(), games.end(), [&](const std::string& s) { return SameHudGame(s, game->str); })) {
            err = "a game has two layouts";
            return false;
        }
        games.push_back(game->str);
        if (!panels || panels->type != Type::Array || panels->arr.size() > kMaxPanels) {
            err = "each layout needs an array \"panels\"";
            return false;
        }
        std::set<std::pair<std::string, std::string>> seen;
        for (const JsonValue& p : panels->arr) {
            if (!ValidatePanel(p, err)) return false;
            if (!seen.emplace(p.Find("addon")->str, p.Find("id")->str).second) {
                err = "a layout names one panel twice";
                return false;
            }
        }
    }
    return true;
}

HudLayout ParseHudLayout(const JsonValue& v) {
    HudLayout   out;
    std::string err;
    if (!ValidateHudLayout(v, err)) return out;
    for (const JsonValue& g : v.arr) {
        HudGame& game = out.emplace_back();
        game.game     = g.Find("game")->str;
        for (const JsonValue& p : g.Find("panels")->arr) {
            HudPanel& panel = game.panels.emplace_back();
            panel.addon     = p.Find("addon")->str;
            panel.id        = p.Find("id")->str;
            if (const JsonValue* f = p.Find("spot")) panel.spot = f->str;
            if (const JsonValue* f = p.Find("attached")) panel.attached = f->b;
            if (const JsonValue* f = p.Find("in_clips")) panel.in_clips = f->b;
            if (const JsonValue* f = p.Find("hidden")) panel.hidden = f->b;
            if (const JsonValue* f = p.Find("always")) panel.always = f->b;
            if (const JsonValue* f = p.Find("size"))
                panel.size = static_cast<HudSize>(std::find(std::begin(kSizes), std::end(kSizes), f->str) - std::begin(kSizes));
            if (const JsonValue* f = p.Find("opacity")) panel.opacity = f->num;
            if (const JsonValue* f = p.Find("content_opacity")) panel.content_opacity = f->num;
            if (const JsonValue* f = p.Find("display")) panel.display = f->str;
            if (const JsonValue* f = p.Find("display_alike")) panel.display_alike = f->b;
            if (const JsonValue* f = p.Find("display_name")) panel.display_name = f->str;
        }
    }
    return out;
}

JsonValue SerializeHudLayout(const HudLayout& layout) {
    JsonValue out = JsonValue::MakeArray();
    for (const HudGame& game : layout) {
        JsonValue panels = JsonValue::MakeArray();
        for (const HudPanel& panel : game.panels) {
            JsonValue p = JsonValue::MakeObject();
            p.Set("addon", JsonValue::MakeStr(panel.addon));
            p.Set("id", JsonValue::MakeStr(panel.id));
            if (!panel.spot.empty()) p.Set("spot", JsonValue::MakeStr(panel.spot));
            p.Set("attached", JsonValue::MakeBool(panel.attached));
            p.Set("in_clips", JsonValue::MakeBool(panel.in_clips));
            p.Set("hidden", JsonValue::MakeBool(panel.hidden));
            if (panel.always) p.Set("always", JsonValue::MakeBool(true));
            p.Set("size", JsonValue::MakeStr(kSizes[static_cast<size_t>(panel.size)]));
            if (panel.opacity) p.Set("opacity", JsonValue::MakeNum(*panel.opacity));
            if (panel.content_opacity) p.Set("content_opacity", JsonValue::MakeNum(*panel.content_opacity));
            if (!panel.display.empty()) p.Set("display", JsonValue::MakeStr(panel.display));
            if (!panel.display.empty() && panel.display_alike) p.Set("display_alike", JsonValue::MakeBool(true));
            if (!panel.display.empty() && !panel.display_name.empty()) p.Set("display_name", JsonValue::MakeStr(panel.display_name));
            panels.arr.push_back(std::move(p));
        }
        JsonValue g = JsonValue::MakeObject();
        g.Set("game", JsonValue::MakeStr(game.game));
        g.Set("panels", std::move(panels));
        out.arr.push_back(std::move(g));
    }
    return out;
}

std::vector<HudPlace> ArrangeHud(const HudLayout& layout, std::string_view game,
                                 const std::vector<std::pair<std::string, std::string>>& up) {
    std::vector<HudPlace> out;
    std::vector<bool>     placed(up.size(), false);
    const auto            place = [&](const HudGame& g) {
        for (const HudPanel& p : g.panels)
            for (size_t i = 0; i < up.size(); ++i)
                if (!placed[i] && up[i].first == p.addon && up[i].second == p.id) {
                    placed[i] = true;
                    out.push_back({i, p});
                }
    };
    if (!game.empty())
        for (const HudGame& g : layout)
            if (!g.game.empty() && SameHudGame(g.game, game)) place(g);
    for (const HudGame& g : layout)
        if (g.game.empty()) place(g);
    for (size_t i = 0; i < up.size(); ++i) {
        if (placed[i]) continue;
        HudPlace last{i, {}};
        last.how.addon = up[i].first;
        last.how.id    = up[i].second;
        out.push_back(std::move(last));
    }
    for (HudPlace& p : out) {
        p.how.always = false;
        for (const HudGame& g : layout)
            if (g.game.empty())
                for (const HudPanel& all : g.panels)
                    if (all.addon == p.how.addon && all.id == p.how.id) p.how.always = all.always;
    }
    return out;
}

bool HudAlways(const HudLayout& layout, std::string_view addon, std::string_view id) {
    for (const HudGame& g : layout)
        if (g.game.empty())
            for (const HudPanel& p : g.panels)
                if (p.addon == addon && p.id == id) return p.always && !p.hidden;
    return false;
}

}  // namespace ombra
