// Settings > Add-ons: the add-ons addon_list reports (protocol.h), each a row with its switch and
// what it is doing; an add-on's own page with the settings its manifest declares; and Developer,
// which runs add-ons from folders on this PC.
//
// Settings values stage under the raw "addons" key as the whole effective object; Save sends only
// the add-ons that changed (null for one put back to its defaults), because the engine checks each
// named add-on against its manifest and refuses the key over one it doesn't know. Switches stage in
// addon_switches_ and go as addon_set_enabled on Save.

#include "ombra-ui/addon_settings.h"
#include "ombra-ui/desktop.h"
#include "ombra-ui/screens.h"

#include "ombra/brand.h"
#include "ombra/games.h"
#include "ombra/i18n.h"
#include "ombra/log.h"
#include "ombra/util.h"

#include <algorithm>
#include <array>

namespace ombra_ui {

using ombra::JsonValue;
using ombra::Tr;

FileIcon SampleAddonPicture(const std::wstring& path, uint32_t px) {
    std::vector<uint8_t> bgra(static_cast<size_t>(px) * px * 4);
    const bool  full = path == L"sample:full";
    const float ink = path == L"sample:white" ? 255.0f : 24.0f, mid = px * 0.5f;
    for (uint32_t y = 0; y < px; ++y)
        for (uint32_t x = 0; x < px; ++x) {
            const float d = std::hypot(x + 0.5f - mid, y + 0.5f - mid) / mid;  // 1 at the edge's middle
            const auto  disc = [&](float r) { return std::clamp((r - d) * mid + 0.5f, 0.0f, 1.0f); };
            const float a = disc(0.95f) - disc(0.65f) + disc(0.3f), k = static_cast<float>(x + y) / (2 * px);
            uint8_t*    p = &bgra[(static_cast<size_t>(y) * px + x) * 4];
            for (int c = 0; c < 3; ++c) {
                const float under = full ? std::array{230.0f - 90 * k, 70.0f + 60 * k, 60.0f + 180 * k}[c] : 0.0f;
                p[c] = static_cast<uint8_t>(under * (1 - a) + (full ? 255.0f : ink) * a);
            }
            p[3] = full ? 255 : static_cast<uint8_t>(255 * a);
        }
    return FileIcon(path, px, px, std::move(bgra));
}

namespace {

bool ReplyOk(const std::optional<JsonValue>& resp, std::wstring* error) {
    if (resp && Flag(*resp, "ok")) return true;
    if (error) {
        *error = resp ? Wide(*resp, "error") : std::wstring();
        if (error->empty()) *error = Tr(L"" OMBRA_PRODUCT_NAME "'s engine didn't answer.");
    }
    return false;
}

// addon_manifest.h kAddonAnyGame.
bool AnyGame(const std::vector<std::wstring>& games) { return std::find(games.begin(), games.end(), L"*") != games.end(); }

std::wstring JoinList(const std::vector<std::wstring>& items) {
    std::wstring out;
    for (size_t i = 0; i < items.size(); ++i) {
        if (i) out += L", ";
        out += items[i];
    }
    return out;
}

// What an add-on too new for this Ombra needs; `version` empty when it doesn't say.
std::wstring NeedsOmbraText(const std::wstring& version) {
    return version.empty() ? std::wstring(Tr(L"Needs a newer " OMBRA_PRODUCT_NAME))
                           : ombra::TrF(L"Needs " OMBRA_PRODUCT_NAME " {0} or newer", {version});
}

// The same for an installed add-on that works: only its `next` version is too new.
std::wstring NextNeedsOmbraText(const std::wstring& installed, const std::wstring& next, const std::wstring& version) {
    return version.empty()
               ? ombra::TrF(L"{0} installed  ·  {1} needs a newer " OMBRA_PRODUCT_NAME, {installed, next})
               : ombra::TrF(L"{0} installed  ·  {1} needs " OMBRA_PRODUCT_NAME " {2} or newer", {installed, next, version});
}

// Whether the add-on waits for Counter-Strike 2 to restart, as the staged values stand.
bool WaitsForCs2(const AddonView& a, const JsonValue& values) {
    return a.cs2_restart && std::none_of(a.game_settings.begin(), a.game_settings.end(), [&](const AddonView::Game& g) {
               return ombra::SameIgnoringCase(g.exe, std::string(ombra::kCs2Exe)) && !GameOn(a, g, values);
           });
}

// The first required text or template setting left empty, as the staged values stand.
const AddonView::Setting* FirstMissing(const AddonView& a, const JsonValue& values) {
    for (const auto& s : a.settings) {
        if ((s.type != "text" && s.type != "template") || !s.required) continue;
        const JsonValue* v = ValueOf(values, s);
        if (!v || v->type != JsonValue::Type::String || v->str.empty()) return &s;
    }
    return nullptr;
}

std::wstring MissingSetting(const AddonView& a, const JsonValue& values) {
    const auto* s = FirstMissing(a, values);
    return s ? s->title : std::wstring();
}

}  // namespace

// --- Data ---------------------------------------------------------------------------------------

std::shared_ptr<const FileIcon> SettingsScreen::AddonPicture(const std::wstring& path) {
    return GameIcon(path, IconPixels(Sizes{}.control_lg()), missing_addon_icons_);
}

void SettingsScreen::ForgetOldPicture(const std::wstring& path, double time) {
    if (path.empty()) return;
    const auto [it, first] = addon_icon_times_.try_emplace(path, time);
    if (first || it->second == time) return;
    it->second = time;
    if (game_icons_pending_) outdated_icons_.insert(path);
    std::erase_if(game_icons_, [&](const auto& kv) { return kv.first.first == path; });
}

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
            a.icon = Wide(o, "icon");
            ForgetOldPicture(a.icon, Num(o, "icon_time"));
            a.missing_setting = Wide(o, "missing_setting");
            a.link = Wide(o, "link");
            a.newer = Wide(o, "newer");
            a.blocked = Wide(o, "blocked");
            a.needs_ombra = Wide(o, "needs_ombra");
            a.catalog = Flag(o, "catalog");
            const JsonValue* updates = o.Find("updates");
            a.updates = !(updates && updates->type == JsonValue::Type::Bool && !updates->b);
            a.full_access = Narrow(o, "access") == "full";
            a.bundled = Flag(o, "bundled");
            a.cs2_restart = Flag(o, "cs2_restart");
            for (const std::wstring& s : Strings(o, "scopes")) a.scopes.push_back(ombra::NarrowUtf8(s));
            a.clip_actions = Strings(o, "clip_actions");
            a.games = Strings(o, "games");
            a.on_save = Flag(o, "on_save");
            a.desktop = Flag(o, "desktop");
            a.always = Flag(o, "always");
            ReadAddonSettings(o, a);
            addons_.push_back(std::move(a));
        }
    }
    // An Update's error goes once its add-on is changed or uninstalled elsewhere (the command line).
    if (!link_update_error_.empty()) {
        const auto it = std::find_if(addons_.begin(), addons_.end(),
                                     [&](const AddonView& a) { return !a.dev && a.id == link_update_; });
        if (it != addons_.end() && !link_update_failed_on_)
            link_update_failed_on_.emplace(it->version, it->link);
        else if (it == addons_.end() || *link_update_failed_on_ != std::pair(it->version, it->link))
            ForgetLinkUpdateError(std::string(link_update_));
    }
    // A switch staged for an add-on that has gone, or that now matches what is saved, is no edit.
    std::erase_if(addon_switches_, [&](const auto& kv) {
        const auto it = std::find_if(addons_.begin(), addons_.end(), [&](const AddonView& a) { return a.id == kv.first; });
        return it == addons_.end() || !it->Switchable() || it->Enabled() == kv.second;
    });
    std::erase_if(addon_updates_, [&](const auto& kv) {
        const auto it = std::find_if(addons_.begin(), addons_.end(), [&](const AddonView& a) { return a.id == kv.first; });
        return it == addons_.end() || !it->catalog || it->updates == kv.second;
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
        ShowMissingSetting();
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
    // Stored values the add-on no longer takes are no difference: an edit drops them on its way.
    auto fitting = [&](const std::string& id, JsonValue values) {
        DropUnfit(id, values);
        return values;
    };
    if (staged.type == JsonValue::Type::Object)
        for (const auto& [id, values] : staged.obj) {
            if (!known(id)) continue;
            const JsonValue* was = saved_obj ? saved->Find(id) : nullptr;
            JsonValue        now = fitting(id, values);
            if (!was || !ombra::JsonEquals(fitting(id, *was), now)) patch.Set(id, std::move(now));
        }
    if (saved_obj)
        for (const auto& [id, values] : saved->obj) {
            if ((staged.type == JsonValue::Type::Object && staged.Find(id)) || !known(id)) continue;
            const JsonValue was = fitting(id, values);
            if (was.type != JsonValue::Type::Object || !was.obj.empty()) patch.Set(id, JsonValue{});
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

// Leaves out what is stored for settings `addon` no longer has, and values its settings no longer
// take: the engine refuses the whole edit over one.
void SettingsScreen::DropUnfit(const std::string& addon, JsonValue& values) const {
    const auto a = std::find_if(addons_.begin(), addons_.end(), [&](const AddonView& v) { return v.id == addon; });
    if (a != addons_.end()) ombra_ui::DropUnfit(*a, values);
}

void SettingsScreen::StageAddonValue(const std::string& addon, const std::string& setting, JsonValue value) {
    JsonValue all = StagedAddonValues();
    JsonValue mine = JsonValue::MakeObject();
    if (const auto* cur = all.Find(addon); cur && cur->type == JsonValue::Type::Object) mine = *cur;
    DropUnfit(addon, mine);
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

void SettingsScreen::StageAddonUpdates(const AddonView& a, bool on) {
    if (on == a.updates) addon_updates_.erase(a.id);
    else addon_updates_[a.id] = on;
    save_error_.clear();
    RebuildGroupRows(current_dpi_scale_);
    if (host_) host_->RequestRepaint();
}

void SettingsScreen::SendAddonSwitches(std::map<std::string, bool> sent) {
    SendAddonFlags("addon_set_enabled", "enabled", &SettingsScreen::addon_switches_, std::move(sent));
}

void SettingsScreen::SendAddonUpdates(std::map<std::string, bool> sent) {
    SendAddonFlags("addon_set_updates", "updates", &SettingsScreen::addon_updates_, std::move(sent));
}

void SettingsScreen::SendAddonFlags(const char* type, const char* field, std::map<std::string, bool> SettingsScreen::*staged,
                                    std::map<std::string, bool> sent) {
    if (!host_ || sent.empty()) return;
    auto left = std::make_shared<size_t>(sent.size());
    for (const auto& [id, on] : sent) {
        JsonValue req = JsonValue::MakeObject();
        req.Set("type", JsonValue::MakeStr(type));
        req.Set("addon", JsonValue::MakeStr(id));
        req.Set(field, JsonValue::MakeBool(on));
        host_->RequestAsync(std::move(req), 3000, [this, left, type, staged, id, on](std::optional<JsonValue> resp) {
            std::wstring error;
            auto& mine = this->*staged;
            if (!ReplyOk(resp, &error)) {
                // Stays staged: Save tries it again.
                ombra::Log::Warn("%s %s refused", type, id.c_str());
                save_error_ = error;
            } else if (const auto it = mine.find(id); it != mine.end() && it->second == on) {
                mine.erase(it);  // flipped again since Save: that is the next edit
            }
            // The list says what each one is doing now: fetch it once every answer is in.
            if (--*left == 0) FetchAddonsAsync();
            RebuildGroupRows(current_dpi_scale_);
            if (host_) host_->RequestRepaint();
        });
    }
}

void SettingsScreen::CheckAddonUpdates() {
    if (!host_ || addon_check_busy_) return;
    addon_check_busy_ = true;
    addon_check_done_ = false;
    addon_check_failed_ = false;
    addon_check_note_.clear();
    link_update_.clear();  // an Update that failed: this look may find it a new release
    link_update_error_.clear();
    const uint32_t seq = ++addon_check_seq_;
    JsonValue req = JsonValue::MakeObject();
    req.Set("type", JsonValue::MakeStr("addon_check_updates"));
    // Downloads: minutes on a slow line, as an install from the catalog.
    host_->RequestAsync(std::move(req), 600000, [this, seq](std::optional<JsonValue> resp) {
        if (seq != addon_check_seq_) return;  // cancelled, or from before this open
        addon_check_busy_ = false;
        addon_check_done_ = true;
        std::wstring error;
        std::vector<std::wstring> updated;
        if (ReplyOk(resp, &error)) {
            for (const auto& entry : Strings(*resp, "installed")) {  // "<id> <version>"
                const size_t space = entry.find(L' ');
                const std::string id = ombra::NarrowUtf8(entry.substr(0, space));
                const std::wstring version = space == std::wstring::npos ? std::wstring() : entry.substr(space + 1);
                const auto it = std::find_if(addons_.begin(), addons_.end(), [&](const AddonView& a) { return a.id == id; });
                const std::wstring name = it != addons_.end() && !it->name.empty() ? it->name : entry.substr(0, space);
                updated.push_back(version.empty() ? name : ombra::TrF(L"{0} to {1}", {name, version}));
            }
            error = Wide(*resp, "fetch_error");
        }
        if (!updated.empty()) {
            std::wstring list;
            for (size_t i = 0; i < updated.size(); ++i) list += (i ? L", " : L"") + updated[i];
            addon_check_note_ = error.empty() ? ombra::TrF(L"Updated {0}.", {list})
                                              : ombra::TrF(L"Updated {0}, but couldn't look for the rest: {1}", {list, error});
            addon_check_failed_ = !error.empty();
        } else if (!error.empty()) {
            addon_check_note_ = ombra::TrF(L"Couldn't look for updates: {0}", {error});
            addon_check_failed_ = true;
        }
        FetchAddonsAsync();  // the versions now installed, and what waits
        RequestUpdateStatus();  // for those that need a newer Ombra
        RebuildGroupRows(current_dpi_scale_);
        if (host_) host_->RequestRepaint();
    });
    RebuildGroupRows(current_dpi_scale_);
    host_->RequestRepaint();
}

bool SettingsScreen::ShowsOmbraRow() const {
    return addon_check_done_ && rail_.selected == kRailAddons && subtab_[kRailAddons] == 0 && addon_page_.empty();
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

// --- Install and uninstall ----------------------------------------------------------------------

void SettingsScreen::ApplyAddonOfferReply(const JsonValue* resp) {
    addon_offer_busy_ = false;
    addon_offer_.reset();
    addon_offer_trust_ = false;
    addon_offer_error_.clear();
    addon_folder_error_.clear();
    addon_offer_reveal_ = true;  // the card, or why there is none
    if (!resp || !Flag(*resp, "ok")) {
        addon_folder_error_ = resp ? Wide(*resp, "error") : std::wstring();
        if (addon_folder_error_.empty()) addon_folder_error_ = Tr(L"" OMBRA_PRODUCT_NAME "'s engine didn't answer.");
        return;
    }
    AddonOffer o;
    o.token = Narrow(*resp, "token");
    o.id = Narrow(*resp, "addon");
    o.name = Wide(*resp, "name");
    if (o.name.empty()) o.name = ombra::WideFromUtf8(o.id);
    o.author = Wide(*resp, "author");
    o.version = Wide(*resp, "version");
    o.folder = Wide(*resp, "folder");
    o.icon = Wide(*resp, "icon");
    ForgetOldPicture(o.icon, Num(*resp, "icon_time"));
    o.replaces = Wide(*resp, "replaces");
    o.full_access = Narrow(*resp, "access") == "full";
    o.new_full_access = Flag(*resp, "new_full_access");
    auto narrow_list = [&](const char* key) {
        std::vector<std::string> out;
        if (const auto* a = resp->Find(key); a && a->type == JsonValue::Type::Array)
            for (const auto& s : a->arr)
                if (s.type == JsonValue::Type::String) out.push_back(s.str);
        return out;
    };
    o.scopes = narrow_list("scopes");
    o.new_scopes = narrow_list("new_scopes");
    o.clip_actions = Strings(*resp, "clip_actions");
    o.games = Strings(*resp, "games");
    o.on_save = Flag(*resp, "on_save");
    o.desktop = Flag(*resp, "desktop");
    o.new_on_save = Flag(*resp, "new_on_save");
    if (o.token.empty()) {
        addon_folder_error_ = Tr(L"" OMBRA_PRODUCT_NAME "'s engine didn't answer.");
        return;
    }
    addon_offer_ = std::move(o);
}

void SettingsScreen::PickAddonFolder() {
    if (!host_ || addon_offer_busy_) return;
    if (!addon_folder_error_.empty()) {  // the last try's: cancelling this one says nothing
        addon_folder_error_.clear();
        RebuildGroupRows(current_dpi_scale_);
        host_->RequestRepaint();
    }
    PickFolder(L"", host_->OwnerWindow(), [this](const std::wstring& folder) { OfferAddonFolder(folder); },
               [this](FolderRefused why) {
                   if (addon_offer_busy_) return;  // an install asked for meanwhile answers for itself
                   // An offer still open keeps its card: nothing was picked to replace it.
                   addon_folder_error_ = FolderRefusedText(why);
                   addon_offer_reveal_ = true;
                   RebuildGroupRows(current_dpi_scale_);
                   if (host_) host_->RequestRepaint();
               });
}

void SettingsScreen::OfferAddonFolder(const std::wstring& folder) {
    if (!host_ || addon_offer_busy_) return;
    CancelCatalogFetch();  // one install at a time: a folder picked now replaces a download
    DropAddonOffer();
    addon_folder_error_.clear();
    addon_offer_busy_ = true;
    JsonValue req = JsonValue::MakeObject();
    req.Set("type", JsonValue::MakeStr("addon_install_offer"));
    req.Set("folder", JsonValue::MakeStr(ombra::NarrowUtf8(folder)));
    // Copying a large folder aside takes a while. A reply after the user left (DropAddonOffer
    // bumped the sequence) opens nothing, and its staged copy is dropped.
    host_->RequestAsync(std::move(req), 30000, [this, folder, seq = addon_offer_seq_](std::optional<JsonValue> resp) {
        if (seq != addon_offer_seq_) {
            if (resp && Flag(*resp, "ok") && host_) {
                JsonValue drop = JsonValue::MakeObject();
                drop.Set("type", JsonValue::MakeStr("addon_install_drop"));
                drop.Set("token", JsonValue::MakeStr(Narrow(*resp, "token")));
                host_->RequestAsync(std::move(drop), 3000, [](std::optional<JsonValue>) {});
            }
            return;
        }
        ApplyAddonOfferReply(resp ? &*resp : nullptr);
        if (addon_offer_) addon_offer_->folder = folder;
        RebuildGroupRows(current_dpi_scale_);
        if (host_) host_->RequestRepaint();
    });
    RebuildGroupRows(current_dpi_scale_);
    if (host_) host_->RequestRepaint();
}

void SettingsScreen::InstallAddonOffer() {
    if (!host_ || !addon_offer_ || addon_offer_busy_) return;
    addon_offer_busy_ = true;
    addon_offer_error_.clear();
    addon_folder_error_.clear();
    JsonValue req = JsonValue::MakeObject();
    req.Set("type", JsonValue::MakeStr("addon_install"));
    req.Set("token", JsonValue::MakeStr(addon_offer_->token));
    host_->RequestAsync(std::move(req), 30000, [this, token = addon_offer_->token, id = addon_offer_->id](std::optional<JsonValue> resp) {
        std::wstring error;
        const bool ok = ReplyOk(resp, &error);
        if (ok) ForgetLinkUpdateError(id);
        if (!addon_offer_ || addon_offer_->token != token) {  // the page was left meanwhile
            if (ok) FetchAddonsAsync();                       // installed all the same
            return;
        }
        addon_offer_busy_ = false;
        if (ok) {
            addon_offer_.reset();
            addon_offer_trust_ = false;
            FetchAddonsAsync();
        } else {
            // A refusal while it runs keeps the offer: the card stays, saying why. Cancel drops it.
            addon_offer_error_ = error;
        }
        RebuildGroupRows(current_dpi_scale_);
        if (host_) host_->RequestRepaint();
    });
    RebuildGroupRows(current_dpi_scale_);
    if (host_) host_->RequestRepaint();
}

void SettingsScreen::DropAddonOffer() {
    if (addon_offer_ && host_) {
        JsonValue req = JsonValue::MakeObject();
        req.Set("type", JsonValue::MakeStr("addon_install_drop"));
        req.Set("token", JsonValue::MakeStr(addon_offer_->token));
        host_->RequestAsync(std::move(req), 3000, [](std::optional<JsonValue>) {});
    }
    ++addon_offer_seq_;  // an offer still being copied is no longer wanted
    OrphanLinkLookup();
    addon_offer_.reset();
    addon_offer_trust_ = false;
    addon_offer_busy_ = false;
    addon_offer_error_.clear();
}

// A bumped addon_offer_seq_ drops a link lookup's reply, so nothing else would end its "Looking at…".
void SettingsScreen::OrphanLinkLookup() {
    if (link_update_busy_) link_update_.clear();
    link_busy_ = link_update_busy_ = false;
}

// The version its Update failed on is no longer the one installed.
void SettingsScreen::ForgetLinkUpdateError(const std::string& id) {
    if (link_update_ != id || link_update_busy_) return;
    link_update_.clear();
    link_update_error_.clear();
}

void SettingsScreen::UninstallAddon(const std::string& id) {
    if (!host_ || addon_uninstall_busy_) return;
    addon_uninstall_error_.clear();
    addon_uninstall_busy_ = true;
    JsonValue req = JsonValue::MakeObject();
    req.Set("type", JsonValue::MakeStr("addon_uninstall"));
    req.Set("addon", JsonValue::MakeStr(id));
    host_->RequestAsync(std::move(req), 10000, [this, id, seq = addon_uninstall_seq_](std::optional<JsonValue> resp) {
        if (seq != addon_uninstall_seq_) return;  // sent before the overlay last opened
        addon_uninstall_busy_ = false;
        std::wstring error;
        if (ReplyOk(resp, &error)) {
            if (addon_uninstall_ask_ == id) addon_uninstall_ask_.clear();
            if (addon_page_ == id) addon_page_.clear();
            addon_switches_.erase(id);
            addon_updates_.erase(id);
            ForgetLinkUpdateError(id);
        } else if (addon_uninstall_ask_ == id) {
            addon_uninstall_error_ = error;  // the question stays, with why
        }
        FetchAddonsAsync();
        RebuildGroupRows(current_dpi_scale_);
        if (host_) host_->RequestRepaint();
    });
    RebuildGroupRows(current_dpi_scale_);
    if (host_) host_->RequestRepaint();
}

std::shared_ptr<TextFieldControl> SettingsScreen::FocusedAddonTextField() const {
    for (const auto& w : addon_text_fields_)
        if (auto f = w.lock(); f && f->focused) return f;
    return nullptr;
}

void SettingsScreen::OpenAddonPage(const std::string& id) {
    addon_ask_.clear();
    addon_page_ = id;
    addon_open_games_.clear();
    addon_access_open_ = false;
    addon_text_edit_.reset();
    scroll_area_.scroll_y = 0;
    RebuildGroupRows(current_dpi_scale_);
    if (host_) host_->RequestRepaint();
}

void SettingsScreen::OpenMissingSetting(const std::string& id) {
    ShowPage(kRailAddons, 0);
    OpenAddonPage(id);
    addon_ask_ = id;
}

void SettingsScreen::ShowMissingSetting() {
    if (!addons_fetched_ || addons_pending_) return;  // the reply calls it again
    const std::string id = std::exchange(addon_ask_, {});
    if (id.empty() || rail_.selected != kRailAddons || (!addon_page_.empty() && addon_page_ != id)) return;
    const auto a = std::find_if(addons_.begin(), addons_.end(), [&](const AddonView& x) { return x.id == id; });
    if (a == addons_.end()) return;
    if (addon_page_ != id) OpenAddonPage(id);  // a page asked for before the list was in shows the list meanwhile
    const JsonValue all = StagedAddonValues();
    const JsonValue* mine = all.Find(id);
    const auto* missing = FirstMissing(*a, mine && mine->type == JsonValue::Type::Object ? *mine : JsonValue::MakeObject());
    if (!missing) return;
    const std::string setting = missing->id;
    std::string game_switch;
    for (const AddonView::Game& g : a->game_settings)
        if (std::find(g.settings.begin(), g.settings.end(), setting) != g.settings.end()) {
            addon_open_games_.insert(g.exe);
            game_switch = g.switch_id;
        }
    RebuildGroupRows(current_dpi_scale_);
    // Under a game that is off the field takes no keys: its switch comes first.
    if (!FocusById("addon:" + id + ":" + setting) && !game_switch.empty()) FocusById("addon:" + id + ":" + game_switch);
    if (host_) host_->RequestRepaint();
}

// --- Page ---------------------------------------------------------------------------------------

namespace {

// The row an add-on gets in the list and atop its own page: its switch as staged, its status from
// the staged settings (a required one just filled in stops asking).
std::shared_ptr<AddonRow> MakeAddonRow(const AddonView& a, const JsonValue& values, const std::map<std::string, bool>& staged,
                                       std::shared_ptr<const FileIcon> picture) {
    auto row = std::make_shared<AddonRow>();
    row->name = a.name;
    row->icon = {std::move(picture), a.dev ? IconType::Folder : IconType::Puzzle, AddonTint(a.id)};
    row->official = a.bundled || a.catalog;  // the flags, never the author its manifest claims
    if (a.dev) row->by = Tr(L"From a folder");
    else if (!row->official && !a.author.empty()) row->by = ombra::TrF(L"by {0}", {a.author});
    if (!a.link.empty()) row->by = (row->by.empty() ? L"" : row->by + L"  ·  ") + a.link;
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
    } else if (a.state == "too_new") {
        row->status = !a.newer.empty() ? ombra::TrF(L"Update to {0} to use it", {a.newer}) : NeedsOmbraText(a.needs_ombra);
        row->tone = Tone::Warning;
    } else if (a.state == "outdated") {
        row->status = !a.error.empty()    ? a.error  // its developer's: the API version to move to
                      : !a.newer.empty()   ? ombra::TrF(L"Update to {0} to use it", {a.newer})
                      : !a.blocked.empty() ? NeedsOmbraText(a.needs_ombra)
                                           : Tr(L"Needs an update from its author");
        row->tone = Tone::Warning;
    } else if (a.state == "crashed" && !on) {
        row->status = Tr(L"Turned off: it crashed 3 times in 5 minutes");
        row->tone = Tone::Danger;
    } else if (!missing.empty()) {
        row->status = ombra::TrF(L"Needs {0} before it can run", {missing});
        row->tone = Tone::Warning;
    } else if (on && WaitsForCs2(a, values)) {
        row->status = Tr(L"Restart Counter-Strike 2 to get its events");
        row->tone = Tone::Warning;
    } else if (!a.newer.empty()) {
        row->status = ombra::TrF(L"{0} installed  ·  {1} is out", {a.version, a.newer});
    } else if (!a.blocked.empty()) {
        row->status = NextNeedsOmbraText(a.version, a.blocked, a.needs_ombra);
    } else if (!on) {
        row->status = Tr(L"Off");
    } else if (!a.clip_actions.empty()) {
        row->status = ombra::TrF(L"In a clip's menu: {0}", {JoinList(a.clip_actions)});
        if (a.on_save) row->status = std::wstring(Tr(L"Runs on every saved clip")) + L"  ·  " + row->status;
        row->tone = Tone::Good;
    } else if (a.on_save) {
        row->status = Tr(L"Runs on every saved clip");
        row->tone = Tone::Good;
    } else if (a.always) {
        row->status = Tr(L"Runs all the time");
        row->tone = Tone::Good;
    } else if (!a.games.empty()) {
        // Less the games switched off on its page: it doesn't start with those.
        std::vector<std::wstring> games = a.games;
        for (const AddonView::Game& g : a.game_settings) {
            if (GameOn(a, g, values)) continue;
            // One entry: another of its games can have the same title.
            if (const auto it = std::find(games.begin(), games.end(), g.title); it != games.end()) games.erase(it);
        }
        if (games.empty()) {
            row->status = Tr(L"All its games are off");
        } else {
            row->status = AnyGame(games) ? std::wstring(Tr(L"Runs while you play any game"))
                                         : ombra::TrF(L"Runs while you play {0}", {JoinList(games)});
            row->tone = Tone::Good;
        }
    } else {
        row->status = Tr(L"On");
        row->tone = Tone::Good;
    }
    return row;
}

// One plain sentence per permission (protocol.h scope names), as browser stores list them. Which
// clips it reads depends on what starts it: a clip's menu, or (`on_save`) every saved clip.
AccessCard::Line ScopeLine(const std::string& scope, bool on_save, bool in_menu) {
    if (scope == "clip_read" && on_save)
        return {IconType::Film, in_menu ? Tr(L"Read every clip " OMBRA_PRODUCT_NAME " saves, and any clip you use it on")
                                        : Tr(L"Read every clip " OMBRA_PRODUCT_NAME " saves")};
    if (scope == "clips") return {IconType::Save, Tr(L"Save clips from Instant Replay, and mark game moments in your clips and recordings")};
    if (scope == "recording") return {IconType::Record, Tr(L"Start and stop recordings of its own, and mark moments in them")};
    if (scope == "observe") return {IconType::Eye, Tr(L"See what " OMBRA_PRODUCT_NAME " is recording, and when games start and end")};
    if (scope == "control") return {IconType::Toggle, Tr(L"Turn Instant Replay on and off")};
    if (scope == "clip_read") return {IconType::Film, Tr(L"Read the clip you use it on")};
    if (scope == "clip_write") return {IconType::Plus, Tr(L"Save a new clip made from it, beside it in Clips")};
    if (scope == "progress") return {IconType::Bell, Tr(L"Show its progress while it works")};
    if (scope == "cs2_data") return {IconType::Eye, Tr(L"Read your live Counter-Strike 2 match. " OMBRA_PRODUCT_NAME " keeps a small config file in the Counter-Strike 2 folder for this, and removes it when you turn the add-on off")};
    if (scope == "internet") return {IconType::Globe, Tr(L"Use the internet and your local network. It can send out anything it can read")};
    if (scope == "window") return {IconType::AppWindow, Tr(L"Show its own windows. While it runs, it can see your screen")};
    if (scope == "performance") return {IconType::Eye, Tr(L"Read your game's fps and GPU stats")};
    if (scope == "panels") return {IconType::Monitor, Tr(L"Show things over your game")};
    if (scope == "media") return {IconType::Music, Tr(L"See and control media playback (music/video)")};
    return {IconType::Alert, ombra::WideFromUtf8(scope)};  // a newer engine's scope: its name, not nothing
}

std::wstring KeptApart() {
    return Tr(L"Kept apart: it can't open your other files, programs or games.");
}

// "What it can do" on an installed add-on's page: its permissions, then when it runs.
std::shared_ptr<AccessLines> MakeAccessLines(const AddonView& a) {
    auto list = std::make_shared<AccessLines>();
    for (const std::string& s : a.scopes) list->lines.push_back(ScopeLine(s, a.on_save, !a.clip_actions.empty()));
    for (const std::wstring& c : a.clip_actions)
        list->lines.push_back({IconType::Play, ombra::TrF(L"Runs when you pick “{0}” on a clip", {c})});
    if (a.on_save) list->lines.push_back({IconType::Save, Tr(L"Runs every time a clip is saved")});
    if (!a.games.empty())
        list->lines.push_back({IconType::Gamepad2,
                               !a.clip_actions.empty() || a.desktop ? (AnyGame(a.games) ? std::wstring(Tr(L"Runs while you play any game"))
                                                                           : ombra::TrF(L"Runs while you play {0}", {JoinList(a.games)}))
                               : AnyGame(a.games)      ? std::wstring(Tr(L"Runs only while you play a game"))
                                                       : std::wstring(Tr(L"Runs only while you play a game it covers"))});
    if (a.desktop) list->lines.push_back({IconType::Monitor, Tr(L"Runs all the time once you set one of its panels to Always")});
    if (!a.full_access) list->kept = KeptApart();
    return list;
}

// What a game's events come to, folded: "5 marked, 1 clipped, 1 off".
std::wstring EventSummary(const AddonView& a, const AddonView::Game& g, const JsonValue& values) {
    if (!GameOn(a, g, values)) return Tr(L"Off");
    size_t marked = 0, clipped = 0, off = 0;
    for (const std::string& id : g.settings) {
        const AddonView::Setting* s = FindSetting(a, id);
        if (!s || s->type != "event") continue;
        const JsonValue* v = ValueOf(values, *s);
        if (v->str == "clip") ++clipped;
        else if (v->str == "marker") ++marked;
        else ++off;
    }
    std::vector<std::wstring> parts;
    if (marked) parts.push_back(ombra::TrNF(marked, L"{0} marked", L"{0} marked", {std::to_wstring(marked)}));
    if (clipped) parts.push_back(ombra::TrNF(clipped, L"{0} clipped", L"{0} clipped", {std::to_wstring(clipped)}));
    if (off) parts.push_back(ombra::TrNF(off, L"{0} off", L"{0} off", {std::to_wstring(off)}));
    return JoinList(parts);
}

}  // namespace

std::shared_ptr<Widget> SettingsScreen::MakeAddonFolderError() {
    auto row = std::make_shared<SettingRow>();
    const bool no_folder = addon_folder_error_ == FolderRefusedText(FolderRefused::NoDialog);
    row->title = no_folder ? Tr(L"No add-on was installed") : Tr(L"Couldn't install from that folder");
    row->note = addon_folder_error_;
    row->note_tone = SettingRow::Tone::Error;
    auto close = std::make_shared<ButtonControl>();
    close->id = "addon-folder-error-ok";
    close->label = Tr(L"OK");
    close->in_row = true;
    close->on_click = [this] {
        addon_folder_error_.clear();
        RebuildGroupRows(current_dpi_scale_);
        if (host_) host_->RequestRepaint();
    };
    row->controls.push_back(close);
    if (addon_offer_reveal_) {
        reveal_ = row;
        addon_offer_reveal_ = false;
    }
    return row;
}

std::shared_ptr<Widget> SettingsScreen::MakeAddonAccessCard() {
    const AddonOffer& o = *addon_offer_;
    const bool update = !o.replaces.empty();
    // An update warns about full access only when it newly asks for it.
    const bool warn = o.full_access && (!update || o.new_full_access);
    auto card = std::make_shared<AccessCard>();
    card->icon = {AddonPicture(o.icon), IconType::Puzzle, AddonTint(o.id)};
    card->title = update ? ombra::TrF(L"Update {0}?", {o.name}) : ombra::TrF(L"Install {0}?", {o.name});
    const std::wstring version = update ? o.replaces + L" → " + o.version : o.version;
    card->by = o.author.empty() ? version : ombra::TrF(L"by {0}", {o.author}) + L"  ·  " + version;
    const CatalogSource* list = nullptr;
    if (!o.catalog_id.empty())
        if (const auto c = std::find_if(catalog_.begin(), catalog_.end(), [&](const CatalogAddon& x) { return x.id == o.catalog_id; });
            c != catalog_.end() && !c->source.empty())
            for (const auto& s : catalog_sources_)
                if (s.id == c->source) list = &s;
    card->source = !o.link.empty() ? ombra::TrF(L"From {0}, release {1}", {o.link, o.release}) + L"  ·  " + Tr(L"not checked by " OMBRA_PRODUCT_NAME)
                   : list          ? ombra::TrF(L"From {0}", {list->name}) + L"  ·  " + Tr(L"not checked by " OMBRA_PRODUCT_NAME)
                   : o.catalog_id.empty()
                       ? ombra::TrF(L"From {0}", {o.folder}) + L"  ·  " + Tr(L"not checked by " OMBRA_PRODUCT_NAME)
                       : Tr(L"From " OMBRA_PRODUCT_NAME "'s add-on catalog, checked against its checksum");
    if (warn) {
        card->warn_title = Tr(L"Full access to your files and network");
        card->warn_body = Tr(L"Like any program you install. Nothing holds it to the list below: that is its author's own description.");
    }
    std::vector<AccessCard::Line> can, already;
    for (const auto& s : o.scopes) {
        // An update that now runs on every saved clip reads clips it couldn't before.
        const bool is_new = !update || std::find(o.new_scopes.begin(), o.new_scopes.end(), s) != o.new_scopes.end() ||
                            (o.new_on_save && s == "clip_read");
        (is_new ? can : already).push_back(ScopeLine(s, o.on_save, !o.clip_actions.empty()));
    }
    const bool run_is_new = update && o.new_on_save;
    if (run_is_new) can.push_back({IconType::Save, Tr(L"Run every time a clip is saved")});
    if (update) {
        card->sections.push_back({ombra::TrF(L"NEW IN {0}", {o.version}), can, false});
        card->sections.push_back({Tr(L"ALREADY ALLOWED"), already, true});
    } else {
        card->sections.push_back({o.full_access ? Tr(L"WHAT IT SAYS IT DOES") : Tr(L"WHAT IT CAN DO"), can, false});
    }
    AccessCard::Section runs{Tr(L"WHEN IT RUNS"), {}, false};
    for (const auto& a : o.clip_actions) runs.lines.push_back({IconType::Play, ombra::TrF(L"When you pick “{0}” on a clip", {a})});
    if (!o.games.empty())
        runs.lines.push_back({IconType::Gamepad2, AnyGame(o.games) ? std::wstring(Tr(L"While you play any game"))
                                                                   : ombra::TrF(L"While you play {0}", {JoinList(o.games)})});
    if (o.desktop) runs.lines.push_back({IconType::Monitor, Tr(L"All the time, once you set one of its panels to Always")});
    if (o.on_save && !run_is_new) runs.lines.push_back({IconType::Save, Tr(L"Every time a clip is saved")});
    if (!runs.lines.empty()) card->sections.push_back(std::move(runs));
    // Nothing vouches for the next release of a repo or a shared list: whoever controls it ships it.
    // So those never update by themselves (the catalog's pinned hashes are what allow that).
    if (!o.link.empty() || list)
        card->sections.push_back({Tr(L"UPDATES"), {{IconType::Replay, Tr(L"Its new releases wait for you to press Update: nobody checks them")}}, true});
    if (!o.full_access)
        card->kept = KeptApart();
    card->error = addon_offer_error_;
    if (addon_offer_reveal_) {
        reveal_ = card;
        addon_offer_reveal_ = false;
    }

    card->install = std::make_shared<ButtonControl>();
    card->install->id = "addon-offer-install";
    card->install->kind = ButtonControl::Kind::Primary;
    card->install->in_row = true;
    card->install->label = addon_offer_busy_ && update ? Tr(L"Updating…")
                           : addon_offer_busy_         ? Tr(L"Installing…")
                           : update                    ? Tr(L"Update")
                           : warn            ? Tr(L"Install with full access")
                                             : Tr(L"Install");
    card->install->enabled = !addon_offer_busy_ && (!warn || addon_offer_trust_);
    card->install->on_click = [this] { InstallAddonOffer(); };
    card->cancel = std::make_shared<ButtonControl>();
    card->cancel->id = "addon-offer-cancel";
    card->cancel->label = Tr(L"Cancel");
    card->cancel->in_row = true;
    card->cancel->enabled = !addon_offer_busy_;  // the install is already under way
    card->cancel->on_click = [this] {
        DropAddonOffer();
        RebuildGroupRows(current_dpi_scale_);
        if (host_) host_->RequestRepaint();
    };
    if (warn) {
        card->trust = std::make_shared<TickControl>();
        card->trust->id = "addon-trust";
        card->trust->label = o.author.empty() ? Tr(L"I trust whoever made it with my files")
                                              : ombra::TrF(L"I trust {0} with my files", {o.author});
        card->trust->on = addon_offer_trust_;
        card->trust->on_change = [this](bool on) {
            addon_offer_trust_ = on;
            RebuildGroupRows(current_dpi_scale_);
            if (host_) host_->RequestRepaint();
        };
    }
    return card;
}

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
        // Install sits in the header, so it is there with or without Developer, and the access
        // card opens right under it.
        auto install = std::make_shared<IconButtonControl>();
        install->id = "addon-from-folder";
        install->glyph = IconButtonControl::Glyph::Icon;
        install->icon = IconType::Folder;
        install->tooltip = Tr(L"Install from a folder");
        install->enabled = !addon_offer_busy_;
        install->on_click = [this] { PickAddonFolder(); };
        card->actions = {install};
        // A catalog offer's card opens on Browse, under its row.
        if (!addon_folder_error_.empty()) card->rows.push_back(MakeAddonFolderError());
        if (addon_offer_ && addon_offer_->catalog_id.empty() && addon_offer_->link.empty()) card->rows.push_back(MakeAddonAccessCard());
        size_t n = 0;
        for (const auto& a : addons_) {
            if (a.dev) continue;
            ++n;
            const JsonValue* mine = values.Find(a.id);
            auto row = MakeAddonRow(a, mine ? *mine : JsonValue::MakeObject(), addon_switches_, AddonPicture(a.icon));
            if (a.HasPage()) {
                auto link = std::make_shared<LinkControl>();
                link->id = "addon-settings:" + a.id;
                link->icon = IconType::Sliders;
                link->label = Tr(L"Its settings");
                link->on_click = [this, id = a.id] { OpenAddonPage(id); };
                row->controls.push_back(link);
            }
            if (!a.newer.empty() && a.catalog) {  // the catalog's newer version: as Browse's Update
                const bool fetching = catalog_fetching_ == a.id;
                const auto refused  = catalog_refusals_.find(a.id);
                auto update = std::make_shared<ButtonControl>();
                update->id = "addon-update:" + a.id;
                update->in_row = true;
                if (fetching) {
                    row->status = Tr(L"Downloading and checking it…");
                    update->label = Tr(L"Cancel");
                    update->on_click = [this] {
                        CancelCatalogFetch();
                        RebuildGroupRows(current_dpi_scale_);
                        if (host_) host_->RequestRepaint();
                    };
                } else {
                    if (refused != catalog_refusals_.end()) {
                        row->status = refused->second;
                        row->tone = AddonRow::Tone::Danger;
                    }
                    update->label = refused != catalog_refusals_.end() ? Tr(L"Try again") : Tr(L"Update");
                    update->enabled = catalog_fetching_.empty() && !addon_offer_busy_ && !addon_check_busy_;
                    update->on_click = [this, id = a.id, version = ombra::NarrowUtf8(a.newer)] {
                        CatalogAddon c;
                        c.id = id;
                        c.version = version;
                        InstallFromCatalog(c, true);
                    };
                }
                const bool offered = addon_offer_ && addon_offer_->id == a.id && addon_offer_->on_installed;
                if (!offered) row->controls.push_back(update);
            } else if (!a.newer.empty()) {  // from a link: a new release waits for the user
                auto update = std::make_shared<ButtonControl>();
                update->id = "addon-update:" + a.id;
                update->label = Tr(L"Update");
                update->in_row = true;
                update->enabled = !link_busy_ && !link_update_busy_;
                update->on_click = [this, id = a.id, link = a.link] { RequestLinkOffer(link, id); };
                const bool offered = addon_offer_ && addon_offer_->id == a.id;  // its card answers instead
                if (!offered) row->controls.push_back(update);
                if (link_update_ == a.id && link_update_busy_) row->status = ombra::TrF(L"Looking at {0}…", {a.link});
            }
            // Outlives the button: a release found to hold nothing newer is no longer offered. One
            // that needs a newer Ombra already says so in the row's status.
            if (link_update_ == a.id && !link_update_error_.empty() && a.blocked.empty()) {
                row->status = link_update_error_;
                row->tone = AddonRow::Tone::Danger;
            }
            switch_for(a, *row);
            // Uninstall: from the row's menu, then a question in place under the row.
            auto more = std::make_shared<IconButtonControl>();
            more->glyph = IconButtonControl::Glyph::More;
            more->id = "addon-menu:" + a.id;
            more->tooltip = Tr(L"More");
            IconButtonControl* raw = more.get();
            more->on_click = [this, raw, id = a.id, catalog = a.catalog] {
                if (!host_) return;
                Rect at = raw->bounds;
                at.top -= scroll_area_.scroll_y;
                at.bottom -= scroll_area_.scroll_y;
                std::vector<MenuItem> items;
                // A catalog add-on's own say in Update add-ons automatically: a tick, staged like
                // its switch; greyed while that switch, as staged, is off for all of them.
                int upd_row = -1;
                bool upd_on = true;
                if (catalog) {
                    const auto it = std::find_if(addons_.begin(), addons_.end(), [&](const AddonView& v) { return v.id == id; });
                    if (it != addons_.end()) upd_on = it->updates;
                    if (const auto st = addon_updates_.find(id); st != addon_updates_.end()) upd_on = st->second;
                    const auto* all = EffectiveConfigValue("updates.addons");
                    MenuItem upd;
                    upd.label = Tr(L"Update by itself");
                    upd.icon = upd_on ? IconType::Check : IconType::None;
                    upd.enabled = !(all && all->type == JsonValue::Type::Bool && !all->b);
                    upd_row = static_cast<int>(items.size());
                    items.push_back(upd);
                }
                MenuItem un;
                un.label = Tr(L"Uninstall");
                un.icon = IconType::Trash;
                un.danger = true;
                un.enabled = !addon_uninstall_busy_;
                items.push_back(un);
                const int un_row = static_cast<int>(items.size()) - 1;
                host_->ShowMenu(
                    at, items,
                    [this, id, un_row, upd_row, upd_on](int row, int) {
                        if (row == upd_row) {
                            const auto it = std::find_if(addons_.begin(), addons_.end(), [&](const AddonView& v) { return v.id == id; });
                            if (it != addons_.end()) StageAddonUpdates(*it, !upd_on);
                            return;
                        }
                        if (row != un_row) return;
                        addon_uninstall_ask_ = id;
                        addon_uninstall_error_.clear();
                        RebuildGroupRows(current_dpi_scale_);
                        if (host_) host_->RequestRepaint();
                    },
                    nullptr, true);
            };
            if (!a.bundled) row->controls.push_back(more);
            else row->menu_gap = std::any_of(addons_.begin(), addons_.end(), [](const AddonView& o) { return !o.dev && !o.bundled; });
            card->rows.push_back(row);
            // An update from its repo, or one pressed here from the catalog: the card opens under
            // the add-on it replaces.
            if (addon_offer_ && addon_offer_->id == a.id && (!addon_offer_->link.empty() || addon_offer_->on_installed))
                card->rows.push_back(MakeAddonAccessCard());
            if (addon_uninstall_ask_ == a.id) card->rows.push_back(MakeUninstallAsk(a));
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

    // Updates: the switch for all catalog add-ons (each can opt out from its ⋯ menu), and Check
    // now, which also looks up the releases of add-ons installed from a link.
    if (const FieldSpec* spec = FindSpec("updates.addons")) {
        auto card = std::make_shared<CardContainer>();
        card->title = Tr(L"Updates");
        auto check = std::make_shared<ButtonControl>();
        check->id = "addon-check-updates";
        check->icon = addon_check_busy_ ? IconType::None : IconType::Replay;
        check->label = addon_check_busy_ ? Tr(L"Cancel") : Tr(L"Check now");
        check->also = {{Tr(L"Check now"), IconType::Replay}, {Tr(L"Cancel"), IconType::None}};
        // The engine checks with the saved switches: an unsaved one would be ignored.
        const bool unsaved = pending_changes_.count("updates.addons") || !addon_updates_.empty();
        check->enabled = addon_check_busy_ || (catalog_fetching_.empty() && !addon_offer_busy_ && !link_update_busy_ && !unsaved);
        check->on_click = [this] {
            if (!addon_check_busy_) {
                CheckAddonUpdates();
                return;
            }
            addon_check_busy_ = false;
            ++addon_check_seq_;  // its reply, cancelled or not, says nothing more
            if (host_) {
                JsonValue req = JsonValue::MakeObject();
                req.Set("type", JsonValue::MakeStr("addon_fetch_cancel"));
                host_->RequestAsync(std::move(req), 3000, [this](std::optional<JsonValue>) { FetchAddonsAsync(); });
            }
            RebuildGroupRows(current_dpi_scale_);
            if (host_) host_->RequestRepaint();
        };
        card->actions = {check};
        auto row = std::make_shared<SettingRow>();
        row->title = Tr(L"Update add-ons automatically");
        std::wstring help = Tr(L"Add-ons from " OMBRA_PRODUCT_NAME "'s catalog update when " OMBRA_PRODUCT_NAME
                               " looks for its own updates. One that asks for more access waits for you.");
        const auto* looks = EffectiveConfigValue("updates.check");
        if (looks && looks->type == JsonValue::Type::Bool && !looks->b)
            help = help + L" " + Tr(L"Looking for " OMBRA_PRODUCT_NAME "'s updates is off (Advanced), so they update only from Check now.");
        row->help = std::move(help);
        row->controls.push_back(MakeSwitch(*spec));
        if (addon_check_busy_) {
            row->note = Tr(L"Looking for updates\u2026");
        } else if (addon_check_failed_) {
            row->note = addon_check_note_;
            row->note_tone = SettingRow::Tone::Error;
        } else if (!addon_check_note_.empty()) {
            row->note = addon_check_note_;
            row->note_tone = SettingRow::Tone::Good;
        } else if (addon_check_done_ && !addons_pending_) {
            // Each add-on counts once. One that needs a newer Ombra has the row below, and isn't up
            // to date. A linked folder is its developer's.
            size_t waiting = 0, outdated = 0;
            bool   behind = false;
            std::wstring outdated_name;
            for (const AddonView& a : addons_) {
                if (a.dev) continue;
                if (!a.newer.empty()) {
                    ++waiting;
                } else if (!a.blocked.empty() || a.state == "too_new") {
                    behind = true;
                } else if (a.state == "outdated") {
                    ++outdated;
                    outdated_name = a.name;
                }
            }
            if (waiting == 1) {
                row->note = Tr(L"An update waits for you above.");
            } else if (waiting > 1) {
                row->note = ombra::TrF(L"{0} updates wait for you above.", {std::to_wstring(waiting)});
            } else if (outdated == 1) {
                row->note = ombra::TrF(L"{0} needs an update from its author.", {outdated_name});
            } else if (outdated > 1) {
                row->note = ombra::TrF(L"{0} add-ons need an update from their authors.", {std::to_wstring(outdated)});
            } else if (!behind) {
                row->note = Tr(L"Every add-on is up to date.");
                row->note_tone = SettingRow::Tone::Good;
            }
        }
        card->rows.push_back(row);
        // Its own row, beside whatever the check itself had to say.
        if (addon_check_done_ && !addon_check_busy_ && !addons_pending_) {
            OmbraRowText text = AddonsNeedOmbra(addons_, update_, static_cast<int64_t>(std::time(nullptr)));
            if (!text.title.empty()) {
                auto needs = std::make_shared<SettingRow>();
                needs->title = std::move(text.title);
                needs->help = std::move(text.help);
                if (text.button != OmbraRowText::Button::None) {
                    const bool update = text.button == OmbraRowText::Button::Update;
                    auto button = std::make_shared<ButtonControl>();
                    button->id = "addon-update-ombra";
                    button->label = update ? Tr(L"Update " OMBRA_PRODUCT_NAME) : Tr(L"Look for it");
                    if (update) button->kind = ButtonControl::Kind::Primary;
                    button->in_row = true;
                    button->on_click = [this, update] {
                        if (update) ShowWhatsNew(host_, update_, update_seeded_, [this] { RequestUpdateStatus(); });
                        else SendUpdateCommand("update_check");
                    };
                    needs->controls.push_back(button);
                }
                card->rows.push_back(needs);
            }
        }
        sec.AddRow(card);
    }

    // Developer: the switch, then each linked folder.
    if (const FieldSpec* spec = FindSpec("developer.addons")) {
        auto card = std::make_shared<CardContainer>();
        card->title = Tr(L"Developer");
        auto row = std::make_shared<SettingRow>();
        row->title = Tr(L"Run add-ons you're making");
        row->help = Tr(L"\"ombra addon dev FOLDER\" links one, and it runs without being installed. They aren't reviewed or signed.");
        auto sw = MakeSwitch(*spec);
        row->controls.push_back(sw);
        card->rows.push_back(row);
        const auto* saved = current_config_.Find("developer.addons");
        const bool saved_on = saved && saved->type == JsonValue::Type::Bool && saved->b;
        if (sw->on && saved_on) {
            for (const auto& a : addons_) {
                if (!a.dev) continue;
                const JsonValue* mine = values.Find(a.id);
                auto r = MakeAddonRow(a, mine ? *mine : JsonValue::MakeObject(), addon_switches_, AddonPicture(a.icon));
                r->by = a.folder;
                r->by_is_folder = true;
                if (a.state != "broken" && a.HasPage()) {
                    auto link = std::make_shared<LinkControl>();
                    link->id = "addon-settings:" + a.id;
                    link->icon = IconType::Sliders;
                    link->label = Tr(L"Its settings");
                    link->on_click = [this, id = a.id] { OpenAddonPage(id); };
                    r->controls.push_back(link);
                }
                auto unlink = std::make_shared<ButtonControl>();
                unlink->id = "addon-unlink:" + a.id;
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
    JsonValue mine = mine_p && mine_p->type == JsonValue::Type::Object ? *mine_p : JsonValue::MakeObject();
    DropUnfit(a.id, mine);

    auto back = std::make_shared<LinkControl>();
    back->id = "addons-back";
    back->icon = IconType::Back;
    back->chevron = false;
    back->label = Tr(L"Add-ons");
    back->on_click = [this] { OpenAddonPage({}); };
    sec.items.push_back({back, 6.0f});

    {
        auto card = std::make_shared<CardContainer>();
        auto row = MakeAddonRow(a, mine, addon_switches_, AddonPicture(a.icon));
        row->chevron_gap = !a.game_settings.empty();
        if (a.Switchable()) {
            auto sw = std::make_shared<SwitchControl>();
            sw->id = "addon:" + a.id;
            sw->large = !a.game_settings.empty();  // as the games' under it
            const auto st = addon_switches_.find(a.id);
            sw->on = st != addon_switches_.end() ? st->second : a.Enabled();
            sw->on_change = [this, a](bool on) { StageAddonSwitch(a, on); };
            row->controls.push_back(sw);
        }
        card->rows.push_back(row);
        if (a.ShowsPanels() && (a.state == "ready" || !a.Enabled())) {
            auto hud = std::make_shared<SettingRow>();
            hud->title = Tr(L"In your HUD");
            hud->help  = a.Enabled() ? Tr(L"Where it shows over your game, its size and its look.") : Tr(L"Turn it on and save to arrange it.");
            auto arrange = std::make_shared<ButtonControl>();
            arrange->id = "addon-arrange";
            arrange->label = Tr(L"Arrange");
            arrange->icon = IconType::Layout;
            arrange->in_row = true;
            arrange->enabled = a.state == "ready";
            arrange->on_click = [this, id = a.id, name = a.name] { host_->ArrangeAddon(id, name); };
            hud->controls.push_back(arrange);
            card->rows.push_back(hud);
        }
        if (auto access = MakeAccessLines(a); !access->lines.empty()) {
            auto fold = std::make_shared<FoldRow>();
            fold->id = "addon-access";
            fold->title = a.full_access ? Tr(L"What it says it does") : Tr(L"What it can do");
            fold->open = addon_access_open_;
            fold->on_toggle = [this] {
                addon_access_open_ = !addon_access_open_;
                RebuildGroupRows(current_dpi_scale_);
                if (host_) host_->RequestRepaint();
            };
            card->rows.push_back(fold);
            if (addon_access_open_) card->rows.push_back(access);
        }
        sec.AddRow(card);
    }

    std::set<std::string> in_a_game;
    for (const AddonView::Game& g : a.game_settings) {
        in_a_game.insert(g.switch_id);
        in_a_game.insert(g.settings.begin(), g.settings.end());
        auto card = std::make_shared<CardContainer>();
        card->rows.push_back(MakeAddonGameRow(a, g, mine));
        sec.AddRow(card);
    }

    // The settings no game has.
    auto card = std::make_shared<CardContainer>();
    card->title = Tr(L"Settings");
    for (const auto& s : a.settings)
        if (!in_a_game.count(s.id)) card->rows.push_back(MakeAddonSettingRow(a.id, s, mine, true));
    if (card->rows.empty() && a.game_settings.empty()) {
        auto info = std::make_shared<InfoLine>();
        info->text = Tr(L"It has no settings.");
        card->rows.push_back(info);
    }
    if (!card->rows.empty()) {
        const auto ours = [in_a_game](const auto& kv) { return !in_a_game.count(kv.first); };
        auto reset = std::make_shared<ButtonControl>();
        reset->id = "addon-reset:" + a.id;
        reset->label = Tr(L"Reset to defaults");
        reset->enabled = std::any_of(mine.obj.begin(), mine.obj.end(), ours);
        reset->on_click = [this, id = a.id, ours] { ResetAddonValues(id, ours); };
        card->actions = {reset};
        sec.AddRow(card);
    }
    groups_.push_back(std::move(sec));
}

void SettingsScreen::ResetAddonValues(const std::string& addon,
                                      const std::function<bool(const std::pair<std::string, JsonValue>&)>& which) {
    addon_text_edit_.reset();
    JsonValue staged = StagedAddonValues();
    for (auto& [id, values] : staged.obj)
        if (id == addon) {
            std::erase_if(values.obj, which);
            DropUnfit(addon, values);
        }
    std::erase_if(staged.obj, [&](const auto& kv) { return kv.first == addon && kv.second.obj.empty(); });
    StageAddonValues(staged);
}

std::shared_ptr<Widget> SettingsScreen::MakeAddonGameRow(const AddonView& a, const AddonView::Game& g, const JsonValue& mine) {
    auto row = std::make_shared<GameSettingsRow>();
    row->name = g.title;
    row->summary = EventSummary(a, g, mine);
    row->help = g.description;
    row->icon = AddonPicture(g.icon);
    const bool on = GameOn(a, g, mine);
    row->on = std::make_shared<SwitchControl>();
    row->on->id = "addon:" + a.id + ":" + g.switch_id;
    row->on->large = true;
    row->on->on = on;
    row->on->on_change = [this, addon = a.id, setting = g.switch_id](bool v) { StageAddonValue(addon, setting, JsonValue::MakeBool(v)); };
    row->open = addon_open_games_.count(g.exe) != 0;
    row->head->id = row->on->id + ":fold";
    row->head->on_click = [this, exe = g.exe] {
        if (!addon_open_games_.erase(exe)) addon_open_games_.insert(exe);
        RebuildGroupRows(current_dpi_scale_);
        if (host_) host_->RequestRepaint();
    };
    if (!row->open) return row;

    // Only what is under it: the switch stays as the user put it, and so do the other games.
    const auto ours = [ids = g.settings](const auto& kv) { return std::find(ids.begin(), ids.end(), kv.first) != ids.end(); };
    row->reset = std::make_shared<ButtonControl>();
    row->reset->id = row->on->id + ":reset";
    row->reset->label = Tr(L"Reset to defaults");
    row->reset->in_row = true;
    row->reset->enabled = on && std::any_of(mine.obj.begin(), mine.obj.end(), ours);
    row->reset->on_click = [this, id = a.id, ours] { ResetAddonValues(id, ours); };
    for (const std::string& id : g.settings)
        if (const AddonView::Setting* s = FindSetting(a, id)) row->rows.push_back(MakeAddonSettingRow(a.id, *s, mine, on));
    return row;
}

std::shared_ptr<Widget> SettingsScreen::MakeAddonSettingRow(const std::string& addon, const AddonView::Setting& s,
                                                            const JsonValue& mine, bool enabled) {
    if (s.type == "info") {
        auto info = std::make_shared<InfoLine>();
        info->text = s.title;
        return info;
    }
    const JsonValue* v = ValueOf(mine, s);
    auto row = std::make_shared<SettingRow>();
    row->title = s.title;
    row->help = s.description;
    row->enabled = enabled;
    const std::string setting = s.id;
    auto add = [&](std::shared_ptr<Control> c) {
        c->id = "addon:" + addon + ":" + setting;
        c->enabled = enabled;
        row->controls.push_back(std::move(c));
    };
    // The stored value's place among `values`, and what picking another stages.
    auto picked = [&](const std::vector<std::string>& values, int fallback) {
        const auto it = std::find(values.begin(), values.end(), v && v->type == JsonValue::Type::String ? v->str : std::string());
        return it == values.end() ? fallback : static_cast<int>(it - values.begin());
    };
    auto pick = [this, addon, setting](std::vector<std::string> values) {
        return [this, addon, setting, values = std::move(values)](int i) {
            if (i >= 0 && i < static_cast<int>(values.size())) StageAddonValue(addon, setting, JsonValue::MakeStr(values[i]));
        };
    };
    const auto needed = [&](const std::wstring& text) {
        if (!s.required || !text.empty()) return;
        row->note = Tr(L"Needed before it can run");
        row->note_tone = SettingRow::Tone::Warning;
    };
    if (s.type == "checkbox") {
        auto sw = std::make_shared<SwitchControl>();
        sw->on = v && v->type == JsonValue::Type::Bool && v->b;
        sw->on_change = [this, addon, setting](bool on) { StageAddonValue(addon, setting, JsonValue::MakeBool(on)); };
        add(sw);
    } else if (s.type == "number") {
        auto sl = std::make_shared<SliderControl>();
        sl->min = s.min;
        sl->max = NearestFit(s, s.max);
        sl->step = s.step;
        sl->value = v && v->type == JsonValue::Type::Number ? v->num : s.min;
        sl->on_change = [this, addon, s](double x) { StageAddonValue(addon, s.id, JsonValue::MakeNum(NearestFit(s, x))); };
        add(sl);
    } else if (s.type == "event") {
        const std::vector<std::string> values{"off", "marker", "clip"};
        auto seg = std::make_shared<SegmentedControl>();
        seg->options = {Tr(L"Off"), Tr(L"Marker"), Tr(L"Clip")};
        seg->selected = picked(values, 0);
        seg->on_change = pick(values);
        row->mark = s.marker;
        row->mark_important = s.important;
        row->faded = seg->selected == 0;  // places none
        add(seg);
    } else if (s.type == "dropdown") {
        auto sel = std::make_shared<SelectControl>();
        std::vector<std::string> values;
        for (const auto& [value, title] : s.options) {
            sel->options.push_back(title.empty() ? ombra::WideFromUtf8(value) : title);
            values.push_back(value);
        }
        sel->selected = picked(values, sel->selected);
        sel->on_change = pick(values);
        OpenMenuFrom(sel);
        add(sel);
    } else if (s.type == "text") {
        auto field = std::make_shared<TextFieldControl>();
        add(field);
        field->text = v && v->type == JsonValue::Type::String ? ombra::WideFromUtf8(v->str) : std::wstring();
        field->placeholder = s.required ? Tr(L"Required") : std::wstring();
        // What the engine would refuse never gets typed: control characters, past max_length bytes.
        field->accept_char = [](wchar_t c) { return c >= 0x20 && c != 0x7f; };
        field->width_dip = 260.0f;
        field->max_length = s.max_length;  // characters; the bytes are checked below
        if (enabled && addon_text_edit_ && addon_text_edit_->field_id == field->id) {
            field->focused = true;
            field->SetCaret(addon_text_edit_->caret);
        }
        addon_text_fields_.push_back(field);
        const size_t max_bytes = field->max_paste_bytes = s.max_length;
        const std::wstring built = field->text;
        const size_t built_caret = field->focused ? field->Caret() : built.size();
        std::weak_ptr<TextFieldControl> weak = field;
        field->on_edit = [this, addon, setting, max_bytes, built, built_caret, weak](const std::wstring& text) {
            std::optional<std::string> utf8 = TextWithin(text, max_bytes);
            if (!utf8) {
                // Past the engine's limit: the edit doesn't land. Every landed edit
                // rebuilds the page, so `built` is the text just before this one.
                if (auto f = weak.lock()) {
                    f->text = built;
                    f->SetCaret((std::min)(built_caret, built.size()));
                }
                return;
            }
            StageAddonValue(addon, setting, JsonValue::MakeStr(std::move(*utf8)));
        };
        needed(field->text);
    } else if (s.type == "template") {
        auto field = std::make_shared<TemplateFieldControl>();
        add(field);
        FillTemplateField(s, *field);
        field->text = v && v->type == JsonValue::Type::String ? ombra::WideFromUtf8(v->str) : std::wstring();
        WireTemplateField(field, s.def.type == JsonValue::Type::String ? s.def.str : std::string(),
                          [this, addon, setting](const std::string& text) { StageAddonValue(addon, setting, JsonValue::MakeStr(text)); });
        row->align_top = true;
        needed(field->text);
    }
    return row;
}

std::shared_ptr<Widget> SettingsScreen::MakeUninstallAsk(const AddonView& a) {
    auto row = std::make_shared<SettingRow>();
    row->title = ombra::TrF(L"Uninstall {0}?", {a.name});
    row->help = Tr(L"It goes with its settings and anything it kept; installing it again starts it fresh.");
    if (!addon_uninstall_error_.empty()) {
        row->note = addon_uninstall_error_;
        row->note_tone = SettingRow::Tone::Error;
    }
    auto cancel = std::make_shared<ButtonControl>();
    cancel->id = "addon-uninstall-cancel";
    cancel->label = Tr(L"Cancel");
    cancel->in_row = true;
    cancel->on_click = [this] {
        addon_uninstall_ask_.clear();
        addon_uninstall_error_.clear();
        RebuildGroupRows(current_dpi_scale_);
        if (host_) host_->RequestRepaint();
    };
    auto go = std::make_shared<ButtonControl>();
    go->id = "addon-uninstall";
    go->label = addon_uninstall_busy_ ? Tr(L"Uninstalling…") : Tr(L"Uninstall");
    go->kind = ButtonControl::Kind::Danger;
    go->in_row = true;
    go->enabled = !addon_uninstall_busy_;
    cancel->enabled = !addon_uninstall_busy_;
    go->on_click = [this, id = a.id] { UninstallAddon(id); };
    row->controls = {cancel, go};
    return row;
}

// --- Browse -------------------------------------------------------------------------------------

void SettingsScreen::ApplyCatalogReply(const JsonValue* resp) {
    catalog_pending_ = false;
    catalog_fetched_ = true;
    catalog_error_.clear();
    if (!resp || !Flag(*resp, "ok")) {
        catalog_error_ = resp ? Wide(*resp, "error") : std::wstring();
        if (catalog_error_.empty()) catalog_error_ = Tr(L"" OMBRA_PRODUCT_NAME "'s engine didn't answer.");
        return;  // keep what an earlier reply listed
    }
    catalog_missing_ = Flag(*resp, "missing");
    if (!catalog_missing_) catalog_error_ = Wide(*resp, "fetch_error");  // the cached copy still lists
    catalog_.clear();
    if (const auto* arr = resp->Find("addons"); arr && arr->type == JsonValue::Type::Array) {
        for (const auto& o : arr->arr) {
            CatalogAddon c;
            c.id = Narrow(o, "addon");
            c.version = Narrow(o, "version");
            if (c.id.empty() || c.version.empty()) continue;
            c.group = Narrow(o, "group");
            c.name = Wide(o, "name");
            if (c.name.empty()) c.name = ombra::WideFromUtf8(c.id);
            c.author = Wide(o, "author");
            c.description = Wide(o, "description");
            c.source = Narrow(o, "source");
            c.icon = Wide(o, "icon");
            c.full_access = Narrow(o, "access") == "full";
            if (o.Find("needs_ombra")) c.needs_ombra = Wide(o, "needs_ombra");
            c.outdated = Flag(o, "outdated");
            catalog_.push_back(std::move(c));
        }
    }
    // The lists the user added, in the order added; each add-on above names its list in `source`.
    catalog_sources_.clear();
    if (const auto* arr = resp->Find("sources"); arr && arr->type == JsonValue::Type::Array)
        for (const auto& o : arr->arr) {
            CatalogSource s{Narrow(o, "id"), Wide(o, "name"), Wide(o, "author"), Wide(o, "url")};
            if (s.id.empty()) continue;
            if (s.name.empty()) s.name = s.url;
            catalog_sources_.push_back(std::move(s));
        }
    // A card or a download shows under its row: with the row gone from the list, nothing could
    // answer or cancel it.
    auto listed = [&](const std::string& id) {
        return std::any_of(catalog_.begin(), catalog_.end(), [&](const CatalogAddon& c) { return c.id == id; });
    };
    if (addon_offer_ && !addon_offer_->catalog_id.empty() && !listed(addon_offer_->catalog_id)) DropAddonOffer();
    if (!catalog_fetching_.empty() && !listed(catalog_fetching_)) CancelCatalogFetch();
}

void SettingsScreen::FetchCatalogAsync(bool refresh) {
    if (!host_) return;
    catalog_pending_ = true;
    const uint64_t gen = ++catalog_generation_;
    JsonValue req = JsonValue::MakeObject();
    req.Set("type", JsonValue::MakeStr("addon_catalog"));
    req.Set("refresh", JsonValue::MakeBool(refresh));
    // A refresh downloads the list first (a child process; seconds on a slow link).
    host_->RequestAsync(std::move(req), 60000, [this, gen](std::optional<JsonValue> resp) {
        if (gen != catalog_generation_) return;
        ApplyCatalogReply(resp ? &*resp : nullptr);
        if (resp && Flag(*resp, "icons_missing")) FetchCatalogIconsAsync();
        RebuildGroupRows(current_dpi_scale_);
        if (host_) host_->RequestRepaint();
    });
}

void SettingsScreen::FetchCatalogIconsAsync() {
    if (!host_) return;
    JsonValue req = JsonValue::MakeObject();
    req.Set("type", JsonValue::MakeStr("addon_catalog"));
    req.Set("icons", JsonValue::MakeBool(true));
    // Only the pictures: this reply knows nothing of how the refresh went. Those that failed wait
    // for the next listing.
    host_->RequestAsync(std::move(req), 65000, [this, gen = catalog_generation_](std::optional<JsonValue> resp) {
        if (gen != catalog_generation_ || !resp || !Flag(*resp, "ok")) return;
        const auto* arr = resp->Find("addons");
        if (!arr || arr->type != JsonValue::Type::Array) return;
        bool any = false;
        for (const auto& o : arr->arr)
            for (CatalogAddon& c : catalog_)
                if (const std::wstring icon = Wide(o, "icon"); !icon.empty() && c.icon != icon && c.source.empty() &&
                                                               c.id == Narrow(o, "addon") && c.version == Narrow(o, "version")) {
                    c.icon = icon;
                    any = true;
                }
        if (!any) return;
        RebuildGroupRows(current_dpi_scale_);
        if (host_) host_->RequestRepaint();
    });
}

void SettingsScreen::InstallFromCatalog(const CatalogAddon& c, bool on_installed) {
    if (!host_ || !catalog_fetching_.empty() || addon_offer_busy_) return;
    DropAddonOffer();  // one card at a time
    addon_folder_error_.clear();
    catalog_refusals_.erase(c.id);
    catalog_fetching_ = c.id;
    JsonValue req = JsonValue::MakeObject();
    req.Set("type", JsonValue::MakeStr("addon_install_offer"));
    req.Set("addon", JsonValue::MakeStr(c.id));
    req.Set("version", JsonValue::MakeStr(c.version));
    if (!c.source.empty()) req.Set("source", JsonValue::MakeStr(c.source));
    // Downloading and checking the zip may take minutes. A reply after Cancel or leaving the page
    // (both bump the sequence) opens nothing, and its staged copy is dropped.
    host_->RequestAsync(std::move(req), 600000, [this, id = c.id, on_installed, seq = addon_offer_seq_](std::optional<JsonValue> resp) {
        if (seq != addon_offer_seq_) {
            if (resp && Flag(*resp, "ok") && host_) {
                JsonValue drop = JsonValue::MakeObject();
                drop.Set("type", JsonValue::MakeStr("addon_install_drop"));
                drop.Set("token", JsonValue::MakeStr(Narrow(*resp, "token")));
                host_->RequestAsync(std::move(drop), 3000, [](std::optional<JsonValue>) {});
            }
            // Whatever superseded it, its row mustn't keep spinning.
            if (catalog_fetching_ == id) {
                catalog_fetching_.clear();
                RebuildGroupRows(current_dpi_scale_);
                if (host_) host_->RequestRepaint();
            }
            return;
        }
        catalog_fetching_.clear();
        std::wstring error;
        if (!ReplyOk(resp, &error)) {
            catalog_refusals_[id] = error;  // under its row, with Try again
        } else {
            ApplyAddonOfferReply(&*resp);
            if (addon_offer_) {
                addon_offer_->catalog_id = id;
                addon_offer_->on_installed = on_installed;
            } else {  // a reply it couldn't use: say so under the row, not on the other tab
                catalog_refusals_[id] = addon_folder_error_.empty() ? Tr(L"It couldn't be installed.") : addon_folder_error_;
                addon_folder_error_.clear();
            }
        }
        RebuildGroupRows(current_dpi_scale_);
        if (host_) host_->RequestRepaint();
    });
    RebuildGroupRows(current_dpi_scale_);
    if (host_) host_->RequestRepaint();
}

void SettingsScreen::CancelCatalogFetch() {
    if (catalog_fetching_.empty()) return;
    catalog_fetching_.clear();
    ++addon_offer_seq_;  // its reply, cancelled or not, opens nothing
    OrphanLinkLookup();
    if (!host_) return;
    JsonValue req = JsonValue::MakeObject();
    req.Set("type", JsonValue::MakeStr("addon_fetch_cancel"));
    host_->RequestAsync(std::move(req), 3000, [](std::optional<JsonValue>) {});
}

namespace {

// "github.com/owner/repo" from what was pasted (scheme, "www." and a trailing path or ".git"
// dropped), or a raw list file's https address kept whole; empty when it is neither.
std::wstring NormalizeAddonLink(std::wstring s) {
    while (!s.empty() && iswspace(s.back())) s.pop_back();
    while (!s.empty() && iswspace(s.front())) s.erase(s.begin());
    std::wstring lower = s;
    for (wchar_t& ch : lower) ch = static_cast<wchar_t>(towlower(ch));
    // A list's file: raw.githubusercontent.com/owner/repo/ref/path.json (four parts at least).
    if (lower.rfind(L"https://raw.githubusercontent.com/", 0) == 0 && lower.ends_with(L".json") &&
        std::count(lower.begin() + 34, lower.end(), L'/') >= 3)
        return s;
    for (const wchar_t* p : {L"https://", L"http://"})
        if (lower.rfind(p, 0) == 0) {
            s.erase(0, wcslen(p));
            lower.erase(0, wcslen(p));
        }
    if (lower.rfind(L"www.", 0) == 0) {
        s.erase(0, 4);
        lower.erase(0, 4);
    }
    if (lower.rfind(L"github.com/", 0) != 0) return {};
    std::vector<std::wstring> parts;
    for (size_t i = 0; i <= s.size();) {
        const size_t j = (std::min)(s.find(L'/', i), s.size());
        if (j > i) parts.push_back(s.substr(i, j - i));
        i = j + 1;
    }
    if (parts.size() < 3) return {};
    // A list's file as GitHub shows it (github.com/owner/repo/blob/ref/path.json): its raw address.
    if (parts.size() >= 6 && (parts[3] == L"blob" || parts[3] == L"raw") && lower.find_first_of(L"?#") == std::wstring::npos &&
        lower.ends_with(L".json")) {
        std::wstring raw = L"https://raw.githubusercontent.com/" + parts[1] + L"/" + parts[2];
        for (size_t i = 4; i < parts.size(); ++i) raw += L"/" + parts[i];
        return raw;
    }
    std::wstring repo = parts[2].substr(0, parts[2].find_first_of(L"?#"));  // "?tab=readme", "#readme"
    if (repo.empty()) return {};
    if (repo.size() > 4 && repo.ends_with(L".git")) repo.resize(repo.size() - 4);
    return L"github.com/" + parts[1] + L"/" + repo;
}

// Dotted versions, number by number ("1.10.0" > "1.9.2"); a pre-release tag sorts before its
// release. Only to tell Installed from Update: the engine decides what may install.
int CompareVersions(const std::wstring& a, const std::wstring& b) {
    size_t i = 0, j = 0;
    while (i < a.size() || j < b.size()) {
        // Digits, then anything up to the next '.' or '-' is skipped ("1.0.0+build", "1.0a"), so
        // every pass moves on whatever the catalog sends.
        auto part = [](const std::wstring& v, size_t& k) {
            unsigned long long n = 0;
            while (k < v.size() && iswdigit(v[k])) n = (std::min)(n * 10 + (v[k++] - L'0'), 1ull << 40);
            while (k < v.size() && v[k] != L'.' && v[k] != L'-') ++k;
            if (k < v.size() && v[k] == L'.') ++k;
            return n;
        };
        if (i < a.size() && a[i] == L'-') return j < b.size() && b[j] == L'-' ? 0 : -1;
        if (j < b.size() && b[j] == L'-') return 1;
        const auto x = part(a, i), y = part(b, j);
        if (x != y) return x < y ? -1 : 1;
    }
    return 0;
}

bool Contains(const std::wstring& text, const std::wstring& lower_query) {
    std::wstring t = text;
    for (wchar_t& ch : t) ch = static_cast<wchar_t>(towlower(ch));
    return t.find(lower_query) != std::wstring::npos;
}

}  // namespace

OmbraRowText AddonsNeedOmbra(const std::vector<AddonView>& addons, const UpdateView& update, int64_t now_unix) {
    // `latest`: a newer version needs it. A too_new one needs it to run, whatever waits behind that.
    struct Need { const AddonView* a; bool latest; };
    std::vector<Need> all, covered;
    const bool offered = HomeUpdateOffer(update) != UpdateOffer::None;
    const std::wstring latest = ombra::WideFromUtf8(update.latest);
    for (const AddonView& a : addons) {
        if (a.dev || !a.newer.empty() || (a.blocked.empty() && a.state != "too_new")) continue;
        const Need need{&a, a.state != "too_new"};
        all.push_back(need);
        if (offered && !a.needs_ombra.empty() && CompareVersions(latest, a.needs_ombra) >= 0) covered.push_back(need);
    }
    OmbraRowText out;
    if (all.empty()) return out;

    const auto pick = [](const std::vector<Need>& needs, std::wstring for_latest, std::wstring to_run, std::wstring both) {
        const auto latest_of = static_cast<size_t>(std::count_if(needs.begin(), needs.end(), [](const Need& n) { return n.latest; }));
        return latest_of == needs.size() ? for_latest : latest_of == 0 ? to_run : both;
    };
    if (!covered.empty()) {
        const std::wstring n = std::to_wstring(covered.size());
        const std::wstring& name = covered[0].a->name;
        out.title = covered.size() == 1
                        ? pick(covered, ombra::TrF(L"Update " OMBRA_PRODUCT_NAME " to get the latest version of {0}", {name}),
                               ombra::TrF(L"Update " OMBRA_PRODUCT_NAME " to use {0}", {name}), {})
                        : pick(covered, ombra::TrF(L"Update " OMBRA_PRODUCT_NAME " to get the latest version of {0} add-ons", {n}),
                               ombra::TrF(L"Update " OMBRA_PRODUCT_NAME " to use {0} add-ons", {n}),
                               ombra::TrF(L"Update " OMBRA_PRODUCT_NAME " to use or update {0} add-ons", {n}));
        out.help = HomeUpdateOffer(update) == UpdateOffer::Install
                       ? ombra::TrF(L"" OMBRA_PRODUCT_NAME " {0} is ready to install.", {latest})
                       : ombra::TrF(L"" OMBRA_PRODUCT_NAME " {0} is out.", {latest});
        out.button = OmbraRowText::Button::Update;
        return out;
    }

    bool unsaid = false;
    for (const Need& n : all) unsaid = unsaid || n.a->needs_ombra.empty();
    if (all.size() == 1) {
        const std::wstring &name = all[0].a->name, &version = all[0].a->needs_ombra;
        out.title = version.empty()
                        ? pick(all, ombra::TrF(L"The latest version of {0} needs a newer " OMBRA_PRODUCT_NAME, {name}),
                               ombra::TrF(L"{0} needs a newer " OMBRA_PRODUCT_NAME, {name}), {})
                        : pick(all, ombra::TrF(L"The latest version of {0} needs " OMBRA_PRODUCT_NAME " {1}", {name, version}),
                               ombra::TrF(L"{0} needs " OMBRA_PRODUCT_NAME " {1}", {name, version}), {});
    } else {
        const std::wstring n = std::to_wstring(all.size());
        out.title = pick(all, ombra::TrF(L"The latest versions of {0} add-ons need a newer " OMBRA_PRODUCT_NAME, {n}),
                         ombra::TrF(L"{0} add-ons need a newer " OMBRA_PRODUCT_NAME, {n}),
                         ombra::TrF(L"{0} add-ons need a newer " OMBRA_PRODUCT_NAME " to run or update", {n}));
    }
    const std::string& s = update.state;
    if (offered && unsaid) {  // may be enough: the add-on doesn't say which it needs
        out.help = ombra::TrF(L"" OMBRA_PRODUCT_NAME " {0} is out and may be enough.", {latest});
        out.button = OmbraRowText::Button::Update;
    } else if (s == "up_to_date" || s == "ready" || s == "available") {
        // Only a look from the last hour can say what isn't out.
        const bool fresh = update.last_check_unix > 0 && now_unix - update.last_check_unix < 3600;
        out.help = fresh ? Tr(L"It isn't out yet.") : Tr(L"It wasn't out when " OMBRA_PRODUCT_NAME " last looked.");
        if (!fresh) out.button = OmbraRowText::Button::Look;
    } else {
        bool is_error = false;
        out.help = UpdateStatusLine(update, false, now_unix, &is_error);
        if (s == "idle" || s == "failed") out.button = OmbraRowText::Button::Look;
    }
    return out;
}

void SettingsScreen::AddFromLink() {
    if (!host_ || link_busy_) return;
    const std::wstring link = NormalizeAddonLink(link_text_);
    if (link.empty()) {
        link_error_ = Tr(L"That isn't a GitHub link. Paste the address of an add-on's GitHub page, or of a list's .json file.");
    } else {
        link_text_ = link;
        link_error_.clear();
        RequestLinkOffer(link, {});
    }
    RebuildGroupRows(current_dpi_scale_);
    host_->RequestRepaint();
}

void SettingsScreen::RequestLinkOffer(const std::wstring& link, const std::string& update_id) {
    if (!host_) return;
    CancelCatalogFetch();  // one install at a time
    DropAddonOffer();
    (update_id.empty() ? link_busy_ : link_update_busy_) = true;
    link_update_ = update_id;
    link_update_error_.clear();
    link_update_failed_on_.reset();
    {
        JsonValue req = JsonValue::MakeObject();
        req.Set("type", JsonValue::MakeStr("addon_link"));
        req.Set("link", JsonValue::MakeStr(ombra::NarrowUtf8(link)));
        if (!update_id.empty()) req.Set("addon", JsonValue::MakeStr(update_id));  // must be this add-on
        host_->RequestAsync(std::move(req), 600000, [this, link, update_id, seq = addon_offer_seq_](std::optional<JsonValue> resp) {
            const bool offer = resp && Flag(*resp, "ok") && !Narrow(*resp, "token").empty();
            if (seq != addon_offer_seq_) {  // cancelled meanwhile: the engine still holds what it fetched
                if (offer && host_) {
                    JsonValue drop = JsonValue::MakeObject();
                    drop.Set("type", JsonValue::MakeStr("addon_install_drop"));
                    drop.Set("token", JsonValue::MakeStr(Narrow(*resp, "token")));
                    host_->RequestAsync(std::move(drop), 3000, [](std::optional<JsonValue>) {});
                }
                return;
            }
            link_busy_ = link_update_busy_ = false;
            std::wstring error;
            if (!ReplyOk(resp, &error)) {
                (update_id.empty() ? link_error_ : link_update_error_) = error;
                // Back to the field, disabled meanwhile, to correct it, unless the user is elsewhere.
                if (update_id.empty() && link_open_ && !PlaceOfFocus() && !(key_place_ && key_place_->ring) &&
                    !rail_.focused && !tabs_.focused)
                    addon_text_edit_ = AddonTextEdit{"addon-link", link_text_.size(), true};
                FetchAddonsAsync();  // the download may have shown an installed one has no update
            } else if (!update_id.empty()) {
                if (offer) {
                    ApplyAddonOfferReply(&*resp);
                    if (addon_offer_) {
                        addon_offer_->link = link;
                        addon_offer_->release = Wide(*resp, "release");
                    }
                }
                link_update_.clear();
            } else {
                // An add-on: its access card opens here. A list (no token): the engine keeps it,
                // and the catalog's next reply carries its run.
                if (offer) {
                    ApplyAddonOfferReply(&*resp);
                    if (addon_offer_) {
                        addon_offer_->link = link;
                        addon_offer_->release = Wide(*resp, "release");
                    }
                } else {
                    FetchCatalogAsync(false);
                }
                link_open_ = false;
                link_text_.clear();
            }
            RebuildGroupRows(current_dpi_scale_);
            if (host_) host_->RequestRepaint();
        });
    }
    RebuildGroupRows(current_dpi_scale_);
    host_->RequestRepaint();
}

void SettingsScreen::BuildAddonsBrowsePage() {
    if (!catalog_fetched_ && !catalog_pending_) FetchCatalogAsync(true);
    if (!addons_fetched_ && !addons_pending_) FetchAddonsAsync();  // what is installed already
    auto refresh = [this] {
        RebuildGroupRows(current_dpi_scale_);
        if (host_) host_->RequestRepaint();
    };
    GroupSection sec;
    sec.name = L"Browse";

    // The bar: search across every run, then Add from a link. The link works without the catalog.
    {
        auto bar = FlexWidget::MakeRow(8.0f);
        bar->align = FlexAlign::Center;
        if (!catalog_.empty()) {
            auto search = std::make_shared<TextFieldControl>();
            search->id = "addon-search";
            search->placeholder = Tr(L"Search add-ons");
            search->text = catalog_query_;
            search->width_dip = 360.0f;
            search->max_length = 64;
            search->accept_char = [](wchar_t c) { return c >= 0x20 && c != 0x7f; };
            if (addon_text_edit_ && addon_text_edit_->field_id == search->id) {
                search->focused = true;
                search->SetCaret(addon_text_edit_->caret);
            }
            addon_text_fields_.push_back(search);
            search->on_edit = [this, refresh](const std::wstring& q) {
                catalog_query_ = q;
                refresh();
            };
            bar->Add(search).grow = 1.0f;
        } else {
            bar->justify = FlexJustify::End;
        }
        auto link = std::make_shared<ButtonControl>();
        link->id = "addon-link-open";
        link->label = Tr(L"Add from a link");
        link->icon = IconType::Plus;
        link->in_row = true;  // the search field's height
        link->enabled = !link_open_;
        link->on_click = [this, refresh] {
            link_open_ = true;
            link_error_.clear();
            addon_text_edit_ = AddonTextEdit{"addon-link", link_text_.size(), true};  // ready to paste
            refresh();
        };
        bar->Add(link);
        sec.items.push_back({bar, 12.0f});
    }
    if (link_open_) {
        auto panel = std::make_shared<LinkPanel>();
        panel->title = Tr(L"Add from a link");
        panel->help = Tr(L"An add-on's GitHub page, or a list of add-ons that someone shares.");
        panel->note = Tr(L"Not checked by " OMBRA_PRODUCT_NAME ". Before anything installs, you see what it can reach.");
        panel->error = link_error_;
        if (link_busy_) panel->busy = ombra::TrF(L"Looking at {0}…", {link_text_});
        auto field = std::make_shared<TextFieldControl>();
        field->id = "addon-link";
        field->placeholder = L"https://github.com/…";
        field->text = link_text_;
        field->max_length = 300;
        field->enabled = !link_busy_;
        field->accept_char = [](wchar_t c) { return c > 0x20 && c != 0x7f; };
        if (addon_text_edit_ && addon_text_edit_->field_id == field->id && !link_busy_) {
            field->focused = true;
            field->SetCaret(addon_text_edit_->caret);
        }
        addon_text_fields_.push_back(field);
        field->on_edit = [this, refresh](const std::wstring& t) {
            link_text_ = t;
            link_error_.clear();
            refresh();
        };
        field->on_commit = [this](const std::wstring&) { AddFromLink(); };
        panel->field = field;
        panel->cancel = std::make_shared<ButtonControl>();
        panel->cancel->id = "addon-link-cancel";
        panel->cancel->label = Tr(L"Cancel");
        panel->cancel->in_row = true;
        panel->cancel->on_click = [this, refresh] {
            if (link_busy_) ++addon_offer_seq_;  // its reply opens nothing, and its offer is dropped
            link_open_ = link_busy_ = false;
            link_text_.clear();
            link_error_.clear();
            refresh();
        };
        panel->add = std::make_shared<ButtonControl>();
        panel->add->id = "addon-link-add";
        panel->add->kind = ButtonControl::Kind::Primary;
        panel->add->in_row = true;
        panel->add->label = Tr(L"Add");  // the busy line says it's checking; the field keeps its width
        panel->add->enabled = !link_busy_ && !link_text_.empty();
        panel->add->on_click = [this] { AddFromLink(); };
        sec.items.push_back({panel, 12.0f});
    }
    // A single add-on's link has no row to open under: its card opens where the link was typed.
    // (An installed one's update opens under its row on the Add-ons tab instead.)
    if (addon_offer_ && !addon_offer_->link.empty() &&
        std::none_of(addons_.begin(), addons_.end(), [&](const AddonView& a) { return !a.dev && a.id == addon_offer_->id; }))
        sec.items.push_back({MakeAddonAccessCard(), 12.0f});

    // Nothing to list: say why, in a card of its own.
    if (catalog_.empty()) {
        auto card = std::make_shared<CardContainer>();
        auto row = std::make_shared<SettingRow>();
        if (catalog_pending_ || !catalog_fetched_) {
            auto info = std::make_shared<InfoLine>();
            info->text = Tr(L"Looking for add-ons…");
            card->rows.push_back(info);
        } else if (catalog_missing_) {
            row->title = Tr(L"No add-ons yet");
            row->help = Tr(L"Official add-ons will show here once they're published.");
            card->rows.push_back(row);
        } else {
            row->title = Tr(L"Couldn't get the list of add-ons");
            row->note = catalog_error_;
            row->note_tone = SettingRow::Tone::Error;
            auto again = std::make_shared<ButtonControl>();
            again->id = "catalog-retry";
            again->label = Tr(L"Try again");
            again->in_row = true;
            again->on_click = [this] { FetchCatalogAsync(true); RebuildGroupRows(current_dpi_scale_); if (host_) host_->RequestRepaint(); };
            row->controls.push_back(again);
            card->rows.push_back(row);
        }
        sec.AddRow(card);
        groups_.push_back(std::move(sec));
        return;
    }

    if (!catalog_error_.empty()) {
        // An older copy lists; say the refresh failed, quietly.
        auto info = std::make_shared<InfoLine>();
        info->text = ombra::TrF(L"Couldn't check for newer add-ons: {0}", {catalog_error_});
        sec.items.push_back({info, 8.0f});
    }

    std::wstring q = catalog_query_;
    for (wchar_t& ch : q) ch = static_cast<wchar_t>(towlower(ch));
    struct Run { const char* group; std::wstring title, note; };
    const Run runs[] = {
        {"games", Tr(L"Games"), Tr(L"Clips the moments a game reports")},
        {"clips", Tr(L"Clips"), Tr(L"Work on what you saved")},
        {"playing", Tr(L"While you play"), Tr(L"Runs beside the game")},
        {"", Tr(L"More"), {}},
    };
    auto known = [&](const std::string& g) {
        return std::any_of(std::begin(runs), std::end(runs) - 1, [&](const Run& r) { return g == r.group; });
    };
    bool any = false;
    auto matches = [&](const CatalogAddon& c) {
        return q.empty() || Contains(c.name, q) || Contains(c.description, q) || Contains(c.author, q);
    };
    auto add_row = [&](CardContainer& card, const CatalogAddon& c) {
            auto row = std::make_shared<AddonRow>();
            row->name = c.name;
            row->icon.tint = AddonTint(c.id);
            row->icon.picture = AddonPicture(c.icon);
            row->official = c.source.empty();
            if (!row->official && !c.author.empty()) row->by = ombra::TrF(L"by {0}", {c.author});
            if (c.full_access) row->tag = Tr(L"Full access");
            row->description = c.description;
            using Tone = AddonRow::Tone;
            const std::wstring version = ombra::WideFromUtf8(c.version);
            // One too new for this Ombra gives way to any that runs, as if it weren't installed.
            const auto installed = std::find_if(addons_.begin(), addons_.end(), [&](const AddonView& a) {
                return a.id == c.id && !a.dev && (a.state != "too_new" || CompareVersions(version, a.version) > 0);
            });
            // One that comes with Ombra updates with it.
            const bool newer = installed != addons_.end() && !installed->bundled && CompareVersions(version, installed->version) > 0;
            auto button = std::make_shared<ButtonControl>();
            button->id = "catalog:" + (c.source.empty() ? c.id : c.source + "/" + c.id);  // two lists can have the same one
            button->in_row = true;
            if (catalog_fetching_ == c.id) {
                row->status = Tr(L"Downloading and checking it…");
                button->label = Tr(L"Cancel");
                button->on_click = [this, refresh] { CancelCatalogFetch(); refresh(); };
            } else if (c.needs_ombra && (installed == addons_.end() || newer)) {
                if (installed != addons_.end() && installed->FitsOmbra() && installed->state != "broken") {
                    row->status = NextNeedsOmbraText(installed->version, version, *c.needs_ombra);
                } else {
                    row->status = NeedsOmbraText(*c.needs_ombra);
                    row->tone = Tone::Warning;
                }
                button = nullptr;
            } else if (c.outdated && (installed == addons_.end() || newer || installed->state == "outdated")) {
                row->status = Tr(L"Needs an update from its author");
                row->tone = Tone::Warning;
                button = nullptr;
            } else if (const auto why = catalog_refusals_.find(c.id); why != catalog_refusals_.end()) {
                row->status = why->second;
                row->tone = Tone::Danger;
                button->label = Tr(L"Try again");
                button->enabled = catalog_fetching_.empty() && !addon_offer_busy_;
                button->on_click = [this, c] { InstallFromCatalog(c); };
            } else if (installed != addons_.end() && !newer) {
                row->status = Tr(L"Installed");
                row->tone = Tone::Good;
                button = nullptr;
            } else {
                if (newer) row->status = ombra::TrF(L"{0} installed  ·  {1} is out", {installed->version, version});
                button->label = newer ? Tr(L"Update") : Tr(L"Install");
                button->kind = ButtonControl::Kind::Secondary;
                button->enabled = catalog_fetching_.empty() && !addon_offer_busy_;
                button->on_click = [this, c] { InstallFromCatalog(c); };
            }
            // Its card answers instead (under its row on Installed when its Update was pressed there).
            const bool offered = addon_offer_ && addon_offer_->catalog_id == c.id && !addon_offer_->on_installed;
            if (button && !offered) row->controls.push_back(button);
            card.rows.push_back(row);
            // The access card opens under the add-on it is for.
            if (offered) card.rows.push_back(MakeAddonAccessCard());
    };
    // The official catalog, by purpose.
    for (const Run& run : runs) {
        auto card = std::make_shared<CardContainer>();
        card->title = run.title;
        card->help = run.note;
        for (const CatalogAddon& c : catalog_) {
            if (!c.source.empty() || (run.group[0] ? c.group != run.group : known(c.group)) || !matches(c)) continue;
            add_row(*card, c);
        }
        if (card->rows.empty()) continue;
        any = true;
        sec.AddRow(card);
    }
    // Each list the user added, after them, as a run of its own: who shares it, not checked, and ⋯
    // to remove it. Its add-ons install one by one, each from its own repo.
    for (const CatalogSource& src : catalog_sources_) {
        auto card = std::make_shared<CardContainer>();
        card->title = src.name;
        card->help = src.author.empty() ? Tr(L"Not checked by " OMBRA_PRODUCT_NAME)
                                        : ombra::TrF(L"A list shared by {0}  ·  not checked by " OMBRA_PRODUCT_NAME, {src.author});
        auto more = std::make_shared<IconButtonControl>();
        more->glyph = IconButtonControl::Glyph::More;
        more->id = "catalog-source:" + src.id;
        more->tooltip = Tr(L"More");
        IconButtonControl* raw = more.get();
        more->on_click = [this, raw, id = src.id] {
            if (!host_) return;
            Rect at = raw->bounds;
            at.top -= scroll_area_.scroll_y;
            at.bottom -= scroll_area_.scroll_y;
            MenuItem remove;
            remove.label = Tr(L"Remove this list");
            remove.icon = IconType::Trash;
            remove.danger = true;
            host_->ShowMenu(
                at, {remove},
                [this, id](int row, int) {
                    if (row != 0 || !host_) return;
                    JsonValue req = JsonValue::MakeObject();
                    req.Set("type", JsonValue::MakeStr("addon_list_remove"));
                    req.Set("list", JsonValue::MakeStr(id));
                    host_->RequestAsync(std::move(req), 5000, [this](std::optional<JsonValue> resp) {
                        std::wstring error;
                        if (!ReplyOk(resp, &error)) {
                            catalog_error_ = error;
                            RebuildGroupRows(current_dpi_scale_);
                            if (host_) host_->RequestRepaint();
                            return;
                        }
                        FetchCatalogAsync(false);  // the engine's list, without it
                    });
                },
                nullptr, true);
        };
        card->actions = {more};
        for (const CatalogAddon& c : catalog_)
            if (c.source == src.id && matches(c)) add_row(*card, c);
        if (card->rows.empty() && !q.empty()) continue;
        any = true;
        sec.AddRow(card);
    }
    if (!any) {
        auto info = std::make_shared<InfoLine>();
        info->text = ombra::TrF(L"No add-ons match “{0}”.", {catalog_query_});
        sec.AddRow(info);
    }
    groups_.push_back(std::move(sec));
}

// --- Fixtures -----------------------------------------------------------------------------------

bool SettingsScreen::SeedAddonOfferForSnapshot(const std::string& kind) {
    if (kind == "blocked") {  // the updates that waited turned out to need a newer Ombra
        for (AddonView& a : addons_) {
            if (a.newer.empty()) continue;
            a.blocked = std::move(a.newer);
            a.newer.clear();
            if (!a.catalog) a.needs_ombra = L"0.6.0";  // the catalog's says only its API
        }
        RebuildGroupRows(current_dpi_scale_);
        return true;
    }
    // Check now has answered: what is left needs a newer Ombra to run (checkedrun), for its latest
    // version (checkedlatest) or both (checkedboth), or needs its author (checkedauthor).
    if (kind.rfind("checked", 0) == 0) {
        const std::string left = kind.substr(7);
        if (left != "run" && left != "latest" && left != "both" && left != "author") return false;
        for (AddonView& a : addons_) {
            if (a.link == L"github.com/kairo-dev/ombra-valorant" && (left == "latest" || left == "both")) {
                a.blocked = a.newer;
                a.needs_ombra = L"0.6.0";
            }
            a.newer.clear();
        }
        std::erase_if(addons_, [&](const AddonView& a) {
            return !a.dev && ((a.state == "too_new" && left != "run" && left != "both") || (a.state == "outdated" && left != "author"));
        });
        addon_check_done_ = true;
        RebuildGroupRows(current_dpi_scale_);
        return true;
    }
    if (kind == "cs2restart") {  // switched on while Counter-Strike 2 runs
        for (AddonView& a : addons_) a.cs2_restart = a.id == "game-events";
        RebuildGroupRows(current_dpi_scale_);
        return true;
    }
    if (kind == "linkbehind") {  // Update pressed: the release holds no newer version, so none is offered
        for (AddonView& a : addons_) {
            if (a.link.empty()) continue;
            a.newer.clear();
            link_update_ = a.id;
            link_update_error_ = L"Can't update: the latest release contains version " + a.version + L", and you already have " + a.version + L".";
        }
        RebuildGroupRows(current_dpi_scale_);
        return true;
    }
    auto strs = [](std::initializer_list<const char*> items) {
        JsonValue arr = JsonValue::MakeArray();
        for (const char* s : items) arr.arr.push_back(JsonValue::MakeStr(s));
        return arr;
    };
    JsonValue r = JsonValue::MakeObject();
    r.Set("ok", JsonValue::MakeBool(true));
    r.Set("token", JsonValue::MakeStr("sample"));
    r.Set("scopes", JsonValue::MakeArray());
    r.Set("clip_actions", JsonValue::MakeArray());
    r.Set("games", JsonValue::MakeArray());
    r.Set("access", JsonValue::MakeStr("confined"));
    std::wstring folder = L"C:\\Users\\you\\Downloads\\callout-captions";
    if (kind == "confined") {
        r.Set("addon", JsonValue::MakeStr("callout-captions"));
        r.Set("name", JsonValue::MakeStr("Callout captions"));
        r.Set("icon", JsonValue::MakeStr("sample:dark"));
        r.Set("author", JsonValue::MakeStr("mira"));
        r.Set("version", JsonValue::MakeStr("0.3.1"));
        r.Set("scopes", strs({"clip_read", "clip_write", "progress"}));
        r.Set("clip_actions", strs({"Make captions"}));
    } else if (kind == "internet") {
        r.Set("addon", JsonValue::MakeStr("clip-uploader"));
        r.Set("name", JsonValue::MakeStr("Clip uploader"));
        r.Set("author", JsonValue::MakeStr("tidyfox"));
        r.Set("version", JsonValue::MakeStr("1.0.0"));
        r.Set("scopes", strs({"clip_read", "progress", "internet", "window"}));
        r.Set("clip_actions", strs({"Upload"}));
        folder = L"C:\\Users\\you\\Downloads\\clip-uploader";
    } else if (kind == "onsave" || kind == "onsaveupdate") {
        r.Set("addon", JsonValue::MakeStr("watermark"));
        r.Set("name", JsonValue::MakeStr("Watermark"));
        r.Set("author", JsonValue::MakeStr("mira"));
        r.Set("version", JsonValue::MakeStr("1.2.0"));
        r.Set("scopes", strs({"clip_read", "clip_write", "progress"}));
        r.Set("on_save", JsonValue::MakeBool(true));
        if (kind == "onsaveupdate") {  // the version before only had its clip menu item
            r.Set("replaces", JsonValue::MakeStr("1.1.0"));
            r.Set("new_scopes", JsonValue::MakeArray());
            r.Set("new_on_save", JsonValue::MakeBool(true));
            r.Set("clip_actions", strs({"Add watermark"}));
        }
        folder = L"C:\\Users\\you\\Downloads\\watermark";
    } else if (kind == "full" || kind == "fullanon") {
        r.Set("addon", JsonValue::MakeStr("frame-stats"));
        r.Set("name", JsonValue::MakeStr("Frame-time stats"));
        if (kind == "full") r.Set("author", JsonValue::MakeStr("nightowl"));
        r.Set("version", JsonValue::MakeStr("0.9.4"));
        r.Set("access", JsonValue::MakeStr("full"));
        r.Set("scopes", strs({"observe", "clips"}));
        r.Set("games", strs({"Counter-Strike 2", "Valorant"}));
        folder = L"D:\\addons\\frame-stats";
    } else if (kind == "cs2") {
        r.Set("addon", JsonValue::MakeStr("game-events"));
        r.Set("name", JsonValue::MakeStr("Game events"));
        r.Set("author", JsonValue::MakeStr("Ombra"));
        r.Set("version", JsonValue::MakeStr("0.1.0"));
        r.Set("scopes", strs({"clips", "cs2_data"}));
        r.Set("games", strs({"Counter-Strike 2"}));
        folder = L"D:\\addons\\game-events";
    } else if (kind == "update" || kind == "updaterunning") {
        r.Set("addon", JsonValue::MakeStr("clip-uploader"));
        r.Set("name", JsonValue::MakeStr("Clip uploader"));
        r.Set("author", JsonValue::MakeStr("tidyfox"));
        r.Set("version", JsonValue::MakeStr("1.1.0"));
        r.Set("replaces", JsonValue::MakeStr("1.0.0"));
        r.Set("scopes", strs({"clip_read", "progress", "clips"}));
        r.Set("new_scopes", strs({"clips"}));
        r.Set("clip_actions", strs({"Upload"}));
        folder = L"C:\\Users\\you\\Downloads\\clip-uploader-1.1.0";
    } else if (kind == "catalogupdate") {  // Update pressed on Installed: Motion blur from the catalog
        r.Set("addon", JsonValue::MakeStr("motion-blur"));
        r.Set("name", JsonValue::MakeStr("Motion blur"));
        r.Set("author", JsonValue::MakeStr("Ombra"));
        r.Set("version", JsonValue::MakeStr("1.1.0"));
        r.Set("replaces", JsonValue::MakeStr("1.0.0"));
        r.Set("scopes", strs({"clip_read", "clip_write", "progress", "control"}));
        r.Set("new_scopes", strs({"control"}));
        r.Set("clip_actions", strs({"Add motion blur"}));
    } else if (kind == "refused") {
        r = JsonValue::MakeObject();
        r.Set("ok", JsonValue::MakeBool(false));
        r.Set("error", JsonValue::MakeStr("my-trimmer is linked from a folder: unlink it before installing it."));
    } else {
        return false;
    }
    ApplyAddonOfferReply(&r);
    if (addon_offer_) addon_offer_->folder = folder;
    if (addon_offer_ && kind == "catalogupdate") {
        addon_offer_->catalog_id = "motion-blur";
        addon_offer_->on_installed = true;
    }
    if (kind == "updaterunning") addon_offer_error_ = L"Clip uploader is running: try again once it finishes.";
    RebuildGroupRows(current_dpi_scale_);
    return true;
}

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

    JsonValue events = addon("game-events", "ready", "Game events", "Ombra",
                             "Marks your kills, deaths and wins in what you record, and can save a clip of the big ones. "
                             "Counter-Strike 2 for now.");
    events.Set("icon", JsonValue::MakeStr("sample:full"));
    events.Set("bundled", JsonValue::MakeBool(true));
    events.Set("scopes", strs({"clips", "cs2_data"}));
    events.Set("games", strs({"Counter-Strike 2"}));
    {
        JsonValue sets = JsonValue::MakeArray(), ids = JsonValue::MakeArray();
        JsonValue on = setting("cs2", "checkbox", "Counter-Strike 2", nullptr);
        on.Set("default", JsonValue::MakeBool(true));
        sets.arr.push_back(on);
        struct Event { const char *id, *title, *kind; bool important; };
        for (const auto& [id, title, kind, important] : std::initializer_list<Event>{
                 {"cs2_kill", "Kill", "kill", false}, {"cs2_3k", "3K", "kill", true}, {"cs2_4k", "4K", "kill", true},
                 {"cs2_ace", "Ace (5K)", "kill", true}, {"cs2_death", "Death", "death", false},
                 {"cs2_assist", "Assist", "assist", false}, {"cs2_match", "Match won or lost", "win", false}}) {
            JsonValue s = setting(id, "event", title, nullptr);
            s.Set("default", JsonValue::MakeStr(std::string(id) == "cs2_assist" ? "off" : "marker"));
            s.Set("kind", JsonValue::MakeStr(kind));
            s.Set("important", JsonValue::MakeBool(important));
            sets.arr.push_back(s);
            ids.arr.push_back(JsonValue::MakeStr(id));
        }
        events.Set("settings", sets);
        JsonValue cs2 = JsonValue::MakeObject();
        cs2.Set("game", JsonValue::MakeStr("cs2.exe"));
        cs2.Set("title", JsonValue::MakeStr("Counter-Strike 2"));
        cs2.Set("description", JsonValue::MakeStr("Marker marks the moment in what you record. Clip also saves it as a clip, from 10 s "
                                                  "before (for kills, before the round's first kill) to 10 s after."));
        cs2.Set("switch", JsonValue::MakeStr("cs2"));
        cs2.Set("settings", ids);
        // A file every Windows install has: a snapshot never pumps the async load, so it is loaded here.
        cs2.Set("icon", JsonValue::MakeStr("C:\\Windows\\explorer.exe"));
        const uint32_t px = IconPixels(Sizes{}.control_lg());
        game_icons_[{L"C:\\Windows\\explorer.exe", px}] =
            std::make_shared<const FileIcon>(LoadFileIcon(L"C:\\Windows\\explorer.exe", px));
        for (const wchar_t* sample : {L"sample:full", L"sample:dark", L"sample:white"})
            game_icons_[{sample, px}] = std::make_shared<const FileIcon>(SampleAddonPicture(sample, px));
        JsonValue games = JsonValue::MakeArray();
        games.arr.push_back(cs2);
        events.Set("game_settings", games);
    }
    list.arr.push_back(events);

    JsonValue blur = addon("motion-blur", "ready", "Motion blur", "Ombra",
                           "Blends each frame with the frames around it, like a camera's shutter, and saves the clip at 60 fps.");
    blur.Set("clip_actions", strs({"Add motion blur"}));
    blur.Set("catalog", JsonValue::MakeBool(true));
    blur.Set("updates", JsonValue::MakeBool(false));  // so 1.1.0 waits for Update
    blur.Set("newer", JsonValue::MakeStr("1.1.0"));  // as Browse lists it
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
    lol.Set("catalog", JsonValue::MakeBool(true));
    lol.Set("games", strs({"League of Legends"}));
    list.arr.push_back(lol);

    JsonValue val = addon("valorant-highlights", "ready", "VALORANT highlights", "kairo-dev",
                          "Clips aces, clutches and round wins from the game's events.");
    val.Set("icon", JsonValue::MakeStr("sample:white"));
    val.Set("version", JsonValue::MakeStr("0.4.0"));
    val.Set("games", strs({"VALORANT"}));
    val.Set("link", JsonValue::MakeStr("github.com/kairo-dev/ombra-valorant"));
    val.Set("newer", JsonValue::MakeStr("0.5.0"));
    list.arr.push_back(val);

    JsonValue up = addon("clip-uploader", "needs_setting", "Clip uploader", "tidyfox",
                         "Sends each clip you mark to your channel as a draft.");
    up.Set("icon", JsonValue::MakeStr("sample:dark"));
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
    feed.Set("icon", JsonValue::MakeStr("sample:full"));
    feed.Set("access", JsonValue::MakeStr("full"));
    list.arr.push_back(feed);

    JsonValue mark = addon("watermark", "ready", "Watermark", "mira", "Saves a copy of each clip with your name in a corner.");
    mark.Set("scopes", strs({"clip_read", "clip_write", "progress"}));
    mark.Set("on_save", JsonValue::MakeBool(true));
    {
        JsonValue sets = JsonValue::MakeArray();
        JsonValue text = setting("text", "text", "Text", "Drawn in the clip's bottom right corner.");
        text.Set("default", JsonValue::MakeStr("mira"));
        text.Set("max_length", JsonValue::MakeNum(40));
        sets.arr.push_back(text);
        mark.Set("settings", sets);
    }
    list.arr.push_back(mark);

    list.arr.push_back(addon("clip-sorter", "not_allowed","Clip sorter", "tidyfox",
                             "Files each saved clip into a folder per game and day."));

    list.arr.push_back(addon("round-timer", "outdated", "Round timer", "mirelle",
                             "Marks where each round starts and ends in a recording."));
    JsonValue old = addon("map-namer", "outdated", "Map namer", "tidyfox", "Puts the map's name in each clip's title.");
    old.Set("link", JsonValue::MakeStr("github.com/tidyfox/map-namer"));
    old.Set("newer", JsonValue::MakeStr("2.0.0"));
    list.arr.push_back(old);

    JsonValue ahead = addon("scene-tagger", "too_new", "Scene tagger", "mirelle", "Tags each clip with the map it was played on.");
    ahead.Set("needs_ombra", JsonValue::MakeStr("0.6.0"));
    list.arr.push_back(ahead);

    JsonValue dev = addon("my-trimmer", "off", "My trimmer", "", "Cuts the quiet start off a clip.");
    dev.Set("dev", JsonValue::MakeBool(true));
    dev.Set("folder", JsonValue::MakeStr("E:\\Projects\\ombra-addons\\build\\Release\\addons\\my-trimmer"));
    dev.Set("icon", JsonValue::MakeStr("sample:dark"));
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
    ShowMissingSetting();
}

bool SettingsScreen::SeedAddonsReplyForSnapshot(const JsonValue& reply) {
    const JsonValue* list = reply.Find("addons");
    if (!Flag(reply, "ok") || !list || list->type != JsonValue::Type::Array) return false;
    ++addons_generation_;
    ApplyAddonsReply(&reply);
    const uint32_t px = IconPixels(Sizes{}.control_lg());
    const auto load = [&](const std::wstring& icon) {
        if (!icon.empty()) game_icons_[{icon, px}] = std::make_shared<const FileIcon>(LoadFileIcon(icon, px));
    };
    for (const AddonView& a : addons_) {
        load(a.icon);
        for (const AddonView::Game& g : a.game_settings) load(g.icon);
    }
    RebuildGroupRows(current_dpi_scale_);
    return true;
}

bool SettingsScreen::SeedCatalogForSnapshot(const std::string& state) {
    static const char* const kStates[] = {"list",    "loading",   "missing",   "offline",   "stale",      "downloading",
                                          "refused", "offer",     "link",      "linkchecking", "linkbad", "linknone",
                                          "linkoffer", "listed",  "listedoffer"};
    if (std::find_if(std::begin(kStates), std::end(kStates), [&](const char* k) { return state == k; }) == std::end(kStates)) return false;
    ShowPage(kRailAddons, 1);  // first: changing tabs drops a folder offer
    DropAddonOffer();          // and one an earlier fixture left on this tab
    ++catalog_generation_;  // a fetch the page started has no say
    catalog_pending_ = false;
    catalog_fetched_ = true;
    catalog_.clear();
    catalog_missing_ = false;
    catalog_error_.clear();
    catalog_fetching_.clear();
    catalog_refusals_.clear();
    catalog_sources_.clear();
    link_open_ = link_busy_ = false;
    link_text_.clear();
    link_error_.clear();
    if (state.rfind("link", 0) == 0 && state != "linkoffer") {
        link_open_ = true;
        if (state == "linkchecking") {
            link_text_ = L"github.com/kairo-dev/ombra-valorant";
            link_busy_ = true;
        } else if (state == "linkbad") {
            link_text_ = L"https://gitlab.com/kairo/valorant-clips";
            link_error_ = L"That isn't a GitHub link. Paste the address of an add-on's GitHub page, or of a list's .json file.";
        } else if (state == "linknone") {
            link_text_ = L"github.com/kairo-dev/ombra-valorant";
            link_error_ = L"github.com/kairo-dev/ombra-valorant has no add-on in its latest release (v0.4.0): it needs a .zip with an addon.json inside.";
        }
    }
    if (state == "loading") {
        catalog_fetched_ = false;
        catalog_pending_ = true;
    } else if (state == "missing") {
        catalog_missing_ = true;
    } else if (state == "offline") {
        catalog_error_ = L"Couldn't reach github.com: the computer looks offline.";
    } else {
        JsonValue r = JsonValue::MakeObject();
        r.Set("ok", JsonValue::MakeBool(true));
        JsonValue list = JsonValue::MakeArray();
        auto entry = [&](const char* id, const char* version, const char* group, const char* name, const char* description) {
            JsonValue e = JsonValue::MakeObject();
            e.Set("addon", JsonValue::MakeStr(id));
            e.Set("version", JsonValue::MakeStr(version));
            if (group[0]) e.Set("group", JsonValue::MakeStr(group));
            e.Set("name", JsonValue::MakeStr(name));
            e.Set("author", JsonValue::MakeStr("Ombra"));
            e.Set("description", JsonValue::MakeStr(description));
            list.arr.push_back(std::move(e));
        };
        entry("lol-events", "1.0.0", "games", "League of Legends events", "Saves a clip on a multi-kill, an objective steal or an ace.");
        entry("cs2-events", "1.2.0", "games", "Counter-Strike 2 events", "Saves a clip on a clutch, an ace or a knife kill, from the game's own state feed.");
        entry("clip-uploader", "1.1.0", "clips", "Clip uploader", "Uploads a clip and copies its link, from the clip's menu.");
        entry("callout-captions", "0.3.1", "clips", "Callout captions", "Writes what was said in a clip as captions you can burn in.");
        entry("motion-blur", "1.1.0", "playing", "Motion blur", "Smooths fast pans in saved clips.");
        entry("session-notes", "0.2.0", "", "Session notes", "A note per play session, kept beside its clips.");
        for (JsonValue& e : list.arr) {
            // One not installed, one whose installed version works.
            if (Narrow(e, "addon") == "callout-captions" || Narrow(e, "addon") == "clip-uploader") e.Set("needs_ombra", JsonValue::MakeStr("0.4.2"));
            if (Narrow(e, "addon") == "session-notes") e.Set("outdated", JsonValue::MakeBool(true));
            const std::string id = Narrow(e, "addon");
            if (const char* icon = id == "lol-events" ? "sample:full" : id == "cs2-events" ? "sample:dark" : id == "clip-uploader" ? "sample:white" : nullptr)
                e.Set("icon", JsonValue::MakeStr(icon));
        }
        if (state.rfind("listed", 0) == 0) {
            entry("valorant-rounds", "1.0.0", "", "VALORANT round markers", "Marks each round's start and result on the clip timeline.");
            entry("obs-bridge", "1.0.0", "", "OBS bridge", "Starts an OBS recording when Ombra saves a clip.");
        }
        r.Set("addons", std::move(list));
        if (state == "stale") r.Set("fetch_error", JsonValue::MakeStr("the computer looks offline"));
        ApplyCatalogReply(&r);
        if (state.rfind("listed", 0) == 0) {  // a list the user added
            catalog_sources_.push_back({"kairo", L"Kairo's add-ons", L"kairo-dev", L"github.com/kairo-dev/ombra-addons"});
            for (CatalogAddon& c : catalog_)
                if (c.id == "valorant-rounds" || c.id == "obs-bridge") {
                    c.source = "kairo";
                    c.author = c.id == "obs-bridge" ? L"mirelle" : L"kairo-dev";
                    c.full_access = c.id == "obs-bridge";
                }
        }
        if (state == "linkoffer" || state == "listedoffer") {
            const bool repo = state == "linkoffer";
            JsonValue o = JsonValue::MakeObject();
            o.Set("ok", JsonValue::MakeBool(true));
            o.Set("token", JsonValue::MakeStr("sample"));
            o.Set("addon", JsonValue::MakeStr(repo ? "valorant-highlights" : "obs-bridge"));
            o.Set("name", JsonValue::MakeStr(repo ? "VALORANT highlights" : "OBS bridge"));
            o.Set("author", JsonValue::MakeStr(repo ? "kairo-dev" : "mirelle"));
            o.Set("version", JsonValue::MakeStr(repo ? "0.4.0" : "1.0.0"));
            o.Set("access", JsonValue::MakeStr(repo ? "confined" : "full"));
            JsonValue scopes = JsonValue::MakeArray();
            for (const char* sc : {"observe", "clips"}) scopes.arr.push_back(JsonValue::MakeStr(sc));
            o.Set("scopes", std::move(scopes));
            o.Set("clip_actions", JsonValue::MakeArray());
            JsonValue games = JsonValue::MakeArray();
            if (repo) games.arr.push_back(JsonValue::MakeStr("VALORANT"));
            o.Set("games", std::move(games));
            ApplyAddonOfferReply(&o);
            if (addon_offer_ && repo) {
                addon_offer_->link = L"github.com/kairo-dev/ombra-valorant";
                addon_offer_->release = L"v0.4.0";
            }
            if (addon_offer_ && !repo) addon_offer_->catalog_id = "obs-bridge";
        }
        if (state == "downloading") catalog_fetching_ = "cs2-events";
        if (state == "refused") catalog_refusals_["cs2-events"] = L"The download didn't match the catalog's checksum, so it wasn't installed.";
        if (state == "offer") {
            JsonValue o = JsonValue::MakeObject();
            o.Set("ok", JsonValue::MakeBool(true));
            o.Set("token", JsonValue::MakeStr("sample"));
            o.Set("addon", JsonValue::MakeStr("callout-captions"));
            o.Set("name", JsonValue::MakeStr("Callout captions"));
            o.Set("author", JsonValue::MakeStr("Ombra"));
            o.Set("version", JsonValue::MakeStr("0.3.1"));
            o.Set("access", JsonValue::MakeStr("confined"));
            JsonValue scopes = JsonValue::MakeArray();
            for (const char* s : {"clip_read", "clip_write", "progress"}) scopes.arr.push_back(JsonValue::MakeStr(s));
            o.Set("scopes", std::move(scopes));
            JsonValue actions = JsonValue::MakeArray();
            actions.arr.push_back(JsonValue::MakeStr("Make captions"));
            o.Set("clip_actions", std::move(actions));
            o.Set("games", JsonValue::MakeArray());
            ApplyAddonOfferReply(&o);
            if (addon_offer_) addon_offer_->catalog_id = "callout-captions";
        }
    }
    RebuildGroupRows(current_dpi_scale_);
    return true;
}

}  // namespace ombra_ui
