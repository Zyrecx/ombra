#include "ombra/addon_manifest.h"

#include "ombra/addon_path.h"

#include "ombra/app_name.h"
#include "ombra/json.h"
#include "ombra/log.h"
#include "ombra/panel_layout.h"
#include "ombra/paths.h"
#include "ombra/protocol.h"
#include "ombra/util.h"
#include "ombra/version.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <string_view>

namespace ombra {

namespace {

namespace fs = std::filesystem;

constexpr size_t kDescriptionMaxBytes = 500;
constexpr size_t kGameMaxChars        = 260;
constexpr size_t kListMax             = 32;  // clip actions, games

struct ScopeName {
    AddonScope  scope;
    const char* name;
};
constexpr ScopeName kScopeNames[] = {
    {AddonScope::kClips, "clips"},          {AddonScope::kRecording, "recording"},
    {AddonScope::kObserve, "observe"},      {AddonScope::kControl, "control"},
    {AddonScope::kClipRead, "clip_read"},   {AddonScope::kClipWrite, "clip_write"},
    {AddonScope::kProgress, "progress"},    {AddonScope::kCs2Data, "cs2_data"},
    {AddonScope::kInternet, "internet"},    {AddonScope::kWindow, "window"},
    {AddonScope::kPerformance, "performance"}, {AddonScope::kPanels, "panels"},
    {AddonScope::kMedia, "media"},
};

struct TriggerName {
    AddonTrigger trigger;
    const char*  name;
};
constexpr TriggerName kTriggerNames[] = {
    {AddonTrigger::kClipAction, "clip_action"},
    {AddonTrigger::kClipSaved, "clip_saved"},
    {AddonTrigger::kGame, "game"},
    {AddonTrigger::kDesktop, "desktop"},
};

bool IsLowerAlnum(char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'); }

// A string field: absent -> "" (nullopt with `error` when required); wrong type -> nullopt with `error`.
std::optional<std::string> StringOf(const JsonValue& root, const char* key, std::string& error, bool required) {
    const JsonValue* v = root.Find(key);
    if (!v) {
        if (required) error = std::string("\"") + key + "\" is missing";
        return required ? std::nullopt : std::optional<std::string>(std::string());
    }
    if (v->type != JsonValue::Type::String) {
        error = std::string("\"") + key + "\" must be a string";
        return std::nullopt;
    }
    return v->str;
}

// "icon" as a path inside the folder. A mistake only costs the add-on its picture: a warning.
void ParseIcon(const JsonValue& root, AddonManifest& m) {
    const JsonValue* icon = root.Find("icon");
    if (!icon) return;
    std::optional<std::string> path;
    if (icon->type == JsonValue::Type::String) path = AddonFilePath(icon->str, ".png");
    if (path) m.icon = *path;
    else m.warnings.push_back("\"icon\" must be a relative path to a .png inside the add-on's folder; left out");
}

// Leaves out a picture whose file in `dir` isn't one CheckAddonIcon takes.
void CheckIconFile(const std::wstring& dir, AddonManifest& m) {
    if (m.icon.empty()) return;
    const fs::path  path = AddonIconPath(dir, m);
    std::error_code ec;
    std::string     error;
    if (!fs::is_regular_file(path, ec)) {
        error = "\"icon\", " + m.icon + ", isn't in the folder";
    } else {
        const uintmax_t size = fs::file_size(path, ec);
        std::string     head(kAddonIconHeadBytes, '\0');
        std::ifstream   in(path, std::ios::binary);
        in.read(head.data(), static_cast<std::streamsize>(head.size()));
        head.resize(static_cast<size_t>(in.gcount()));
        if (!ec && CheckAddonIcon(head, size, error)) return;
        if (error.empty()) error = "\"icon\" can't be read";
    }
    m.warnings.push_back(error + "; left out");
    m.icon.clear();
}

constexpr size_t kSettingIdMaxChars      = 32;
constexpr size_t kSettingTextMaxBytes    = 300;   // a description, an info line
constexpr size_t kTextDefaultMaxLength   = 256;
constexpr size_t kTextMaxLength          = 1024;  // the most a text setting may declare
constexpr size_t kLanguageCodeMaxChars   = 16;

// Lowercase letters, digits and '_', starting with a letter: a JSON key every language reads as is.
bool ValidSettingId(const std::string& id) {
    if (id.empty() || id.size() > kSettingIdMaxChars || !(id[0] >= 'a' && id[0] <= 'z')) return false;
    for (char c : id)
        if (!IsLowerAlnum(c) && c != '_') return false;
    return true;
}

// "de", "pt-BR", "zh-Hant": letters, then parts of letters and digits after hyphens.
bool ValidLanguageCode(const std::string& code) {
    if (code.size() < 2 || code.size() > kLanguageCodeMaxChars) return false;
    bool after_hyphen = true;
    for (size_t i = 0; i < code.size(); ++i) {
        const char c = code[i];
        if (c == '-') {
            if (after_hyphen) return false;
            after_hyphen = true;
        } else if (std::isalnum(static_cast<unsigned char>(c)) && (i > 1 || std::isalpha(static_cast<unsigned char>(c)))) {
            after_hyphen = false;
        } else {
            return false;
        }
    }
    return !after_hyphen;
}

bool OnStep(double value, const AddonSetting& s) {
    if (s.step <= 0) return true;
    const double steps = (value - s.min) / s.step;
    return std::abs(steps - std::round(steps)) < 1e-6;
}

bool PlainText(const std::string& text) {
    for (char c : text)
        if (static_cast<unsigned char>(c) < 0x20 || c == 0x7f) return false;
    return true;
}

// Whether `v` fits `s` as its value (never true for info).
bool FitsSetting(const AddonSetting& s, const JsonValue& v) {
    switch (s.kind) {
        case AddonSettingKind::kCheckbox: return v.type == JsonValue::Type::Bool;
        case AddonSettingKind::kNumber:
            return v.type == JsonValue::Type::Number && v.num >= s.min && v.num <= s.max && OnStep(v.num, s);
        case AddonSettingKind::kDropdown:
        case AddonSettingKind::kEvent:
            if (v.type != JsonValue::Type::String) return false;
            for (const AddonSettingOption& o : s.options)
                if (o.value == v.str) return true;
            return false;
        case AddonSettingKind::kText:
        case AddonSettingKind::kTemplate:  // a `{word}` that is no variable is text
            return v.type == JsonValue::Type::String && v.str.size() <= s.max_length && PlainText(v.str);
        case AddonSettingKind::kInfo: return false;
    }
    return false;
}

bool NumberField(const JsonValue& obj, const char* key, double& out) {
    const JsonValue* v = obj.Find(key);
    if (!v) return true;
    if (v->type != JsonValue::Type::Number || !std::isfinite(v->num)) return false;
    out = v->num;
    return true;
}

// A template's "variables", into `s.options`.
bool ParseVariables(const JsonValue& e, AddonSetting& s, const std::string& named, std::string& error) {
    const JsonValue* variables = e.Find("variables");
    if (!variables || variables->type != JsonValue::Type::Array || variables->arr.empty() || variables->arr.size() > kListMax) {
        error = named + "a template needs 1-" + std::to_string(kListMax) + " \"variables\"";
        return false;
    }
    const auto shown = [](const JsonValue* v) { return v && v->type == JsonValue::Type::String && ValidAppName(v->str); };
    for (const JsonValue& v : variables->arr) {
        const JsonValue *id = v.Find("id"), *title = v.Find("title"), *sample = v.Find("sample");
        if (!id || id->type != JsonValue::Type::String || !ValidSettingId(id->str) || !shown(title) || !shown(sample)) {
            error = named + "each variable needs an \"id\" (as a setting's), a \"title\" and a \"sample\" (1-64 visible bytes)";
            return false;
        }
        for (const AddonSettingOption& seen : s.options)
            if (seen.value == id->str) {
                error = named + "variable \"" + id->str + "\" is listed twice";
                return false;
            }
        s.options.push_back({id->str, title->str, sample->str});
    }
    return true;
}

// One entry of "settings"; nullopt with `error` naming it.
std::optional<AddonSetting> ParseSetting(const JsonValue& e, std::string& error) {
    AddonSetting s;
    const JsonValue* id = e.Find("id");
    if (e.type != JsonValue::Type::Object || !id || id->type != JsonValue::Type::String || !ValidSettingId(id->str)) {
        error = "each setting needs an \"id\": 1-" + std::to_string(kSettingIdMaxChars) +
                " lowercase letters, digits and '_', starting with a letter";
        return std::nullopt;
    }
    s.id = id->str;
    const std::string named = "setting \"" + s.id + "\": ";

    const JsonValue* type = e.Find("type");
    const std::string kind = type && type->type == JsonValue::Type::String ? type->str : std::string();
    if (kind == "checkbox") s.kind = AddonSettingKind::kCheckbox;
    else if (kind == "number") s.kind = AddonSettingKind::kNumber;
    else if (kind == "dropdown") s.kind = AddonSettingKind::kDropdown;
    else if (kind == "text") s.kind = AddonSettingKind::kText;
    else if (kind == "template") s.kind = AddonSettingKind::kTemplate;
    else if (kind == "info") s.kind = AddonSettingKind::kInfo;
    else if (kind == "event") {
        s.kind    = AddonSettingKind::kEvent;
        s.options = {{"off", "Off"}, {"marker", "Marker"}, {"clip", "Clip"}};
    } else if (kind == "password" || kind == "file" || kind == "folder") {
        error = named + "\"" + kind + "\" settings aren't supported yet";
        return std::nullopt;
    } else {
        error = named + "\"type\" must be checkbox, number, dropdown, text, template, event or info";
        return std::nullopt;
    }

    const bool        info  = s.kind == AddonSettingKind::kInfo;
    const JsonValue*  title = e.Find("title");
    if (!title || title->type != JsonValue::Type::String ||
        !ValidShownText(title->str, info ? kSettingTextMaxBytes : kAppNameMaxBytes)) {
        error = named + "\"title\" must be 1-" + std::to_string(info ? kSettingTextMaxBytes : kAppNameMaxBytes) +
                " bytes of visible text";
        return std::nullopt;
    }
    s.title = title->str;
    if (const JsonValue* d = e.Find("description")) {
        if (d->type != JsonValue::Type::String || (!d->str.empty() && !ValidShownText(d->str, kSettingTextMaxBytes))) {
            error = named + "\"description\" must be at most " + std::to_string(kSettingTextMaxBytes) + " bytes of text";
            return std::nullopt;
        }
        s.description = d->str;
    }
    if (info) return s;

    if (s.kind == AddonSettingKind::kNumber) {
        bool has_range = e.Find("min") && e.Find("max");
        if (!has_range || !NumberField(e, "min", s.min) || !NumberField(e, "max", s.max) ||
            !NumberField(e, "step", s.step) || !(s.min < s.max) || s.step < 0 || s.step > s.max - s.min) {
            error = named + "a number needs \"min\" below \"max\", and a \"step\" (if any) from 0 to their distance";
            return std::nullopt;
        }
    } else if (s.kind == AddonSettingKind::kDropdown) {
        const JsonValue* options = e.Find("options");
        if (!options || options->type != JsonValue::Type::Array || options->arr.empty() || options->arr.size() > kListMax) {
            error = named + "a dropdown needs 1-" + std::to_string(kListMax) + " \"options\"";
            return std::nullopt;
        }
        for (const JsonValue& o : options->arr) {
            const JsonValue* value = o.Find("value");
            const JsonValue* otitle = o.Find("title");
            if (!value || value->type != JsonValue::Type::String || !ValidSettingId(value->str) || !otitle ||
                otitle->type != JsonValue::Type::String || !ValidAppName(otitle->str)) {
                error = named + "each option needs a \"value\" (as a setting's id) and a \"title\" (1-64 visible bytes)";
                return std::nullopt;
            }
            for (const AddonSettingOption& seen : s.options)
                if (seen.value == value->str) {
                    error = named + "option \"" + value->str + "\" is listed twice";
                    return std::nullopt;
                }
            s.options.push_back({value->str, otitle->str});
        }
    } else if (s.kind == AddonSettingKind::kText || s.kind == AddonSettingKind::kTemplate) {
        if (s.kind == AddonSettingKind::kTemplate && !ParseVariables(e, s, named, error)) return std::nullopt;
        double length = static_cast<double>(kTextDefaultMaxLength);
        if (!NumberField(e, "max_length", length) || length < 1 || length > static_cast<double>(kTextMaxLength) ||
            length != std::floor(length)) {
            error = named + "\"max_length\" must be a whole number from 1 to " + std::to_string(kTextMaxLength);
            return std::nullopt;
        }
        s.max_length = static_cast<size_t>(length);
        if (const JsonValue* req = e.Find("required")) {
            if (req->type != JsonValue::Type::Bool) {
                error = named + "\"required\" must be true or false";
                return std::nullopt;
            }
            s.required = req->b;
        }
    } else if (s.kind == AddonSettingKind::kEvent) {
        if (const JsonValue* marks = e.Find("kind")) {
            const auto marker = marks->type == JsonValue::Type::String ? ParseMarkerType(marks->str) : std::nullopt;
            if (!marker) {
                error = named + "\"kind\" must be one of the marker request's kinds";
                return std::nullopt;
            }
            s.marker = *marker;
        }
        if (const JsonValue* important = e.Find("important")) {
            if (important->type != JsonValue::Type::Bool) {
                error = named + "\"important\" must be true or false";
                return std::nullopt;
            }
            s.important = important->b;
        }
    }

    // A text or template may start empty; everything else has a value from the start.
    const JsonValue* def = e.Find("default");
    if (!def && (s.kind == AddonSettingKind::kText || s.kind == AddonSettingKind::kTemplate)) {
        s.def = JsonValue::MakeStr("");
    } else if (!def || !FitsSetting(s, *def)) {
        error = named + "\"default\" is missing or doesn't fit the setting";
        return std::nullopt;
    } else {
        s.def = *def;
    }
    return s;
}

// "panels", once `m` has its scopes.
bool ParsePanels(const JsonValue& list, AddonManifest& m, std::string& error) {
    if (!HasScope(m.scopes, AddonScope::kPanels)) {
        error = "\"panels\" needs the \"panels\" scope";
        return false;
    }
    if (list.type != JsonValue::Type::Array || list.arr.size() > kListMax) {
        error = "\"panels\" must be a list of at most " + std::to_string(kListMax) + " panels";
        return false;
    }
    for (const JsonValue& e : list.arr) {
        const JsonValue *id = e.Find("id"), *title = e.Find("title");
        if (!id || id->type != JsonValue::Type::String || !ValidPanelId(id->str) || !title ||
            title->type != JsonValue::Type::String || !ValidAppName(title->str)) {
            error = "each panel needs an \"id\" (1-32 of a-z, 0-9, - and _) and a \"title\" (1-64 visible bytes)";
            return false;
        }
        if (std::any_of(m.panels.begin(), m.panels.end(), [&](const AddonPanel& p) { return p.id == id->str; })) {
            error = "panel \"" + id->str + "\" is listed twice";
            return false;
        }
        AddonPanel panel{id->str, title->str, {}};
        // Only seen while arranging, so a mistake in it costs the sample, not the add-on.
        if (const JsonValue* sample = e.Find("sample")) {
            std::string why = "must be an object";
            if (sample->type == JsonValue::Type::Object) {
                panel.sample = *sample;
                std::erase_if(panel.sample.obj, [](const auto& f) { return f.first == "type" || f.first == "id"; });  // a pasted request's
                panel.sample.Set("panel", JsonValue::MakeStr(panel.id));
                if (const auto layout = ParsePanelLayout(panel.sample, why))
                    why = GivenPictures(*layout).empty() ? "" : "its pictures must be files in the add-on's folder";
            }
            if (!why.empty()) {
                panel.sample = {};
                m.warnings.push_back("panel \"" + panel.id + "\" has a sample Ombra can't draw: " + why);
            }
        }
        m.panels.push_back(std::move(panel));
    }
    return true;
}

// "game_settings", once `m` has its games and settings.
bool ParseGameSettings(const JsonValue& list, AddonManifest& m, std::string& error) {
    if (list.type != JsonValue::Type::Array || list.arr.size() > kListMax) {
        error = "\"game_settings\" must be a list of at most " + std::to_string(kListMax) + " games";
        return false;
    }
    const auto text = [](const JsonValue& e, const char* key) {
        const JsonValue* v = e.Find(key);
        return v && v->type == JsonValue::Type::String ? v->str : std::string();
    };
    std::vector<std::string> used;  // ids some game already has
    const auto claim = [&](const std::string& id) {
        if (std::find(used.begin(), used.end(), id) != used.end()) return false;
        used.push_back(id);
        return true;
    };
    const auto setting = [&](const std::string& id) -> const AddonSetting* {
        for (const AddonSetting& s : m.settings)
            if (s.id == id) return &s;
        return nullptr;
    };
    for (const JsonValue& e : list.arr) {
        AddonGameSettings g;
        g.game = text(e, "game");
        const auto declared = std::find_if(m.games.begin(), m.games.end(), [&](const std::string& name) {
            return SameIgnoringCase(name, g.game);
        });
        if (g.game == kAddonAnyGame || declared == m.games.end()) {
            error = "each of \"game_settings\" needs a \"game\" that \"games\" names";
            return false;
        }
        const std::string named = "game \"" + g.game + "\": ";
        for (const AddonGameSettings& seen : m.game_settings)
            if (SameIgnoringCase(seen.game, g.game)) {
                error = named + "listed twice in \"game_settings\"";
                return false;
            }
        g.title = text(e, "title");
        if (!ValidAppName(g.title)) {
            error = named + "\"title\" must be 1-64 bytes of visible text";
            return false;
        }
        g.name = g.title;
        if (const JsonValue* d = e.Find("description")) {
            if (d->type != JsonValue::Type::String || (!d->str.empty() && !ValidShownText(d->str, kDescriptionMaxBytes))) {
                error = named + "\"description\" must be at most " + std::to_string(kDescriptionMaxBytes) + " bytes of text";
                return false;
            }
            g.description = d->str;
        }
        g.switch_id = text(e, "switch");
        const AddonSetting* sw = setting(g.switch_id);
        if (!sw || sw->kind != AddonSettingKind::kCheckbox || !claim(g.switch_id)) {
            error = named + "\"switch\" must be the \"id\" of a checkbox setting only this game has";
            return false;
        }
        const JsonValue* ids = e.Find("settings");
        if (ids && ids->type != JsonValue::Type::Array) {
            error = named + "\"settings\" must be a list of setting ids";
            return false;
        }
        for (const JsonValue& id : ids ? ids->arr : std::vector<JsonValue>{}) {
            if (id.type != JsonValue::Type::String || !setting(id.str) || !claim(id.str)) {
                error = named + "each of its \"settings\" must be the \"id\" of a setting no other game has";
                return false;
            }
            // It would keep the add-on from every other game too, even with this one switched off.
            if (setting(id.str)->required) {
                error = named + "\"" + id.str + "\" can't be \"required\"";
                return false;
            }
            g.settings.push_back(id.str);
        }
        m.game_settings.push_back(std::move(g));
    }
    return true;
}

// A shown string of an l10n entry into `out`; text that wouldn't pass where the manifest's own does
// is dropped with a warning naming `what`.
void L10nText(const JsonValue& v, size_t max_bytes, std::string& out, const std::string& what,
              std::vector<std::string>& warnings) {
    if (v.type == JsonValue::Type::String && ValidShownText(v.str, max_bytes)) out = v.str;
    else warnings.push_back("l10n " + what + " isn't valid text; left out");
}
void L10nString(const JsonValue& obj, const char* key, size_t max_bytes, std::string& out, const std::string& where,
                std::vector<std::string>& warnings) {
    if (const JsonValue* v = obj.Find(key)) L10nText(*v, max_bytes, out, where + "\"" + key + "\"", warnings);
}

void ParseL10n(const JsonValue& l10n, AddonManifest& m) {
    if (l10n.type != JsonValue::Type::Object) {
        m.warnings.push_back("\"l10n\" isn't an object of languages; left out");
        return;
    }
    for (const auto& [code, entry] : l10n.obj) {
        if (!ValidLanguageCode(code) || entry.type != JsonValue::Type::Object) {
            m.warnings.push_back("l10n \"" + code + "\" isn't a language code with an object; left out");
            continue;
        }
        AddonText t;
        const std::string at = "\"" + code + "\" ";
        L10nString(entry, "name", kAppNameMaxBytes, t.name, at, m.warnings);
        L10nString(entry, "description", kDescriptionMaxBytes, t.description, at, m.warnings);
        if (const JsonValue* actions = entry.Find("clip_actions"); actions && actions->type == JsonValue::Type::Object) {
            for (const auto& [aid, title] : actions->obj) {
                if (std::none_of(m.clip_actions.begin(), m.clip_actions.end(),
                                 [&](const AddonClipAction& a) { return a.id == aid; })) {
                    m.warnings.push_back("l10n " + at + "names clip action \"" + aid + "\", which isn't declared");
                    continue;
                }
                std::string text;
                L10nText(title, kAppNameMaxBytes, text, at + "clip action \"" + aid + "\"", m.warnings);
                if (!text.empty()) t.clip_actions[aid] = text;
            }
        }
        if (const JsonValue* settings = entry.Find("settings"); settings && settings->type == JsonValue::Type::Object) {
            for (const auto& [sid, st] : settings->obj) {
                const auto declared = std::find_if(m.settings.begin(), m.settings.end(),
                                                   [&](const AddonSetting& s) { return s.id == sid; });
                if (declared == m.settings.end() || st.type != JsonValue::Type::Object) {
                    m.warnings.push_back("l10n " + at + "names setting \"" + sid + "\", which isn't declared");
                    continue;
                }
                AddonSettingText text;
                const std::string where = at + "setting \"" + sid + "\" ";
                L10nString(st, "title", declared->kind == AddonSettingKind::kInfo ? kSettingTextMaxBytes : kAppNameMaxBytes,
                           text.title, where, m.warnings);
                L10nString(st, "description", kSettingTextMaxBytes, text.description, where, m.warnings);
                const bool is_template = declared->kind == AddonSettingKind::kTemplate;
                if (const JsonValue* options = st.Find(is_template ? "variables" : "options");
                    options && options->type == JsonValue::Type::Object) {
                    for (const auto& [value, title] : options->obj) {
                        std::string otitle;
                        L10nText(title, kAppNameMaxBytes, otitle, where + (is_template ? "variable \"" : "option \"") + value + "\"", m.warnings);
                        if (!otitle.empty()) text.options[value] = otitle;
                    }
                }
                t.settings[sid] = std::move(text);
            }
        }
        if (const JsonValue* games = entry.Find("game_settings"); games && games->type == JsonValue::Type::Object) {
            for (const auto& [exe, gt] : games->obj) {
                const auto declared = std::find_if(m.game_settings.begin(), m.game_settings.end(), [&](const AddonGameSettings& g) {
                    return SameIgnoringCase(g.game, exe);
                });
                if (declared == m.game_settings.end() || gt.type != JsonValue::Type::Object) {
                    m.warnings.push_back("l10n " + at + "names game \"" + exe + "\", which \"game_settings\" doesn't");
                    continue;
                }
                AddonSettingText  text;
                const std::string where = at + "game \"" + exe + "\" ";
                L10nString(gt, "title", kAppNameMaxBytes, text.title, where, m.warnings);
                L10nString(gt, "description", kDescriptionMaxBytes, text.description, where, m.warnings);
                t.games[declared->game] = std::move(text);
            }
        }
        const JsonValue* panels = entry.Find("panels");
        if (panels && panels->type != JsonValue::Type::Object) {
            m.warnings.push_back("l10n " + at + "\"panels\" isn't an object of panels; left out");
        } else if (panels) {
            for (const auto& [pid, pt] : panels->obj) {
                if (std::none_of(m.panels.begin(), m.panels.end(), [&](const AddonPanel& p) { return p.id == pid; })) {
                    m.warnings.push_back("l10n " + at + "names panel \"" + pid + "\", which isn't declared");
                    continue;
                }
                if (pt.type != JsonValue::Type::Object) {
                    m.warnings.push_back("l10n " + at + "panel \"" + pid + "\" must be an object with a \"title\"; left out");
                    continue;
                }
                std::string title;
                L10nString(pt, "title", kAppNameMaxBytes, title, at + "panel \"" + pid + "\" ", m.warnings);
                if (!title.empty()) t.panels[pid] = std::move(title);
            }
        }
        m.l10n[code] = std::move(t);
    }
}

std::string ReadSmallFile(const std::wstring& path, bool& ok) {
    ok = false;
    std::error_code ec;
    const uintmax_t size = fs::file_size(path, ec);
    if (ec || size > kAddonManifestMaxBytes) return {};
    std::ifstream in(fs::path(path), std::ios::binary);
    if (!in) return {};
    std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    ok = !in.bad();
    return text;
}

}  // namespace

bool ValidAddonLanguageCode(const std::string& code) { return ValidLanguageCode(code); }

std::optional<AddonVersion> ParseAddonVersion(const std::string& text) {
    uint32_t parts[3]{};
    size_t   i = 0;
    for (int n = 0; n < 3; ++n) {
        if (n > 0) {
            if (i >= text.size() || text[i] != '.') return std::nullopt;
            ++i;
        }
        const size_t start = i;
        uint64_t     value = 0;
        while (i < text.size() && text[i] >= '0' && text[i] <= '9') {
            value = value * 10 + static_cast<uint64_t>(text[i] - '0');
            if (value > 0xFFFFFFFFull) return std::nullopt;
            ++i;
        }
        if (i == start || (i - start > 1 && text[start] == '0')) return std::nullopt;
        parts[n] = static_cast<uint32_t>(value);
    }
    if (i != text.size()) return std::nullopt;
    return AddonVersion{parts[0], parts[1], parts[2]};
}

std::string AddonVersionText(const AddonVersion& v) {
    return std::to_string(v.major) + "." + std::to_string(v.minor) + "." + std::to_string(v.patch);
}

bool ValidAddonId(const std::string& id) {
    if (id.empty() || id.size() > kAddonIdMaxChars) return false;
    bool after_separator = true;  // the start counts: no leading separator
    for (char c : id) {
        if (IsLowerAlnum(c)) {
            after_separator = false;
        } else if (c == '.' || c == '-') {
            if (after_separator) return false;
            after_separator = true;
        } else {
            return false;
        }
    }
    return !after_separator;
}

const char* AddonScopeName(AddonScope scope) {
    for (const ScopeName& s : kScopeNames)
        if (s.scope == scope) return s.name;
    return "?";
}

const AddonPlatform& ThisAddonPlatform() {
    static const AddonPlatform platform{kApiVersionMax, ParseAddonVersion(AppVersion()).value_or(AddonVersion{}),
                                        kApiVersionMin};
    return platform;
}

std::string AddonTooNew(int api, const std::optional<AddonVersion>& min_ombra, const AddonPlatform& platform) {
    if (const std::string needs = AddonNeedsOmbra(min_ombra, platform); !needs.empty()) return "it needs Ombra " + needs + " or newer";
    if (api > platform.api_max) return "it needs a newer Ombra";
    return {};
}

std::string AddonNeedsOmbra(const std::optional<AddonVersion>& min_ombra, const AddonPlatform& platform) {
    return min_ombra && *min_ombra > platform.ombra ? AddonVersionText(*min_ombra) : std::string();
}

bool AddonOutdated(int api, const AddonPlatform& platform) { return api < platform.api_min; }

// "api" and the optional "min_ombra".
static bool ParseNeeds(const JsonValue& root, int& api_out, std::optional<AddonVersion>& min_ombra_out, std::string& error) {
    const JsonValue* api = root.Find("api");
    if (!api || api->type != JsonValue::Type::Number || !(api->num >= 1 && api->num <= 1e6) ||
        api->num != static_cast<double>(static_cast<int>(api->num))) {
        error = "\"api\" must be the lowest Ombra API version the add-on needs, a whole number from 1";
        return false;
    }
    api_out = static_cast<int>(api->num);
    if (const JsonValue* min_ombra = root.Find("min_ombra")) {
        if (min_ombra->type == JsonValue::Type::String) min_ombra_out = ParseAddonVersion(min_ombra->str);
        if (!min_ombra_out) {
            error = "\"min_ombra\" must be the lowest Ombra version the add-on needs, as MAJOR.MINOR.PATCH";
            return false;
        }
    }
    return true;
}

// `too_new`: the manifest itself may be fine, for a newer Ombra.
static std::optional<AddonManifest> ParseManifest(const std::string& text, std::string& error,
                                                  const AddonPlatform& platform, bool& too_new) {
    JsonValue root;
    try {
        root = ParseJson(text);
    } catch (const std::string& err) {
        error = "not valid JSON: " + err;
        return std::nullopt;
    }
    if (root.type != JsonValue::Type::Object) {
        error = "the manifest must be a JSON object";
        return std::nullopt;
    }

    AddonManifest m;
    // First: what a newer Ombra added (a scope, a trigger) would otherwise be refused as a mistake.
    if (!ParseNeeds(root, m.api, m.min_ombra, error)) return std::nullopt;
    if (std::string why = AddonTooNew(m.api, m.min_ombra, platform); !why.empty()) {
        error   = std::move(why);
        too_new = true;
        return std::nullopt;
    }

    const std::optional<std::string> type = StringOf(root, "type", error, false);
    if (!type) return std::nullopt;
    if (*type == "skin") {
        error = "skins aren't supported yet";
        return std::nullopt;
    }
    if (!type->empty() && *type != "addon") {
        error = "\"type\" must be \"addon\" or \"skin\"";
        return std::nullopt;
    }

    const std::optional<std::string> id = StringOf(root, "id", error, true);
    if (!id) return std::nullopt;
    if (!ValidAddonId(*id)) {
        error = "\"id\" must be 1-" + std::to_string(kAddonIdMaxChars) +
                " lowercase letters and digits, in parts joined by single dots or hyphens";
        return std::nullopt;
    }
    m.id = *id;

    const std::optional<std::string> name = StringOf(root, "name", error, true);
    if (!name) return std::nullopt;
    if (!ValidAppName(*name)) {
        error = "\"name\" must be 1-64 bytes of visible UTF-8 without spaces at the ends";
        return std::nullopt;
    }
    m.name = *name;

    const std::optional<std::string> version = StringOf(root, "version", error, true);
    if (!version) return std::nullopt;
    const std::optional<AddonVersion> parsed_version = ParseAddonVersion(*version);
    if (!parsed_version) {
        error = "\"version\" must be MAJOR.MINOR.PATCH";
        return std::nullopt;
    }
    m.version = *parsed_version;

    const std::optional<std::string> author = StringOf(root, "author", error, true);
    if (!author) return std::nullopt;
    if (!ValidAppName(*author)) {
        error = "\"author\" must be 1-64 bytes of visible UTF-8 without spaces at the ends";
        return std::nullopt;
    }
    m.author = *author;

    const std::optional<std::string> description = StringOf(root, "description", error, false);
    if (!description) return std::nullopt;
    if (description->size() > kDescriptionMaxBytes) {
        error = "\"description\" is longer than " + std::to_string(kDescriptionMaxBytes) + " bytes";
        return std::nullopt;
    }
    m.description = *description;

    const std::optional<std::string> entry = StringOf(root, "entry", error, true);
    if (!entry) return std::nullopt;
    const std::optional<std::string> normalized = AddonFilePath(*entry, ".exe");
    if (!normalized) {
        error = "\"entry\" must be a relative path to an .exe inside the add-on's folder";
        return std::nullopt;
    }
    m.entry = *normalized;
    ParseIcon(root, m);

    if (const JsonValue* scopes = root.Find("scopes")) {
        if (scopes->type != JsonValue::Type::Array) {
            error = "\"scopes\" must be a list of scope names";
            return std::nullopt;
        }
        for (const JsonValue& s : scopes->arr) {
            const ScopeName* found = nullptr;
            if (s.type == JsonValue::Type::String)
                for (const ScopeName& known : kScopeNames)
                    if (s.str == known.name) found = &known;
            if (!found) {
                error = "unknown scope " + (s.type == JsonValue::Type::String ? "\"" + s.str + "\"" : "(not a string)");
                return std::nullopt;
            }
            m.scopes |= static_cast<uint32_t>(found->scope);
        }
    }

    const std::optional<std::string> access = StringOf(root, "access", error, false);
    if (!access) return std::nullopt;
    if (access->empty() || *access == "confined") {
        m.access = AddonAccess::kConfined;
    } else if (*access == "full") {
        m.access = AddonAccess::kFull;
    } else {
        error = "\"access\" must be \"confined\" or \"full\"";
        return std::nullopt;
    }

    const JsonValue* triggers = root.Find("triggers");
    if (!triggers || triggers->type != JsonValue::Type::Array || triggers->arr.empty()) {
        error = "\"triggers\" must list what starts the add-on";
        return std::nullopt;
    }
    for (const JsonValue& t : triggers->arr) {
        const TriggerName* found = nullptr;
        if (t.type == JsonValue::Type::String)
            for (const TriggerName& known : kTriggerNames)
                if (t.str == known.name) found = &known;
        if (!found) {
            error = "unknown trigger " + (t.type == JsonValue::Type::String ? "\"" + t.str + "\"" : "(not a string)");
            return std::nullopt;
        }
        m.triggers |= static_cast<uint32_t>(found->trigger);
    }

    if (const JsonValue* actions = root.Find("clip_actions")) {
        if (actions->type != JsonValue::Type::Array || actions->arr.size() > kListMax) {
            error = "\"clip_actions\" must be a list of at most " + std::to_string(kListMax) + " actions";
            return std::nullopt;
        }
        for (const JsonValue& a : actions->arr) {
            const JsonValue* aid   = a.Find("id");
            const JsonValue* title = a.Find("title");
            if (!aid || aid->type != JsonValue::Type::String || !ValidAddonId(aid->str) || !title ||
                title->type != JsonValue::Type::String || !ValidAppName(title->str)) {
                error = "each clip action needs an \"id\" (as the add-on's) and a \"title\" (1-64 visible bytes)";
                return std::nullopt;
            }
            for (const AddonClipAction& seen : m.clip_actions)
                if (seen.id == aid->str) {
                    error = "clip action \"" + aid->str + "\" is listed twice";
                    return std::nullopt;
                }
            m.clip_actions.push_back({aid->str, title->str});
        }
    }
    if (HasTrigger(m.triggers, AddonTrigger::kClipAction) != !m.clip_actions.empty()) {
        error = "the \"clip_action\" trigger and \"clip_actions\" go together";
        return std::nullopt;
    }

    if (const JsonValue* games = root.Find("games")) {
        if (games->type != JsonValue::Type::Array || games->arr.size() > kListMax) {
            error = "\"games\" must be a list of at most " + std::to_string(kListMax) + " games";
            return std::nullopt;
        }
        for (const JsonValue& g : games->arr) {
            // The exe's name alone: where a game is installed is the Games list's to know.
            if (g.type != JsonValue::Type::String || g.str.empty() || g.str.size() > kGameMaxChars ||
                g.str.find_first_of("\\/") != std::string::npos) {
                error = "each game must be its exe's name, like \"game.exe\", or \"*\" for every game";
                return std::nullopt;
            }
            m.games.push_back(g.str);
        }
    }
    if (HasTrigger(m.triggers, AddonTrigger::kGame) != !m.games.empty()) {
        error = "the \"game\" trigger and \"games\" go together";
        return std::nullopt;
    }
    // An add-on has one run at a time, and one that lasts as long as the game would keep every clip waiting.
    if (HasTrigger(m.triggers, AddonTrigger::kGame) && HasTrigger(m.triggers, AddonTrigger::kClipSaved)) {
        error = "the \"game\" and \"clip_saved\" triggers can't be used together yet";
        return std::nullopt;
    }

    if (const JsonValue* settings = root.Find("settings")) {
        if (settings->type != JsonValue::Type::Array || settings->arr.size() > kListMax) {
            error = "\"settings\" must be a list of at most " + std::to_string(kListMax) + " settings";
            return std::nullopt;
        }
        for (const JsonValue& e : settings->arr) {
            std::optional<AddonSetting> s = ParseSetting(e, error);
            if (!s) return std::nullopt;
            for (const AddonSetting& seen : m.settings)
                if (seen.id == s->id) {
                    error = "setting \"" + s->id + "\" is listed twice";
                    return std::nullopt;
                }
            m.settings.push_back(std::move(*s));
        }
    }
    if (const JsonValue* games = root.Find("game_settings"); games && !ParseGameSettings(*games, m, error))
        return std::nullopt;
    if (const JsonValue* panels = root.Find("panels"); panels && !ParsePanels(*panels, m, error)) return std::nullopt;
    if (const JsonValue* preview = root.Find("preview_settings")) {
        if (preview->type != JsonValue::Type::Bool || (preview->b && (m.panels.empty() || m.settings.empty()))) {
            error = "\"preview_settings\" must be true or false, and needs \"panels\" and \"settings\"";
            return std::nullopt;
        }
        m.preview_settings = preview->b;
    }
    if (HasTrigger(m.triggers, AddonTrigger::kDesktop)) {
        if (!HasTrigger(m.triggers, AddonTrigger::kGame) || m.panels.empty()) {
            error = "the \"desktop\" trigger needs the \"game\" trigger and \"panels\"";
            return std::nullopt;
        }
        // A run that never ends would keep every clip waiting.
        if (HasTrigger(m.triggers, AddonTrigger::kClipAction)) {
            error = "the \"desktop\" and \"clip_action\" triggers can't be used together yet";
            return std::nullopt;
        }
        if (HasScope(m.scopes, AddonScope::kPerformance)) {
            error = "the \"desktop\" trigger can't be used with the \"performance\" scope: its numbers are a game's";
            return std::nullopt;
        }
    }
    // Only changes what is shown, so a mistake in it costs that text, not the add-on.
    if (const JsonValue* l10n = root.Find("l10n")) ParseL10n(*l10n, m);
    return m;
}

AddonManifest LocalizedAddonManifest(const AddonManifest& m, const std::string& language) {
    auto found = m.l10n.find(language);
    if (found == m.l10n.end()) {
        const std::string base = language.substr(0, language.find('-'));
        found = m.l10n.find(base);
    }
    if (found == m.l10n.end()) return m;
    const AddonText& t   = found->second;
    AddonManifest    out = m;
    if (!t.name.empty()) out.name = t.name;
    if (!t.description.empty()) out.description = t.description;
    for (AddonClipAction& a : out.clip_actions)
        if (auto it = t.clip_actions.find(a.id); it != t.clip_actions.end()) a.title = it->second;
    for (AddonSetting& s : out.settings) {
        const auto it = t.settings.find(s.id);
        if (it == t.settings.end()) continue;
        if (!it->second.title.empty()) s.title = it->second.title;
        if (!it->second.description.empty()) s.description = it->second.description;
        for (AddonSettingOption& o : s.options)
            if (auto ot = it->second.options.find(o.value); ot != it->second.options.end()) o.title = ot->second;
    }
    for (AddonGameSettings& g : out.game_settings) {
        const auto it = t.games.find(g.game);
        if (it == t.games.end()) continue;
        if (!it->second.title.empty()) g.title = it->second.title;
        if (!it->second.description.empty()) g.description = it->second.description;
    }
    for (AddonPanel& p : out.panels)
        if (const auto it = t.panels.find(p.id); it != t.panels.end()) p.title = it->second;
    return out;
}

JsonValue AddonSettingValues(const AddonManifest& m, const JsonValue* stored) {
    JsonValue values = JsonValue::MakeObject();
    for (const AddonSetting& s : m.settings) {
        if (s.kind == AddonSettingKind::kInfo) continue;
        const JsonValue* v = stored ? stored->Find(s.id) : nullptr;
        values.Set(s.id, v && FitsSetting(s, *v) ? *v : s.def);
    }
    return values;
}

bool CheckAddonSettingValues(const AddonManifest& m, const JsonValue& values, std::string& error) {
    if (values.type != JsonValue::Type::Object) {
        error = "an add-on's settings must be an object";
        return false;
    }
    for (const auto& [key, value] : values.obj) {
        const auto s = std::find_if(m.settings.begin(), m.settings.end(), [&](const AddonSetting& d) {
            return d.id == key && d.kind != AddonSettingKind::kInfo;
        });
        if (s == m.settings.end()) {
            error = m.id + " has no setting \"" + key + "\"";
            return false;
        }
        if (!FitsSetting(*s, value)) {
            error = "\"" + key + "\" doesn't fit " + m.id + "'s setting";
            return false;
        }
    }
    return true;
}

bool AddonGameSwitchedOff(const AddonManifest& m, const std::string& exe, const JsonValue* stored) {
    for (const AddonGameSettings& g : m.game_settings) {
        if (!SameIgnoringCase(g.game, exe)) continue;
        const JsonValue  values = AddonSettingValues(m, stored);
        const JsonValue* on     = values.Find(g.switch_id);
        return on && !on->b;
    }
    return false;
}

bool AddonOnlyShowsPanels(const AddonManifest& m) {
    constexpr AddonScopes kFeedsPanels = static_cast<AddonScopes>(AddonScope::kPanels) |
                                         static_cast<AddonScopes>(AddonScope::kPerformance) |
                                         static_cast<AddonScopes>(AddonScope::kObserve) |
                                         static_cast<AddonScopes>(AddonScope::kCs2Data);
    return m.access == AddonAccess::kConfined && HasScope(m.scopes, AddonScope::kPanels) && !(m.scopes & ~kFeedsPanels);
}

const AddonSetting* MissingRequiredSetting(const AddonManifest& m, const JsonValue& values) {
    for (const AddonSetting& s : m.settings) {
        if (!s.required) continue;
        const JsonValue* v = values.Find(s.id);
        if (!v || v->type != JsonValue::Type::String || v->str.empty()) return &s;
    }
    return nullptr;
}

std::optional<AddonManifest> ParseAddonManifest(const std::string& text, std::string& error, const AddonPlatform& platform) {
    bool too_new = false;
    return ParseManifest(text, error, platform, too_new);
}

std::optional<AddonManifest> ReadAddonManifest(const std::wstring& dir, std::string& error, const AddonPlatform& platform) {
    bool              read_ok = false;
    const std::string text    = ReadSmallFile(dir + L"\\addon.json", read_ok);
    if (!read_ok) {
        error = "addon.json is missing, unreadable or over " + std::to_string(kAddonManifestMaxBytes / 1024) + " KB";
        return std::nullopt;
    }
    bool                         too_new = false;
    std::optional<AddonManifest> m       = ParseManifest(text, error, platform, too_new);
    if (!m && !too_new) error = "addon.json: " + error;
    if (m) CheckIconFile(dir, *m);
    return m;
}

std::wstring AddonIconPath(const std::wstring& dir, const AddonManifest& m) {
    return m.icon.empty() ? std::wstring() : dir + L"\\" + WideFromUtf8(m.icon);
}

// `<dir>\addon.json` as an object, nothing in it checked.
static std::optional<JsonValue> ReadManifestObject(const std::wstring& dir) {
    bool              read_ok = false;
    const std::string text    = ReadSmallFile(dir + L"\\addon.json", read_ok);
    if (!read_ok) return std::nullopt;
    try {
        JsonValue root = ParseJson(text);
        if (root.type == JsonValue::Type::Object) return root;
    } catch (const std::string&) {
    }
    return std::nullopt;
}

static std::optional<AddonHeader> HeaderOf(const JsonValue& root) {
    AddonHeader                       h;
    std::string                       ignored;
    const std::optional<std::string>  id      = StringOf(root, "id", ignored, true);
    const std::optional<std::string>  text_v  = StringOf(root, "version", ignored, true);
    const std::optional<AddonVersion> version = text_v ? ParseAddonVersion(*text_v) : std::nullopt;
    if (!id || !ValidAddonId(*id) || !version || !ParseNeeds(root, h.api, h.min_ombra, ignored)) return std::nullopt;
    h.id      = *id;
    h.version = *version;
    return h;
}

std::optional<AddonHeader> ReadAddonHeader(const std::wstring& dir) {
    const std::optional<JsonValue> root = ReadManifestObject(dir);
    return root ? HeaderOf(*root) : std::nullopt;
}

// What can be shown of an add-on too new for `platform`: a newer Ombra's fields can't be judged, so
// it gets no triggers, scopes, games, actions or settings. nullopt when it isn't too new, or its
// header isn't valid.
static std::optional<AddonManifest> ReadTooNewManifest(const std::wstring& dir, const AddonPlatform& platform) {
    const std::optional<JsonValue>   root   = ReadManifestObject(dir);
    const std::optional<AddonHeader> header = root ? HeaderOf(*root) : std::nullopt;
    if (!header || AddonTooNew(header->api, header->min_ombra, platform).empty()) return std::nullopt;
    std::string ignored;
    const auto  text = [&](const char* key) { return StringOf(*root, key, ignored, false).value_or(std::string()); };
    AddonManifest m;
    m.id        = header->id;
    m.version   = header->version;
    m.api       = header->api;
    m.min_ombra = header->min_ombra;
    m.name      = text("name");
    if (!ValidAppName(m.name)) m.name = m.id;
    m.author = text("author");
    if (!ValidAppName(m.author)) m.author.clear();
    m.description = text("description");
    if (!ValidShownText(m.description, kDescriptionMaxBytes)) m.description.clear();
    if (text("access") == "full") m.access = AddonAccess::kFull;
    ParseIcon(*root, m);
    CheckIconFile(dir, m);
    return m;
}

// Which of an id's versions to keep: one that runs, else one a newer Ombra runs, else an outdated one.
static int ScanRank(const AddonManifest& m, const AddonPlatform& platform) {
    if (!AddonTooNew(m.api, m.min_ombra, platform).empty()) return 1;
    return AddonOutdated(m.api, platform) ? 0 : 2;
}

std::vector<InstalledAddon> ScanAddons(const std::wstring& root, const AddonPlatform& platform) {
    std::map<std::string, InstalledAddon> best;  // by id: sorted, one each
    std::error_code ec;
    if (root.empty() || !fs::is_directory(root, ec)) return {};
    for (const fs::directory_entry& id_dir : fs::directory_iterator(root, ec)) {
        if (!id_dir.is_directory(ec)) continue;
        std::error_code ec2;
        for (const fs::directory_entry& version_dir : fs::directory_iterator(id_dir.path(), ec2)) {
            if (!version_dir.is_directory(ec2)) continue;
            const std::wstring dir      = version_dir.path().wstring();
            const std::wstring manifest = dir + L"\\addon.json";
            if (!fs::is_regular_file(manifest, ec2)) continue;
            std::string                  error;
            std::optional<AddonManifest> m = ReadAddonManifest(dir, error, platform);
            bool                         too_new = false;
            if (!m) {
                m       = ReadTooNewManifest(dir, platform);
                too_new = m.has_value();
            }
            if (!m) {
                Log::Warn("addons: skipped %ls: %s", dir.c_str(), error.c_str());
                continue;
            }
            // The folders must say what the manifest says, or two copies could claim one id.
            if (WideFromUtf8(m->id) != id_dir.path().filename().wstring() ||
                WideFromUtf8(AddonVersionText(m->version)) != version_dir.path().filename().wstring()) {
                Log::Warn("addons: skipped %ls: it says it is %s %s", dir.c_str(), m->id.c_str(),
                          AddonVersionText(m->version).c_str());
                continue;
            }
            for (const std::string& w : m->warnings) Log::Warn("addons: %ls: %s", dir.c_str(), w.c_str());
            if (too_new) Log::Info("addons: %ls can't run: %s", dir.c_str(), error.c_str());
            if (const auto it = best.find(m->id); it != best.end()) {
                const AddonManifest& kept = it->second.manifest;
                const int            was = ScanRank(kept, platform), now = ScanRank(*m, platform);
                if (was > now || (was == now && kept.version >= m->version)) continue;
            }
            InstalledAddon addon;
            addon.dir = dir;
            if (!too_new) addon.entry_path = dir + L"\\" + WideFromUtf8(m->entry);
            addon.manifest = std::move(*m);
            best[addon.manifest.id] = std::move(addon);
        }
    }
    std::vector<InstalledAddon> out;
    out.reserve(best.size());
    for (auto& [id, addon] : best) out.push_back(std::move(addon));
    return out;
}

std::vector<InstalledAddon> ScanBundledAddons(const std::wstring& root, const AddonPlatform& platform) {
    std::vector<InstalledAddon> out;
    std::error_code             ec;
    if (root.empty() || !fs::is_directory(root, ec)) return out;
    for (const fs::directory_entry& entry : fs::directory_iterator(root, ec)) {
        std::error_code ec2;
        if (!entry.is_directory(ec2)) continue;
        const std::wstring           dir = entry.path().wstring();
        std::string                  error;
        std::optional<AddonManifest> m = ReadAddonManifest(dir, error, platform);
        if (m && WideFromUtf8(m->id) != entry.path().filename().wstring()) {
            error = "it says it is " + m->id;
            m.reset();
        } else if (m && m->access != AddonAccess::kConfined) {
            error = "it asks for full access";
            m.reset();
        } else if (m && !fs::is_regular_file(dir + L"\\" + WideFromUtf8(m->entry), ec2)) {
            error = "its " + m->entry + " is missing";  // it would replace an installed one that runs
            m.reset();
        }
        if (!m) {
            Log::Warn("addons: skipped %ls: %s", dir.c_str(), error.c_str());
            continue;
        }
        for (const std::string& w : m->warnings) Log::Warn("addons: %ls: %s", dir.c_str(), w.c_str());
        InstalledAddon addon;
        addon.dir        = dir;
        addon.entry_path = dir + L"\\" + WideFromUtf8(m->entry);
        addon.manifest   = std::move(*m);
        addon.bundled    = true;
        out.push_back(std::move(addon));
    }
    return out;
}

std::wstring BundledAddonsRoot() {
    wchar_t buf[MAX_PATH * 2];
    if (Instance().isolated) {
        const DWORD n = GetEnvironmentVariableW(L"OMBRA_TEST_BUNDLED_ADDONS", buf, ARRAYSIZE(buf));
        return n > 0 && n < ARRAYSIZE(buf) ? std::wstring(buf, n) : std::wstring();
    }
    const DWORD n = GetModuleFileNameW(nullptr, buf, ARRAYSIZE(buf));
    if (n == 0 || n >= ARRAYSIZE(buf)) return {};
    return fs::path(std::wstring(buf, n)).parent_path().wstring() + L"\\addons";
}

std::wstring AddonsRoot() {
    const std::wstring& data = Instance().data_dir;
    return data.empty() ? std::wstring() : data + L"\\addons";
}

}  // namespace ombra
