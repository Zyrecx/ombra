#include "ombra/panel_layout.h"

#include "ombra/addon_path.h"
#include "ombra/util.h"

#include <algorithm>
#include <cmath>
#include <initializer_list>
#include <utility>

namespace ombra {

namespace {

using Type  = PanelNode::Type;
using Align = PanelNode::Align;

constexpr double kMinFont = 8, kMaxFont = 96;
constexpr size_t kMaxFontNameBytes = 64;

std::string Num(double v) {
    std::string s = std::to_string(v);
    s.erase(s.find_last_not_of('0') + 1);
    if (!s.empty() && s.back() == '.') s.pop_back();
    return s;
}

// Reads one object's fields, remembering the first mistake and which fields were known.
class Fields {
public:
    Fields(const JsonValue& obj, std::string where, std::string& error) : obj_(obj), where_(std::move(where)), error_(error) {}

    bool Ok() const { return error_.empty(); }
    std::string At(std::string_view key) const { return where_.empty() ? std::string(key) : where_ + "." + std::string(key); }
    void Fail(std::string_view key, const std::string& what) {
        if (error_.empty()) error_ = At(key) + " " + what;
    }
    const JsonValue* Take(std::string_view key) {
        known_.push_back(key);
        return obj_.Find(std::string(key));
    }
    void Number(std::string_view key, double min, double max, double& out) {
        const JsonValue* v = Take(key);
        if (!v) return;
        if (v->type != JsonValue::Type::Number || !std::isfinite(v->num) || v->num < min || v->num > max)
            Fail(key, "must be a number from " + Num(min) + " to " + Num(max));
        else
            out = v->num;
    }
    void Number(std::string_view key, double min, double max, std::optional<double>& out) {
        double v = 0;
        const bool given = obj_.Find(std::string(key)) != nullptr;
        Number(key, min, max, v);
        if (given && Ok()) out = v;
    }
    void Text(std::string_view key, size_t max_bytes, std::string& out) {
        const JsonValue* v = Take(key);
        if (!v) return;
        if (v->type != JsonValue::Type::String || v->str.size() > max_bytes || !OneLine(v->str)) Fail(key, "must be one line of text, at most " + std::to_string(max_bytes) + " bytes");
        else out = v->str;
    }
    void Bool(std::string_view key, bool& out) {
        const JsonValue* v = Take(key);
        if (!v) return;
        if (v->type != JsonValue::Type::Bool) Fail(key, "must be true or false");
        else out = v->b;
    }
    void Icon(std::string& out) {
        Text("icon", 32, out);
        if (Ok() && std::find(std::begin(kPanelIcons), std::end(kPanelIcons), out) == std::end(kPanelIcons))
            Fail("icon", "isn't one of Ombra's icons");
    }
    template <typename T>
    void Choice(std::string_view key, std::initializer_list<std::pair<std::string_view, T>> choices, T& out) {
        const JsonValue* v = Take(key);
        if (!v) return;
        std::string names;
        for (const auto& [name, value] : choices) {
            if (v->type == JsonValue::Type::String && v->str == name) {
                out = value;
                return;
            }
            names += (names.empty() ? "" : ", ") + std::string(name);
        }
        Fail(key, "must be one of " + names);
    }
    void Color(std::string_view key, PanelColor& out) {
        const JsonValue* v = Take(key);
        if (!v) return;
        if (v->type == JsonValue::Type::String) {
            using Kind = PanelColor::Kind;
            constexpr std::pair<std::string_view, Kind> kNames[] = {
                {"text", Kind::kText},       {"muted", Kind::kMuted},     {"accent", Kind::kAccent},
                {"success", Kind::kSuccess}, {"warning", Kind::kWarning}, {"danger", Kind::kDanger}};
            for (const auto& [name, kind] : kNames)
                if (v->str == name) {
                    out = {kind, 0};
                    return;
                }
            if (const std::optional<uint32_t> rgba = Hex(v->str)) {
                out = {Kind::kOwn, *rgba};
                return;
            }
        }
        Fail(key, "must be #rrggbb, #rrggbbaa, or one of text, muted, accent, success, warning, danger");
    }
    void Color(std::string_view key, std::optional<PanelColor>& out) {
        PanelColor c;
        const bool given = obj_.Find(std::string(key)) != nullptr;
        Color(key, c);
        if (given && Ok()) out = c;
    }
    // A misspelt field would otherwise just do nothing.
    void NothingElse() {
        // One mistake is told, so nothing is looked up past the first.
        for (auto it = obj_.obj.begin(); Ok() && it != obj_.obj.end(); ++it) {
            const std::string& key = it->first;
            const bool twice = std::any_of(obj_.obj.begin(), it, [&](const auto& earlier) { return earlier.first == key; });
            if (!twice && std::find(known_.begin(), known_.end(), key) != known_.end()) continue;
            std::string shown = key.substr(0, 32);
            std::replace_if(shown.begin(), shown.end(), [](unsigned char c) { return c < 0x20 || c > 0x7e; }, '?');
            Fail(shown, twice ? "is there twice" : "isn't a field here");
        }
    }

private:
    // Real UTF-8 without anything that ends a line or can't be seen.
    static bool OneLine(const std::string& s) {
        const std::wstring w = WideFromUtf8(s);
        // Bytes that aren't UTF-8 were replaced, so they don't come back the same.
        return NarrowUtf8(w) == s && std::none_of(w.begin(), w.end(), [](wchar_t c) {
            return c < 0x20 || (c >= 0x7f && c <= 0x9f) || c == 0x2028 || c == 0x2029;
        });
    }
    static std::optional<uint32_t> Hex(const std::string& s) {
        if ((s.size() != 7 && s.size() != 9) || s[0] != '#') return std::nullopt;
        uint32_t v = 0;
        for (const char c : std::string_view(s).substr(1)) {
            const int d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
            if (d < 0) return std::nullopt;
            v = v << 4 | static_cast<uint32_t>(d);
        }
        return s.size() == 7 ? v << 8 | 0xff : v;
    }

