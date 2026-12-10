// Settings > Add-ons: the add-ons addon_list reports (protocol.h), each a row with its switch and
// what it is doing; an add-on's own page with the settings its manifest declares; and Developer,
// which runs add-ons from folders on this PC.
//
// Settings values stage under the raw "addons" key as the whole effective object; Save sends only
// the add-ons that changed (null for one put back to its defaults), because the engine checks each
// named add-on against its manifest and refuses the key over one it doesn't know. Switches stage in
// addon_switches_ and go as addon_set_enabled on Save.

#include "ombra-ui/screens.h"

#include "ombra/brand.h"
#include "ombra/i18n.h"
#include "ombra/log.h"
#include "ombra/util.h"

#include <algorithm>

namespace ombra_ui {

namespace {

using ombra::JsonValue;
using ombra::Tr;

std::wstring Wide(const JsonValue& o, const char* key) {
    const auto* v = o.Find(key);
    return v && v->type == JsonValue::Type::String ? ombra::WideFromUtf8(v->str) : std::wstring();
}
std::string Narrow(const JsonValue& o, const char* key) {
    const auto* v = o.Find(key);
    return v && v->type == JsonValue::Type::String ? v->str : std::string();
}
double Num(const JsonValue& o, const char* key, double fallback = 0) {
    const auto* v = o.Find(key);
    return v && v->type == JsonValue::Type::Number ? v->num : fallback;
}
bool Flag(const JsonValue& o, const char* key) {
    const auto* v = o.Find(key);
    return v && v->type == JsonValue::Type::Bool && v->b;
}
std::vector<std::wstring> Strings(const JsonValue& o, const char* key) {
    std::vector<std::wstring> out;
    if (const auto* a = o.Find(key); a && a->type == JsonValue::Type::Array)
        for (const auto& s : a->arr)
            if (s.type == JsonValue::Type::String) out.push_back(ombra::WideFromUtf8(s.str));
    return out;
}
bool ReplyOk(const std::optional<JsonValue>& resp, std::wstring* error) {
    if (resp && Flag(*resp, "ok")) return true;
    if (error) {
        *error = resp ? Wide(*resp, "error") : std::wstring();
        if (error->empty()) *error = Tr(L"" OMBRA_PRODUCT_NAME "'s engine didn't answer.");
    }
    return false;
}

// Stands in for the add-on's own picture until manifests carry one: a colour per add-on, the same
// every time.
D2D1_COLOR_F AddonTint(const std::string& id) {
    static constexpr uint32_t kTints[] = {0x8F7FF5, 0xD4A94E, 0x5FB3E0, 0xE8685F, 0x3FBFB2, 0x7CC97A, 0xC98BD9, 0xE39B4A};
    uint32_t h = 2166136261u;
    for (const unsigned char ch : id) h = (h ^ ch) * 16777619u;
    const uint32_t v = kTints[h % (sizeof(kTints) / sizeof(kTints[0]))];
    return D2D1::ColorF(((v >> 16) & 255) / 255.0f, ((v >> 8) & 255) / 255.0f, (v & 255) / 255.0f, 1.0f);
}

std::wstring JoinList(const std::vector<std::wstring>& items) {
    std::wstring out;
    for (size_t i = 0; i < items.size(); ++i) {
        if (i) out += L", ";
        out += items[i];
    }
    return out;
}

// What a declared setting holds: the stored value when it fits the type, else the default.
const JsonValue* ValueOf(const JsonValue& values, const AddonView::Setting& s) {
    if (const auto* v = values.Find(s.id)) {
        const bool fits = (s.type == "checkbox" && v->type == JsonValue::Type::Bool) ||
                          (s.type == "number" && v->type == JsonValue::Type::Number) ||
                          ((s.type == "dropdown" || s.type == "text") && v->type == JsonValue::Type::String);
        if (fits) return v;
    }
    return &s.def;
}

// Required text settings left empty, as the staged values stand: the first one's title.
std::wstring MissingSetting(const AddonView& a, const JsonValue& values) {
    for (const auto& s : a.settings) {
        if (s.type != "text" || !s.required) continue;
        const JsonValue* v = ValueOf(values, s);
        if (!v || v->type != JsonValue::Type::String || v->str.empty()) return s.title;
    }
    return {};
}

}  // namespace

// --- Data ---------------------------------------------------------------------------------------

void SettingsScreen::ApplyAddonsReply(const JsonValue* resp) {
    addons_pending_ = false;
    addons_fetched_ = true;
    addons_failed_ = !(resp && Flag(*resp, "ok"));
    if (addons_failed_) return;  // keep whatever an earlier reply gave
    addons_.clear();
    if (const auto* arr = resp->Find("addons"); arr && arr->type == JsonValue::Type::Array) {
        for (const auto& o : arr->arr) {
            AddonView a;
            a.id = Narrow(o, "addon");
            if (a.id.empty()) continue;
            a.state = Narrow(o, "state");
            if (a.state.empty()) a.state = "broken";
            a.dev = Flag(o, "dev");
            a.folder = Wide(o, "folder");
            a.error = Wide(o, "error");
            a.name = Wide(o, "name");
            if (a.name.empty()) a.name = ombra::WideFromUtf8(a.id);
            a.author = Wide(o, "author");
            a.version = Wide(o, "version");
            a.description = Wide(o, "description");
            a.missing_setting = Wide(o, "missing_setting");
            a.full_access = Narrow(o, "access") == "full";
            a.clip_actions = Strings(o, "clip_actions");
            a.games = Strings(o, "games");
            if (const auto* sets = o.Find("settings"); sets && sets->type == JsonValue::Type::Array) {
                for (const auto& d : sets->arr) {
                    AddonView::Setting s;
                    s.id = Narrow(d, "id");
                    s.type = Narrow(d, "type");
                    if (s.id.empty() && s.type != "info") continue;
                    s.title = Wide(d, "title");
                    s.description = Wide(d, "description");
                    if (const auto* def = d.Find("default")) s.def = *def;
                    s.min = Num(d, "min");
                    s.max = (std::max)(s.min, Num(d, "max", s.min));  // a slider needs min <= max
                    s.step = Num(d, "step");
                    s.max_length = static_cast<size_t>((std::max)(0.0, Num(d, "max_length")));
                    s.required = Flag(d, "required");
                    if (const auto* opts = d.Find("options"); opts && opts->type == JsonValue::Type::Array)
                        for (const auto& op : opts->arr) s.options.emplace_back(Narrow(op, "value"), Wide(op, "title"));
                    a.settings.push_back(std::move(s));
                }
            }
            addons_.push_back(std::move(a));
        }
    }
    // A switch staged for an add-on that has gone, or that now matches what is saved, is no edit.
    std::erase_if(addon_switches_, [&](const auto& kv) {
        const auto it = std::find_if(addons_.begin(), addons_.end(), [&](const AddonView& a) { return a.id == kv.first; });
        return it == addons_.end() || !it->Switchable() || it->Enabled() == kv.second;
    });
    if (!addon_page_.empty() &&
        std::none_of(addons_.begin(), addons_.end(), [&](const AddonView& a) { return a.id == addon_page_; }))
        addon_page_.clear();
}

void SettingsScreen::FetchAddonsAsync() {
    if (!host_) return;
    addons_pending_ = true;
    const uint64_t gen = ++addons_generation_;  // a newer request wins over one still on its way
    JsonValue req = JsonValue::MakeObject();
    req.Set("type", JsonValue::MakeStr("addon_list"));
    host_->RequestAsync(std::move(req), 3000, [this, gen](std::optional<JsonValue> resp) {
        if (gen != addons_generation_) return;
        ApplyAddonsReply(resp ? &*resp : nullptr);
        RebuildGroupRows(current_dpi_scale_);
        if (host_) host_->RequestRepaint();
    });
}

JsonValue SettingsScreen::StagedAddonValues() const {
    const JsonValue* v = EffectiveConfigValue("addons");
    return v && v->type == JsonValue::Type::Object ? *v : JsonValue::MakeObject();
}

JsonValue SettingsScreen::AddonsPatch(const JsonValue& staged) const {
    JsonValue patch = JsonValue::MakeObject();
    const JsonValue* saved = current_config_.Find("addons");
    const bool saved_obj = saved && saved->type == JsonValue::Type::Object;
    // The engine refuses the whole key over an id it doesn't know: an add-on gone since its edit
    // (unlinked, uninstalled) is left out, once the list says which ones are there.
    const bool listed = addons_fetched_ && !addons_failed_;
    auto known = [&](const std::string& id) {
        return !listed || std::any_of(addons_.begin(), addons_.end(), [&](const AddonView& a) { return a.id == id; });
    };
    if (staged.type == JsonValue::Type::Object)
        for (const auto& [id, values] : staged.obj) {
            const JsonValue* was = saved_obj ? saved->Find(id) : nullptr;
            if ((!was || !ombra::JsonEquals(*was, values)) && known(id)) patch.Set(id, values);
        }
    if (saved_obj)
        for (const auto& [id, values] : saved->obj) {
            (void)values;
            if ((staged.type != JsonValue::Type::Object || !staged.Find(id)) && known(id)) patch.Set(id, JsonValue{});
        }
    return patch;
}

void SettingsScreen::StageAddonValues(const JsonValue& all) {
    FieldSpec spec;
    if (const auto it = std::find_if(specs_.begin(), specs_.end(), [](const FieldSpec& s) { return s.key == "addons"; });
        it != specs_.end())
        spec = *it;
    spec.key = "addons";
    // Nothing differs from what is saved (an empty object over none saved included): no edit.
    if (AddonsPatch(all).obj.empty()) {
        pending_changes_.erase("addons");
        RecomputePendingWorstApply();
        RebuildGroupRows(current_dpi_scale_);
        if (host_) host_->RequestRepaint();
        return;
    }
    ApplySettingChange(spec, all);
}

void SettingsScreen::StageAddonValue(const std::string& addon, const std::string& setting, JsonValue value) {
    JsonValue all = StagedAddonValues();
    JsonValue mine = JsonValue::MakeObject();
    if (const auto* cur = all.Find(addon); cur && cur->type == JsonValue::Type::Object) mine = *cur;
    mine.Set(setting, std::move(value));
    all.Set(addon, std::move(mine));
    StageAddonValues(all);
}

void SettingsScreen::StageAddonSwitch(const AddonView& a, bool on) {
    if (on == a.Enabled()) addon_switches_.erase(a.id);
    else addon_switches_[a.id] = on;
    save_error_.clear();
    RebuildGroupRows(current_dpi_scale_);
    if (host_) host_->RequestRepaint();
}

void SettingsScreen::SendAddonSwitches(std::map<std::string, bool> sent) {
    auto left = std::make_shared<size_t>(sent.size());
    for (const auto& [id, on] : sent) {
        JsonValue req = JsonValue::MakeObject();
        req.Set("type", JsonValue::MakeStr("addon_set_enabled"));
        req.Set("addon", JsonValue::MakeStr(id));
        req.Set("enabled", JsonValue::MakeBool(on));
        host_->RequestAsync(std::move(req), 3000, [this, left, id, on](std::optional<JsonValue> resp) {
            std::wstring error;
            if (!ReplyOk(resp, &error)) {
                // Stays staged: Save tries it again.
                ombra::Log::Warn("addon_set_enabled %s refused", id.c_str());
                save_error_ = error;
            } else if (const auto it = addon_switches_.find(id); it != addon_switches_.end() && it->second == on) {
                addon_switches_.erase(it);  // flipped again since Save: that is the next edit
            }
            // The list says what each one is doing now: fetch it once every answer is in.
            if (--*left == 0) FetchAddonsAsync();
            RebuildGroupRows(current_dpi_scale_);
            if (host_) host_->RequestRepaint();
        });
    }
}

void SettingsScreen::UnlinkAddon(const std::string& id) {
    if (!host_) return;
    addon_action_error_.clear();
    JsonValue req = JsonValue::MakeObject();
    req.Set("type", JsonValue::MakeStr("addon_unlink"));
    req.Set("addon", JsonValue::MakeStr(id));
    host_->RequestAsync(std::move(req), 3000, [this](std::optional<JsonValue> resp) {
        std::wstring error;
        if (!ReplyOk(resp, &error)) addon_action_error_ = error;
        FetchAddonsAsync();
        RebuildGroupRows(current_dpi_scale_);
        if (host_) host_->RequestRepaint();
    });
}

std::shared_ptr<TextFieldControl> SettingsScreen::FocusedAddonTextField() const {
    for (const auto& w : addon_text_fields_)
        if (auto f = w.lock(); f && f->focused) return f;
    return nullptr;
}

void SettingsScreen::OpenAddonPage(const std::string& id) {
    addon_page_ = id;
    addon_text_edit_.reset();
    scroll_area_.scroll_y = 0;
    RebuildGroupRows(current_dpi_scale_);
    if (host_) host_->RequestRepaint();
}

// --- Page ---------------------------------------------------------------------------------------

namespace {

// The row an add-on gets in the list and atop its own page: its switch as staged, its status from
// the staged settings (a required one just filled in stops asking).
std::shared_ptr<AddonRow> MakeAddonRow(const AddonView& a, const JsonValue& values, const std::map<std::string, bool>& staged) {
    auto row = std::make_shared<AddonRow>();
    row->name = a.name;
    row->tint = AddonTint(a.id);
    row->glyph = a.dev ? IconType::Folder : IconType::Puzzle;
    if (a.dev) row->by = Tr(L"From a folder");
    else if (!a.author.empty()) row->by = ombra::TrF(L"by {0}", {a.author});
    if (a.full_access) row->tag = Tr(L"Full access");
    row->description = a.description;

    const auto st = staged.find(a.id);
    const bool on = st != staged.end() ? st->second : a.Enabled();
    row->on = a.Switchable() && on;
    const std::wstring missing = MissingSetting(a, values);
    using Tone = AddonRow::Tone;
    if (a.state == "broken") {
        row->status = a.error.empty() ? Tr(L"Its manifest can't be read.") : a.error;
        row->tone = Tone::Danger;
    } else if (a.state == "not_allowed") {
        row->status = Tr(L"Not allowed yet");
        row->tone = Tone::Warning;
    } else if (a.state == "crashed" && !on) {
        row->status = Tr(L"Turned off: it crashed 3 times in 5 minutes");
        row->tone = Tone::Danger;
    } else if (!missing.empty()) {
        row->status = ombra::TrF(L"Needs {0} before it can run", {missing});
        row->tone = Tone::Warning;
    } else if (!on) {
        row->status = Tr(L"Off");
    } else if (!a.clip_actions.empty()) {
        row->status = ombra::TrF(L"In a clip's menu: {0}", {JoinList(a.clip_actions)});
        row->tone = Tone::Good;
    } else if (!a.games.empty()) {
        row->status = ombra::TrF(L"Runs while you play {0}", {JoinList(a.games)});
        row->tone = Tone::Good;
    } else {
        row->status = Tr(L"On");
        row->tone = Tone::Good;
    }
    return row;
}

}  // namespace

void SettingsScreen::BuildAddonsPage() {
    if (!addons_fetched_ && !addons_pending_) FetchAddonsAsync();
    const JsonValue values = StagedAddonValues();

    if (!addon_page_.empty()) {
        const auto it = std::find_if(addons_.begin(), addons_.end(), [&](const AddonView& a) { return a.id == addon_page_; });
        if (it != addons_.end()) {
            BuildAddonSettingsPage(*it);
            return;
        }
        addon_page_.clear();
    }

    GroupSection sec;
    sec.name = L"Add-ons";

    auto switch_for = [&](const AddonView& a, AddonRow& row) {
        if (!a.Switchable()) return;
        auto sw = std::make_shared<SwitchControl>();
        sw->id = "addon:" + a.id;
        const auto st = addon_switches_.find(a.id);
        sw->on = st != addon_switches_.end() ? st->second : a.Enabled();
        sw->on_change = [this, a](bool on) { StageAddonSwitch(a, on); };
        row.controls.push_back(sw);
    };

    {
        auto card = std::make_shared<CardContainer>();
        card->title = Tr(L"Add-ons");
        card->help = Tr(L"They add to what " OMBRA_PRODUCT_NAME " does, each in a process of its own.");
        size_t n = 0;
        for (const auto& a : addons_) {
            if (a.dev) continue;
            ++n;
            const JsonValue* mine = values.Find(a.id);
            auto row = MakeAddonRow(a, mine ? *mine : JsonValue::MakeObject(), addon_switches_);
            if (std::any_of(a.settings.begin(), a.settings.end(), [](const AddonView::Setting& s) { return s.type != "info"; })) {
                auto link = std::make_shared<LinkControl>();
                link->id = "addon-settings:" + a.id;
                link->icon = IconType::Sliders;
                link->label = Tr(L"Its settings");
                link->on_click = [this, id = a.id] { OpenAddonPage(id); };
                row->controls.push_back(link);
            }
            switch_for(a, *row);
            card->rows.push_back(row);
        }
        if (n == 0) {
            auto info = std::make_shared<InfoLine>();
            info->text = addons_failed_                       ? Tr(L"" OMBRA_PRODUCT_NAME "'s engine didn't answer, so add-ons can't be listed.")
                         : addons_pending_ && !addons_fetched_ ? Tr(L"Looking for add-ons\u2026")
                                                               : Tr(L"No add-ons installed yet.");
            card->rows.push_back(info);
        }
        sec.AddRow(card);
    }

    // Developer: the switch, then each linked folder.
    if (const FieldSpec* spec = FindSpec("developer.addons")) {
        auto card = std::make_shared<CardContainer>();
        card->title = Tr(L"Developer");
        auto row = std::make_shared<SettingRow>();
        row->title = Tr(L"Run add-ons from a folder");
        row->help = Tr(L"For add-ons you're making: \"ombra addon dev FOLDER\" links one, and it runs without being installed. They aren't reviewed or signed.");
        auto sw = MakeSwitch(*spec);
        row->controls.push_back(sw);
        card->rows.push_back(row);
        const auto* saved = current_config_.Find("developer.addons");
        const bool saved_on = saved && saved->type == JsonValue::Type::Bool && saved->b;
        if (sw->on && saved_on) {
            for (const auto& a : addons_) {
                if (!a.dev) continue;
                const JsonValue* mine = values.Find(a.id);
                auto r = MakeAddonRow(a, mine ? *mine : JsonValue::MakeObject(), addon_switches_);
                r->by = a.folder;
                if (a.state != "broken" && std::any_of(a.settings.begin(), a.settings.end(), [](const AddonView::Setting& s) { return s.type != "info"; })) {
                    auto link = std::make_shared<LinkControl>();
                    link->id = "addon-settings:" + a.id;
                    link->icon = IconType::Sliders;
                    link->label = Tr(L"Its settings");
                    link->on_click = [this, id = a.id] { OpenAddonPage(id); };
                    r->controls.push_back(link);
                }
                auto unlink = std::make_shared<ButtonControl>();
                unlink->label = Tr(L"Unlink");
                unlink->in_row = true;
                unlink->on_click = [this, id = a.id] { UnlinkAddon(id); };
                r->controls.push_back(unlink);
                switch_for(a, *r);
                card->rows.push_back(r);
            }
            if (!addon_action_error_.empty()) {
                auto info = std::make_shared<SettingRow>();
                info->title = Tr(L"Couldn't unlink it");
                info->note = addon_action_error_;
                info->note_tone = SettingRow::Tone::Error;
                card->rows.push_back(info);
            }
        } else if (sw->on) {
            auto info = std::make_shared<InfoLine>();
            info->text = Tr(L"Linked add-ons show here once this is saved.");
            card->rows.push_back(info);
        }
        sec.AddRow(card);
    }
    groups_.push_back(std::move(sec));
}

void SettingsScreen::BuildAddonSettingsPage(const AddonView& a) {
    GroupSection sec;
    sec.name = L"Add-on";
    const JsonValue all = StagedAddonValues();
    const JsonValue* mine_p = all.Find(a.id);
    const JsonValue mine = mine_p && mine_p->type == JsonValue::Type::Object ? *mine_p : JsonValue::MakeObject();

    auto back = std::make_shared<LinkControl>();
    back->id = "addons-back";
    back->icon = IconType::Back;
    back->chevron = false;
    back->label = Tr(L"Add-ons");
    back->on_click = [this] { OpenAddonPage({}); };
    sec.items.push_back({back, 6.0f});

    {
        auto card = std::make_shared<CardContainer>();
        auto row = MakeAddonRow(a, mine, addon_switches_);
        if (a.Switchable()) {
            auto sw = std::make_shared<SwitchControl>();
            sw->id = "addon:" + a.id;
            const auto st = addon_switches_.find(a.id);
            sw->on = st != addon_switches_.end() ? st->second : a.Enabled();
            sw->on_change = [this, a](bool on) { StageAddonSwitch(a, on); };
            row->controls.push_back(sw);
        }
        card->rows.push_back(row);
        sec.AddRow(card);
    }

    auto card = std::make_shared<CardContainer>();
    card->title = Tr(L"Settings");
    auto reset = std::make_shared<ButtonControl>();
    reset->label = Tr(L"Reset to defaults");
    reset->enabled = mine_p != nullptr;
    reset->on_click = [this, id = a.id] {
        addon_text_edit_.reset();
        JsonValue staged = StagedAddonValues();
        std::erase_if(staged.obj, [&](const auto& kv) { return kv.first == id; });
        StageAddonValues(staged);
    };
    card->actions = {reset};

    for (const auto& s : a.settings) {
        if (s.type == "info") {
            auto info = std::make_shared<InfoLine>();
            info->text = s.title;
            card->rows.push_back(info);
            continue;
        }
        const JsonValue* v = ValueOf(mine, s);
        auto row = std::make_shared<SettingRow>();
        row->title = s.title;
        row->help = s.description;
        const std::string addon = a.id, setting = s.id;
        if (s.type == "checkbox") {
            auto sw = std::make_shared<SwitchControl>();
            sw->id = "addon:" + addon + ":" + setting;
            sw->on = v && v->type == JsonValue::Type::Bool && v->b;
            sw->on_change = [this, addon, setting](bool on) { StageAddonValue(addon, setting, JsonValue::MakeBool(on)); };
            row->controls.push_back(sw);
        } else if (s.type == "number") {
            auto sl = std::make_shared<SliderControl>();
            sl->id = "addon:" + addon + ":" + setting;
            sl->min = s.min;
            sl->max = s.max;
            sl->step = s.step;
            sl->value = v && v->type == JsonValue::Type::Number ? v->num : s.min;
            sl->on_change = [this, addon, setting](double x) { StageAddonValue(addon, setting, JsonValue::MakeNum(x)); };
            row->controls.push_back(sl);
        } else if (s.type == "dropdown") {
            auto sel = std::make_shared<SelectControl>();
            sel->id = "addon:" + addon + ":" + setting;
            std::vector<std::string> values;
            for (const auto& [value, title] : s.options) {
                sel->options.push_back(title.empty() ? ombra::WideFromUtf8(value) : title);
                values.push_back(value);
                if (v && v->type == JsonValue::Type::String && v->str == value) sel->selected = static_cast<int>(values.size()) - 1;
            }
            sel->on_change = [this, addon, setting, values](int i) {
                if (i >= 0 && i < static_cast<int>(values.size())) StageAddonValue(addon, setting, JsonValue::MakeStr(values[i]));
            };
            row->controls.push_back(sel);
        } else if (s.type == "text") {
            auto field = std::make_shared<TextFieldControl>();
            field->id = "addon:" + addon + ":" + setting;
            field->text = v && v->type == JsonValue::Type::String ? ombra::WideFromUtf8(v->str) : std::wstring();
            field->placeholder = s.required ? Tr(L"Required") : std::wstring();
            // What the engine would refuse never gets typed: control characters, past max_length bytes.
            field->accept_char = [](wchar_t c) { return c >= 0x20 && c != 0x7f; };
            field->width_dip = 260.0f;
            field->max_length = s.max_length;  // characters; the bytes are checked below
            if (addon_text_edit_ && addon_text_edit_->field_id == field->id) {
                field->focused = true;
                field->SetCaret(addon_text_edit_->caret);
            }
            addon_text_fields_.push_back(field);
            const size_t max_bytes = s.max_length;
            const std::wstring built = field->text;
            const size_t built_caret = field->focused ? field->Caret() : built.size();
            std::weak_ptr<TextFieldControl> weak = field;
            field->on_edit = [this, addon, setting, max_bytes, built, built_caret, weak](const std::wstring& text) {
                std::string utf8 = ombra::NarrowUtf8(text);
                if (max_bytes && utf8.size() > max_bytes) {
                    // Past the engine's limit in UTF-8 bytes: the edit doesn't land. Every landed edit
                    // rebuilds the page, so `built` is the text just before this one.
                    if (auto f = weak.lock()) {
                        f->text = built;
                        f->SetCaret((std::min)(built_caret, built.size()));
                    }
                    return;
                }
                StageAddonValue(addon, setting, JsonValue::MakeStr(std::move(utf8)));
            };
            if (s.required && field->text.empty()) {
                row->note = Tr(L"Needed before it can run");
                row->note_tone = SettingRow::Tone::Warning;
            }
            row->controls.push_back(field);
        }
        card->rows.push_back(row);
    }
    if (card->rows.empty()) {
        auto info = std::make_shared<InfoLine>();
        info->text = Tr(L"It has no settings.");
        card->rows.push_back(info);
    }
    sec.AddRow(card);
    groups_.push_back(std::move(sec));
}

// --- Fixtures -----------------------------------------------------------------------------------

void SettingsScreen::SeedAddonsForSnapshot() {
    ++addons_generation_;  // drop the real (engine-less) fetch's reply
    auto setting = [](const char* id, const char* type, const char* title, const char* help) {
        JsonValue s = JsonValue::MakeObject();
        s.Set("id", JsonValue::MakeStr(id));
        s.Set("type", JsonValue::MakeStr(type));
        s.Set("title", JsonValue::MakeStr(title));
        if (help) s.Set("description", JsonValue::MakeStr(help));
        return s;
    };
    auto addon = [](const char* id, const char* state, const char* name, const char* author, const char* what) {
        JsonValue a = JsonValue::MakeObject();
        a.Set("addon", JsonValue::MakeStr(id));
        a.Set("state", JsonValue::MakeStr(state));
        a.Set("dev", JsonValue::MakeBool(false));
        a.Set("name", JsonValue::MakeStr(name));
        a.Set("author", JsonValue::MakeStr(author));
        a.Set("version", JsonValue::MakeStr("1.0.0"));
        a.Set("description", JsonValue::MakeStr(what));
        a.Set("access", JsonValue::MakeStr("confined"));
        a.Set("clip_actions", JsonValue::MakeArray());
        a.Set("games", JsonValue::MakeArray());
        a.Set("settings", JsonValue::MakeArray());
        return a;
    };
    auto strs = [](std::initializer_list<const char*> items) {
        JsonValue arr = JsonValue::MakeArray();
        for (const char* s : items) arr.arr.push_back(JsonValue::MakeStr(s));
        return arr;
    };
    JsonValue list = JsonValue::MakeArray();

    JsonValue blur = addon("motion-blur", "ready", "Motion blur", "Ombra",
                           "Blends each frame with the frames around it, like a camera's shutter, and saves the clip at 60 fps.");
    blur.Set("clip_actions", strs({"Add motion blur"}));
    {
        JsonValue sets = JsonValue::MakeArray();
        JsonValue amount = setting("amount", "number", "Amount", "How much of each frame's time the blur covers: 1 is the whole frame.");
        amount.Set("default", JsonValue::MakeNum(1));
        amount.Set("min", JsonValue::MakeNum(0.1));
        amount.Set("max", JsonValue::MakeNum(2));
        amount.Set("step", JsonValue::MakeNum(0.05));
        sets.arr.push_back(amount);
        JsonValue weighting = setting("weighting", "dropdown", "Weighting", "How the frames in the blur count.");
        weighting.Set("default", JsonValue::MakeStr("equal"));
        JsonValue opts = JsonValue::MakeArray();
        for (const auto& [v, t] : {std::pair{"equal", "Equal"}, {"pyramid", "Pyramid"}, {"gaussian_sym", "Gaussian"}}) {
            JsonValue o = JsonValue::MakeObject();
            o.Set("value", JsonValue::MakeStr(v));
            o.Set("title", JsonValue::MakeStr(t));
            opts.arr.push_back(o);
        }
        weighting.Set("options", opts);
        sets.arr.push_back(weighting);
        JsonValue gamma = setting("gamma", "number", "Gamma", "Above 1, bright things leave brighter trails.");
        gamma.Set("default", JsonValue::MakeNum(1));
        gamma.Set("min", JsonValue::MakeNum(1));
        gamma.Set("max", JsonValue::MakeNum(3));
        gamma.Set("step", JsonValue::MakeNum(0.1));
        sets.arr.push_back(gamma);
        blur.Set("settings", sets);
    }
    list.arr.push_back(blur);

    JsonValue lol = addon("lol-events", "ready", "League of Legends events", "Ombra",
                          "Clips kills, multikills and objectives on its own.");
    lol.Set("games", strs({"League of Legends"}));
    list.arr.push_back(lol);

    JsonValue up = addon("clip-uploader", "needs_setting", "Clip uploader", "tidyfox",
                         "Sends each clip you mark to your channel as a draft.");
    up.Set("missing_setting", JsonValue::MakeStr("Channel key"));
    up.Set("clip_actions", strs({"Upload"}));
    {
        JsonValue sets = JsonValue::MakeArray();
        JsonValue key = setting("channel_key", "text", "Channel key", "From your channel's dashboard, under Uploads.");
        key.Set("default", JsonValue::MakeStr(""));
        key.Set("max_length", JsonValue::MakeNum(64));
        key.Set("required", JsonValue::MakeBool(true));
        sets.arr.push_back(key);
        JsonValue priv = setting("private", "checkbox", "Keep drafts private", "Only you see them until you publish one.");
        priv.Set("default", JsonValue::MakeBool(true));
        sets.arr.push_back(priv);
        sets.arr.push_back(setting("", "info", "Nothing is published: each clip waits in your channel's drafts.", nullptr));
        up.Set("settings", sets);
    }
    list.arr.push_back(up);

    JsonValue feed = addon("kill-feed", "crashed", "Kill-feed overlay", "nightowl", "A bigger kill feed, drawn over any game.");
    feed.Set("access", JsonValue::MakeStr("full"));
    list.arr.push_back(feed);

    list.arr.push_back(addon("clip-sorter", "not_allowed", "Clip sorter", "tidyfox",
                             "Files each saved clip into a folder per game and day."));

    JsonValue dev = addon("my-trimmer", "off", "My trimmer", "", "Cuts the quiet start off a clip.");
    dev.Set("dev", JsonValue::MakeBool(true));
    dev.Set("folder", JsonValue::MakeStr("E:\\Projects\\ombra-addons\\my-trimmer"));
    list.arr.push_back(dev);
    JsonValue broken = JsonValue::MakeObject();
    broken.Set("addon", JsonValue::MakeStr("half-done"));
    broken.Set("state", JsonValue::MakeStr("broken"));
    broken.Set("dev", JsonValue::MakeBool(true));
    broken.Set("folder", JsonValue::MakeStr("E:\\Projects\\ombra-addons\\half-done"));
    broken.Set("error", JsonValue::MakeStr("addon.json: \"entry\" names a file that isn't in the folder"));
    list.arr.push_back(broken);

    JsonValue resp = JsonValue::MakeObject();
    resp.Set("ok", JsonValue::MakeBool(true));
    resp.Set("addons", list);
    ApplyAddonsReply(&resp);
    current_config_.Set("developer.addons", JsonValue::MakeBool(true));
    RebuildGroupRows(current_dpi_scale_);
}

}  // namespace ombra_ui
