// Add-on manifests (addon.json) and the installed add-ons folder.
//
// An add-on is a folder, `<data_dir>\addons\<id>\<version>\`, holding addon.json and its files.
// Ombra reads every manifest at start and nothing else: an installed add-on costs nothing until one
// of its triggers fires. Everything a manifest declares (name, access, what it adds) can be shown
// without starting the add-on.
//
// Parsing is strict where a field decides what runs or what is allowed (id, entry, scopes,
// triggers, access): an unknown value refuses the whole manifest rather than guessing. Fields this
// Ombra doesn't know are ignored, so a newer manifest still loads where it asks for nothing new.
#pragma once

#include "ombra/addon_path.h"
#include "ombra/json.h"
#include "ombra/marker.h"

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace ombra {

// Longest add-on id. Its AppContainer profile name (addon_launch.h) is a prefix, the id and an
// instance suffix, and Windows caps that name at 64 characters.
inline constexpr size_t kAddonIdMaxChars = 40;
// A manifest larger than this is refused unread.
inline constexpr uint64_t kAddonManifestMaxBytes = 64 * 1024;

struct AddonVersion {
    uint32_t major = 0, minor = 0, patch = 0;
    friend auto operator<=>(const AddonVersion&, const AddonVersion&) = default;
};
// "MAJOR.MINOR.PATCH", each a plain decimal number without leading zeros (semver's core).
std::optional<AddonVersion> ParseAddonVersion(const std::string& text);
std::string                 AddonVersionText(const AddonVersion& v);

// What an add-on runs against.
struct AddonPlatform {
    int          api_max = 0;  // the newest API version it speaks
    AddonVersion ombra;
    int          api_min = 1;  // the oldest it still speaks
};
// This Ombra: protocol.h's API versions and version.h's AppVersion.
const AddonPlatform& ThisAddonPlatform();
// Why an add-on needing `api` and `min_ombra` is too new for `platform` ("it needs ..."); empty: it isn't.
std::string AddonTooNew(int api, const std::optional<AddonVersion>& min_ombra,
                        const AddonPlatform& platform = ThisAddonPlatform());
// The Ombra version a too new add-on needs; empty when only its API version makes it so.
std::string AddonNeedsOmbra(const std::optional<AddonVersion>& min_ombra, const AddonPlatform& platform = ThisAddonPlatform());
// Whether an add-on made for `api` is too old for `platform`. Its manifest still parses, so an
// installed one stays listed and can update; whoever would install, link or run it checks this.
bool AddonOutdated(int api, const AddonPlatform& platform = ThisAddonPlatform());
inline constexpr const char* kAddonOutdatedError = "it needs an update from its author";
// Why nothing else installs under a bundled add-on's id, nor updates it.
inline constexpr const char* kAddonBundledError = "that add-on comes with Ombra and updates with it";

// Lowercase ASCII letters and digits in parts joined by single dots or hyphens, 1 to
// kAddonIdMaxChars: "motion-blur", "ombra.league".
bool ValidAddonId(const std::string& id);

// An l10n key: "de", "pt-BR", "zh-Hant".
bool ValidAddonLanguageCode(const std::string& code);

// What an add-on may do through its connection. The first four are the public API's (spec-app-api
// "Scopes"); the rest are add-on only.
enum class AddonScope : uint32_t {
    kClips      = 1u << 0,  // save clips
    kRecording  = 1u << 1,  // start/stop its own recordings, markers
    kObserve    = 1u << 2,  // status and events
    kControl    = 1u << 3,  // Instant Replay on/off
    kClipRead   = 1u << 4,  // read the clip it was started for
    kClipWrite  = 1u << 5,  // write a clip derived from it
    kProgress   = 1u << 6,  // report progress on a toast Ombra owns
    kCs2Data    = 1u << 7,  // Counter-Strike 2's live match data (cs2_data.h)
    kInternet   = 1u << 8,  // confined: reach the internet, on some networks local devices too, never this PC's own servers
    kWindow     = 1u << 9,  // confined: show windows on the user's desktop, where it can see the screen
    kPerformance = 1u << 10,  // the running game's performance numbers (perf_feed.h)
    kPanels     = 1u << 11,  // on-screen panels over the running game, or always (panel_registry.h)
    kMedia      = 1u << 12,  // confined: Windows' media sessions, what other apps play: read and control
};
using AddonScopes = uint32_t;  // AddonScope bits
const char* AddonScopeName(AddonScope scope);
inline bool HasScope(AddonScopes set, AddonScope s) { return (set & static_cast<uint32_t>(s)) != 0; }

enum class AddonAccess {
    kConfined,  // AppContainer (default)
    kFull,      // a normal process with the user's rights
};

// What starts the add-on. Nothing else ever does.
enum class AddonTrigger : uint32_t {
    kClipAction = 1u << 0,  // the user picked one of its clip actions
    kClipSaved  = 1u << 1,  // a clip was saved: one run per file; never with kGame
    kGame       = 1u << 2,  // one of its games is running
    kDesktop    = 1u << 3,  // the user set one of its panels to always be up: it runs as long as that holds; only with kGame
};
using AddonTriggers = uint32_t;
inline bool HasTrigger(AddonTriggers set, AddonTrigger t) { return (set & static_cast<uint32_t>(t)) != 0; }

// In "games": every game in the user's Games list.
inline constexpr char kAddonAnyGame[] = "*";

struct AddonClipAction {
    std::string id;     // ValidAddonId's rules
    std::string title;  // what the clip's menu shows
};

// A setting the add-on declares; Ombra draws it from this, stores its value under `addons.<id>` in
// config.json and hands the values to the add-on (hello reply, `settings` event).
enum class AddonSettingKind {
    kCheckbox,  // true/false
    kNumber,    // a number in [min, max], on `step` when it is above 0
    kDropdown,  // one of `options`' values
    kText,      // up to max_length bytes of text
    kTemplate,  // the same, with the add-on's variables in it as `{id}`; the add-on fills them in
    kInfo,      // a line of text the add-on shows; no value
    kEvent,     // what a game's event does: "off", "marker" or "clip"; Ombra names the choices
};
struct AddonSettingOption {
    std::string value;  // what the add-on gets; a variable's id
    std::string title;  // what the user sees
    std::string sample; // a variable's: what it might say, for the line under the field
};
struct AddonSetting {
    std::string                     id;     // lowercase letters, digits and '_', from a letter
    AddonSettingKind                kind = AddonSettingKind::kCheckbox;
    std::string                     title;  // the label; an info line's text
    std::string                     description;
    JsonValue                       def;    // the default: a Bool, Number or String by kind; Null for info
    double                          min = 0, max = 0, step = 0;  // kNumber
    std::vector<AddonSettingOption> options;                     // kDropdown; kTemplate: its variables; kEvent: its fixed three, in English
    size_t                          max_length = 0;              // kText, kTemplate
    bool                            required = false;            // kText, kTemplate: blocks a run while empty
    MarkerType                      marker = MarkerType::kGeneric;  // kEvent: the marker it places ("kind"),
    bool                            important = false;              // and whether as an important one
};

// One of the add-on's games with settings of its own: shown together under the game, whose switch
// Ombra itself obeys (switched off, the add-on doesn't start with that game).
struct AddonGameSettings {
    std::string              game;         // its exe, one of the manifest's "games"
    std::string              title;        // the game's name, to show
    std::string              name;         // `title` as declared, never translated: what the Games list calls it
    std::string              description;  // what its settings come to; may be empty
    std::string              switch_id;    // the kCheckbox setting that is the game's switch
    std::vector<std::string> settings;     // ids of its other settings, in order
};

// An on-screen panel the add-on may put up, told ahead so that the user can arrange it while the
// add-on isn't running. One it doesn't list can still go up.
struct AddonPanel {
    std::string id;      // the "panel" of its requests
    std::string title;   // what the user sees
    JsonValue   sample;  // an example of it, as its request ("panel" set): ParsePanelLayout takes it; Null: none
};

// One language's text for what Ombra shows from a manifest; an empty or missing string keeps the
// manifest's own.
struct AddonSettingText {
    std::string                        title, description;
    std::map<std::string, std::string> options;  // option value or variable id -> title
};
struct AddonText {
    std::string                             name, description;
    std::map<std::string, std::string>      clip_actions;  // action id -> title
    std::map<std::string, AddonSettingText> settings;      // setting id -> text
    std::map<std::string, AddonSettingText> games;         // a game's exe as declared -> text (no options)
    std::map<std::string, std::string>      panels;        // panel id -> title
};

struct AddonManifest {
    std::string                  id;
    std::string                  name;
    AddonVersion                 version;
    std::string                  author;
    std::string                  description;
    int                          api = 0;      // lowest Ombra API version it needs
    std::optional<AddonVersion>  min_ombra;    // lowest Ombra it needs, for what came without a new API version
    std::string                  entry;        // the exe, relative to its folder, '\' separated
    std::string                  icon;         // its picture, as `entry`; empty: none, or one CheckAddonIcon refuses
    AddonScopes                  scopes = 0;
    AddonAccess                  access = AddonAccess::kConfined;
    AddonTriggers                triggers = 0;
    std::vector<AddonClipAction> clip_actions;  // non-empty exactly when kClipAction
    std::vector<std::string>     games;         // exe names or kAddonAnyGame; non-empty exactly when kGame
    std::vector<AddonSetting>    settings;
    bool                         preview_settings = false;  // hears unsaved ones while its panels are arranged
    std::vector<AddonGameSettings> game_settings;  // a setting is in at most one of them
    std::vector<AddonPanel>      panels;       // only with the panels scope
    std::map<std::string, AddonText> l10n;     // language code ("pt-BR", "de") -> its text
    // What parsing left out without refusing the manifest (an l10n entry that isn't valid text, a panel's bad sample):
    // logged by whoever reads it.
    std::vector<std::string>     warnings;
};

// `m` with its shown text in `language` (an Ombra language code): the l10n entry of that exact
// code, else one of its base language ("pt" for "pt-BR"), else the manifest's own text.
AddonManifest LocalizedAddonManifest(const AddonManifest& m, const std::string& language);

// The values the add-on gets: each valued setting's `stored` value (an object, from config.json)
// where it still fits the declaration, else its default. Ignores anything else in `stored`.
JsonValue AddonSettingValues(const AddonManifest& m, const JsonValue* stored);
// Whether `values` (an object) fits the declarations exactly: every key a valued setting, every
// value of its kind and range. Settings left out take their default. False with `error` (one sentence).
bool CheckAddonSettingValues(const AddonManifest& m, const JsonValue& values, std::string& error);
// Whether the user switched the add-on off for the game whose exe is named `exe` (any case), by
// `stored` as above. A game without settings of its own has no switch.
bool AddonGameSwitchedOff(const AddonManifest& m, const std::string& exe, const JsonValue* stored);
// Whether a game's run of it does nothing a user would miss but its panels: with all of them off it
// needn't run. One that could be doing more (markers, the internet, full access) isn't.
bool AddonOnlyShowsPanels(const AddonManifest& m);
// The first required setting `values` (AddonSettingValues') leaves empty, or null.
const AddonSetting* MissingRequiredSetting(const AddonManifest& m, const JsonValue& values);

// Parses addon.json's text. nullopt with `error` set (one plain sentence) when it isn't a valid
// manifest, or needs a newer Ombra than `platform` (AddonTooNew's text). Skins (`"type":"skin"`) are
// refused for now: nothing reads them yet.
std::optional<AddonManifest> ParseAddonManifest(const std::string& text, std::string& error,
                                                const AddonPlatform& platform = ThisAddonPlatform());

// Reads and parses `<dir>\addon.json`, as ParseAddonManifest; a mistake in it reads "addon.json: ...".
std::optional<AddonManifest> ReadAddonManifest(const std::wstring& dir, std::string& error,
                                               const AddonPlatform& platform = ThisAddonPlatform());

// Where `m`'s picture is, its add-on being in `dir`; empty when it has none.
std::wstring AddonIconPath(const std::wstring& dir, const AddonManifest& m);

// What `<dir>\addon.json` says it is and needs, however new the Ombra it is for: nothing else in it
// is checked. nullopt when one of these isn't valid.
struct AddonHeader {
    std::string                 id;
    AddonVersion                version;
    int                         api = 0;
    std::optional<AddonVersion> min_ombra;
};
std::optional<AddonHeader> ReadAddonHeader(const std::wstring& dir);

// Where an add-on comes from.
enum class AddonKind {
    kInstalled,  // by the user, who allowed it
    kDev,        // linked by a developer (addon_dev.h)
    kBundled,    // with Ombra: trusted as Ombra itself is
};

struct InstalledAddon {
    AddonManifest manifest;
    std::wstring  dir;         // <root>\<id>\<version>; bundled: <root>\<id>; a developer's: its copy (addon_dev.h)
    std::wstring  entry_path;  // dir + '\' + entry; empty for one too new for this Ombra
    std::wstring  dev_source;  // a developer's add-on: the folder it is linked to; else empty
    bool          bundled = false;

    AddonKind Kind() const {
        return bundled ? AddonKind::kBundled : dev_source.empty() ? AddonKind::kInstalled : AddonKind::kDev;
    }
};

// The add-ons under `root` (`<root>\<id>\<version>\addon.json`), one version of each id, sorted by
// id: the highest that runs on `platform`, else the highest too new for it (AddonTooNew), else the
// highest outdated one (AddonOutdated). Of a too new one only what the Add-ons page shows is read
// (id, version, needs, name, author, description, icon, access), so nothing starts it. A folder whose
// manifest is invalid, or names another id or version than its folders, is skipped with a log line.
// A missing root is no add-ons.
std::vector<InstalledAddon> ScanAddons(const std::wstring& root, const AddonPlatform& platform = ThisAddonPlatform());

// The add-ons that come with Ombra (`<root>\<id>\addon.json`, one version each), as ScanAddons
// otherwise, less any too new. They run without the user being asked, so one with full access is
// skipped too.
std::vector<InstalledAddon> ScanBundledAddons(const std::wstring& root, const AddonPlatform& platform = ThisAddonPlatform());

// `<data_dir>\addons`, or empty when data_dir is unresolvable.
std::wstring AddonsRoot();

// `addons` beside this exe. An isolated instance uses OMBRA_TEST_BUNDLED_ADDONS instead, empty
// without it: a test never runs what the exe's folder holds.
std::wstring BundledAddonsRoot();

}  // namespace ombra