    const JsonValue&              obj_;
    const std::string             where_;
    std::string&                  error_;
    std::vector<std::string_view> known_;
};

// "@" and what AddonPictures makes: digits, '-', then a hash in hex.
bool GivenName(std::string_view s) {
    return s.size() >= 2 && s.size() <= 40 && s[0] == '@' && std::all_of(s.begin() + 1, s.end(), [](char c) {
        return (c >= 'a' && c <= 'f') || (c >= '0' && c <= '9') || c == '-';
    });
}

struct Counts {
    size_t                   nodes = 0, pictures = 0;
    std::vector<std::string> buttons;
};

constexpr std::pair<std::string_view, Type> kTypes[] = {
    {"row", Type::kRow}, {"column", Type::kColumn}, {"text", Type::kText},   {"icon", Type::kIcon},
    {"picture", Type::kPicture}, {"bar", Type::kBar}, {"graph", Type::kGraph}};

void ParseNode(const JsonValue& v, const std::string& where, int depth, Counts& counts, PanelNode& out, std::string& error) {
    if (v.type != JsonValue::Type::Object) {
        error = where + " must be an object";
        return;
    }
    if (++counts.nodes > kPanelMaxNodes) {
        error = "layout has more than " + std::to_string(kPanelMaxNodes) + " parts";
        return;
    }
    std::string_view type;
    // An icon and a text beside "button" are what is on it.
    const bool button = v.Find("button") != nullptr;
    if (button) {
        type     = "button";
        out.type = Type::kButton;
    }
    for (const auto& [name, t] : kTypes) {
        if (!v.Find(std::string(name)) || (button && (t == Type::kIcon || t == Type::kText))) continue;
        if (!type.empty()) {
            error = where + " is both \"" + std::string(type) + "\" and \"" + std::string(name) + "\"";
            return;
        }
        type     = name;
        out.type = t;
    }
    if (type.empty()) {
        error = where + " must have one of row, column, text, icon, picture, bar, graph, button";
        return;
    }
    Fields f(v, where, error);
    f.Number("grow", 0, 100, out.grow);
    f.Number("opacity", 0, 1, out.opacity);
    const auto corners = [&] {
        if (const JsonValue* radius = v.Find("radius"); radius && radius->type == JsonValue::Type::String)
            f.Choice<bool>("radius", {{"theme", true}}, out.theme_radius);
        else
            f.Number("radius", 0, 64, out.radius);
    };
    const auto size = [&](double min_width) {
        f.Number("width", min_width, kPanelMaxWidth, out.width);
        f.Number("height", 1, kPanelMaxHeight, out.height);
    };
    switch (out.type) {
        case Type::kRow:
        case Type::kColumn: {
            const JsonValue* list = f.Take(type);
            if (list->type != JsonValue::Type::Array) {
                f.Fail(type, "must be a list");
                return;
            }
            if (depth >= kPanelMaxDepth) {
                f.Fail(type, "is nested more than " + std::to_string(kPanelMaxDepth) + " deep");
                return;
            }
            if (out.type == Type::kColumn) out.align = Align::kStart;
            f.Number("gap", 0, 64, out.gap);
            f.Number("pad", 0, 64, out.pad);
            corners();
            f.Color("background", out.background);
            f.Choice<Align>("align", {{"start", Align::kStart}, {"center", Align::kCenter}, {"end", Align::kEnd}, {"stretch", Align::kStretch}},
                            out.align);
            for (size_t i = 0; i < list->arr.size() && f.Ok(); ++i)
                ParseNode(list->arr[i], f.At(type) + "[" + std::to_string(i) + "]", depth + 1, counts, out.children.emplace_back(), error);
            break;
        }
        case Type::kText:
            f.Text("text", kPanelMaxTextBytes, out.text);
            f.Text("font", kMaxFontNameBytes, out.font);
            f.Number("size", kMinFont, kMaxFont, out.size);
            f.Choice<int>("weight", {{"normal", 400}, {"medium", 500}, {"semibold", 600}, {"bold", 700}}, out.weight);
            f.Number("min_width", 0, kPanelMaxWidth, out.min_width);
            f.Number("max_width", 1, kPanelMaxWidth, out.max_width);
            if (out.max_width > 0 && out.max_width < out.min_width) f.Fail("max_width", "must be at least min_width");
            f.Choice<Align>("align", {{"start", Align::kStart}, {"center", Align::kCenter}, {"end", Align::kEnd}}, out.text_align);
            f.Color("color", out.color);
            break;
        case Type::kIcon:
            f.Icon(out.icon);
            out.size = 16;
            f.Number("size", kMinFont, kMaxFont, out.size);
            f.Color("color", out.color);
            break;
        case Type::kPicture: {
            const JsonValue* path = f.Take("picture");
            std::optional<std::string> file;
            if (path->type == JsonValue::Type::String && path->str.starts_with('@')) {
                if (GivenName(path->str)) file = path->str;
            } else if (path->type == JsonValue::Type::String) {
                file = AddonFilePath(path->str, ".png");
            }
            if (!file && path->type == JsonValue::Type::String && path->str.starts_with('@'))
                f.Fail("picture", "isn't a name Ombra gave: use the one \"picture\" (AddPicture) answered with");
            else if (!file) f.Fail("picture", "must be a relative path to a .png inside the add-on's folder");
            else out.picture = *file;
            if (++counts.pictures > kPanelMaxPictures) f.Fail("picture", "is one more than the " + std::to_string(kPanelMaxPictures) + " a panel may have");
            out.width = out.height = 24;
            size(1);
            corners();
            break;
        }
        case Type::kBar:
            f.Number("bar", 0, 1, out.value);
            out.color.kind = PanelColor::Kind::kAccent;
            out.height     = 6;
            size(0);
            f.Color("color", out.color);
            f.Color("track", out.track);
            break;
        case Type::kGraph: {
            const JsonValue* list  = f.Take("graph");
            const bool       fits  = list->type == JsonValue::Type::Array && list->arr.size() <= kPanelMaxGraphPoints;
            bool             valid = fits;
            for (size_t i = 0; valid && i < list->arr.size(); ++i) {
                valid = list->arr[i].type == JsonValue::Type::Number && std::abs(list->arr[i].num) <= 1e9;
                out.points.push_back(list->arr[i].num);
            }
            if (!valid) f.Fail("graph", "must be a list of at most " + std::to_string(kPanelMaxGraphPoints) + " numbers");
            out.color.kind = PanelColor::Kind::kAccent;
            out.height     = 32;
            size(0);
            f.Color("color", out.color);
            f.Number("min", -1e9, 1e9, out.low);
            f.Number("max", -1e9, 1e9, out.high);
            if (f.Ok() && out.low && out.high && *out.low >= *out.high) f.Fail("max", "must be more than min");
            break;
        }
        case Type::kButton: {
            f.Text("button", 32, out.button);
            if (f.Ok() && !ValidPanelId(out.button)) f.Fail("button", "must be its name: 1-32 of a-z, 0-9, - and _");
            if (std::find(counts.buttons.begin(), counts.buttons.end(), out.button) != counts.buttons.end())
                f.Fail("button", "has the name of another button in this panel");
            counts.buttons.push_back(out.button);
            if (counts.buttons.size() > kPanelMaxButtons)
                f.Fail("button", "is one more than the " + std::to_string(kPanelMaxButtons) + " a panel may have");
            if (v.Find("icon")) f.Icon(out.icon);
            f.Text("text", kPanelMaxTextBytes, out.text);
            if (out.icon.empty() && out.text.empty()) f.Fail("button", "needs an icon or a text");
            out.size   = out.text.empty() ? 16 : 14;
            out.weight = 500;
            f.Number("size", kMinFont, kMaxFont, out.size);
            f.Bool("enabled", out.enabled);
            f.Bool("primary", out.primary);
            f.Color("color", out.color);
            if (out.primary && v.Find("color")) f.Fail("color", "doesn't go with primary, which brings its own");
            break;
        }
    }
    f.NothingElse();
}

}  // namespace

bool ValidPanelId(std::string_view id) {
    return !id.empty() && id.size() <= 32 && std::all_of(id.begin(), id.end(), [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_';
    });
}

std::optional<PanelLayout> ParsePanelLayout(const JsonValue& panel, std::string& error) {
    error.clear();
    PanelLayout out;
    Fields      f(panel, "", error);
    // What every request carries.
    f.Take("type");
    f.Take("id");
    const JsonValue* id = f.Take("panel");
    if (!id || id->type != JsonValue::Type::String || !ValidPanelId(id->str)) f.Fail("panel", "must be 1-32 of a-z, 0-9, - and _");
    else out.id = id->str;
    f.Color("background", out.background);
    f.Number("radius", 0, 64, out.radius);
    f.Number("pad", 0, 64, out.pad);
    if (out.background) out.opacity = 1;  // that colour can carry its own
    f.Number("opacity", 0, 1, out.opacity);
    f.Text("font", kMaxFontNameBytes, out.font);
    const JsonValue* layout = f.Take("layout");
    f.NothingElse();
    if (!layout) f.Fail("layout", "is missing");
    Counts counts;
    if (f.Ok()) ParseNode(*layout, "layout", 0, counts, out.root, error);
    if (!f.Ok()) return std::nullopt;
    return out;
}

std::vector<std::string> GivenPictures(const PanelLayout& layout) {
    std::vector<std::string> out;
    const auto               add = [&](const auto& self, const PanelNode& n) -> void {
        if (!n.picture.empty() && n.picture[0] == '@' && std::find(out.begin(), out.end(), n.picture) == out.end()) out.push_back(n.picture);
        for (const PanelNode& child : n.children) self(self, child);
    };
    add(add, layout.root);
    return out;
}

const PanelNode* FindPanelButton(const PanelLayout& layout, std::string_view id) {
    const auto find = [&](const auto& self, const PanelNode& n) -> const PanelNode* {
        if (n.opacity <= 0) return nullptr;
        if (n.type == Type::kButton) return n.enabled && n.button == id ? &n : nullptr;
        for (const PanelNode& child : n.children)
            if (const PanelNode* found = self(self, child)) return found;
        return nullptr;
    };
    return find(find, layout.root);
}

void SetCardOpacity(PanelLayout& layout, double opacity) {
    layout.opacity = opacity;
    if (layout.background) layout.background->rgba |= 0xFF;
}

}  // namespace ombra
