// The add-on catalog (spec-addons "Catalog"): a JSON file listing each published version of each
// add-on, with the release zip's URL, size and SHA-256. Ombra never runs a repo's files: it
// downloads the zip an entry names, refuses it unless the hash matches, unpacks it, and hands the
// folder to the same install offer as "Install from a folder" (AddonHost::OfferInstall), so the
// access card shows what the downloaded manifest asks for, never what the catalog claims.
//
//   {"catalog": 1, "addons": [{"id": "motion-blur", "version": "1.0.0", "api": 1, "type": "addon",
//     "url": "https://github.com/.../motion-blur-1.0.0.zip", "size": 123456, "sha256": "<hex>",
//     "min_ombra": "0.4.2", "published": "2026-12-20T12:00:00Z", "group": "playing", "name": "Motion blur", "author": "Ombra",
//     "description": "...", "access": "confined", "l10n": {"pt-BR": {"name": "...", "description": "..."}},
//     "icon": {"url": "https://....png", "sha256": "<hex>"}}]}
//
// Name, author, description, access, l10n and icon are only for browsing; the manifest inside the
// zip is what installs. The icon is a copy of the zip's (CheckAddonIcon's limits); only the
// catalog's own are fetched, never a shared list's, whose addresses nobody checked. A malformed
// entry is skipped with a warning, so one bad line hides one version only.
//
// Links: anyone's add-on also installs from its own GitHub repo, the latest
// release's zip (`addon-fetch link`, through GitHub's REST API: 60 unauthenticated requests an hour
// per address), and a shared list in the catalog format (plus optional top-level "name" and
// "author") is kept beside the catalog (`addon-lists.json`, copies in `addon-lists\`). Neither is
// checked by Ombra: the access card and the sandbox stand between them and the user. A link add-on
// updates only when the user presses Update; one from the catalog may update by itself (CheckUpdates).
//
// The network runs in a child (`ombra.exe addon-fetch`, http.h). Nothing is fetched from an
// isolated instance (OMBRA_HOME) or before the first-run setup has finished, unless
// OMBRA_ADDON_CATALOG names a source (a URL, or a local file whose entries may then name local
// zips) or OMBRA_ADDON_GITHUB names a local folder standing in for GitHub (`<owner>\<repo>.json`,
// its latest release object; an asset https://github.com/<owner>/<repo>/releases/download/<tag>/<file>
// reads `<owner>\<repo>\<file>`): tests and add-on development.
#pragma once

#include "ombra/addon_host.h"
#include "ombra/addon_manifest.h"
#include "ombra/update.h"
#include "ombra/wake_event.h"

#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace ombra {

inline constexpr const wchar_t* kDefaultAddonCatalog =
    L"https://raw.githubusercontent.com/Zyrecx/ombra-addons/main/catalog.json";
inline constexpr uint64_t kAddonCatalogMaxBytes = 4ull << 20;
inline constexpr uint64_t kAddonPackageMaxBytes = 64ull << 20;  // the zip as downloaded
inline constexpr size_t   kAddonSharedListsMax  = 32;

struct AddonCatalogText {
    std::string name, description;
};

struct AddonCatalogEntry {
    std::string  id;
    AddonVersion version;
    int          api = 0;
    std::optional<AddonVersion> min_ombra;  // with `api`, as the manifest's: checked before downloading
    std::string  url;
    uint64_t     size = 0;
    std::string  sha256;  // lowercase hex
    int64_t      published_unix = 0;
    std::string  group;  // games | clips | playing (Browse's runs); "" or unknown: More
    // "confined" | "full" | "" (unsaid): the row's tag only. A list could claim "confined" for a
    // full-access add-on; the card reads the zip's manifest and shows the truth before install.
    std::string  access;
    std::string  name, author, description;
    std::map<std::string, AddonCatalogText> l10n;
    std::string  icon_url, icon_sha256;  // its picture, both or neither
};

struct AddonCatalog {
    std::string                    name, author;  // a shared list's own; the catalog has none
    std::vector<AddonCatalogEntry> entries;   // in file order
    std::vector<std::string>       warnings;  // entries left out, and why
};

// nullopt with `error` (one sentence) when the text isn't a catalog this Ombra reads.
std::optional<AddonCatalog> ParseAddonCatalog(const std::string& text, std::string& error);

// The highest version of `id` that `platform` runs (neither too new nor outdated), or null.
const AddonCatalogEntry* NewestAddonEntry(const AddonCatalog& catalog, const std::string& id,
                                          const AddonPlatform& platform = ThisAddonPlatform());

enum class AddonFit { kRuns, kTooNew, kOutdated };
// The version of `id` Browse lists and how it fits `platform`: NewestAddonEntry's; else, of the too
// new ones, the one the smallest Ombra update reaches, as far as they say which; else the newest
// outdated one. Null: no such id.
struct AddonBrowseEntry {
    const AddonCatalogEntry* entry = nullptr;
    AddonFit                 fit   = AddonFit::kRuns;
};
AddonBrowseEntry BrowseAddonEntry(const AddonCatalog& catalog, const std::string& id,
                                  const AddonPlatform& platform = ThisAddonPlatform());

// What is out beyond an installed version. All empty: nothing known.
struct AddonNewer {
    std::string version;      // one this Ombra runs
    std::string blocked;      // with no such one: one that needs a newer Ombra
    std::string needs_ombra;  // blocked: the Ombra version it needs, "" when only its API says so
};

// `entry`'s browsing text in `language`: exact code, then its base language, then its own.
AddonCatalogText LocalizedCatalogText(const AddonCatalogEntry& entry, const std::string& language);

// "2026-12-20T12:00:00Z" (UTC, whole seconds) to Unix seconds; nullopt otherwise.
std::optional<int64_t> ParseUtcTimestamp(const std::string& text);

// Where the folder of an unpacked add-on zip is: `dir` when addon.json is at its root, else its one
// folder when the zip held a single folder with addon.json in it. Empty with `error` otherwise.
std::wstring AddonPackageFolder(const std::wstring& dir, std::string& error);

// A GitHub repo, as a link names it.
struct AddonRepo {
    std::string owner, name;
    bool        operator==(const AddonRepo&) const = default;
};
// "github.com/owner/repo", with or without https:// and www., and with anything after the repo
// ("/releases", "?tab=readme", ".git"); nullopt otherwise. Owner and repo may hold only letters,
// digits, '-', '_' and '.' (they go into a URL path and a command line).
std::optional<AddonRepo> ParseAddonRepoLink(const std::string& link);
// "github.com/owner/repo": how a link add-on's row names its repo, and how it is kept.
std::string AddonRepoLinkText(const AddonRepo& repo);
// The repo of a release asset's URL (https://github.com/<owner>/<repo>/releases/download/...).
std::optional<AddonRepo> AddonRepoOfAssetUrl(const std::string& url);
// The zip in `release` that is the add-on: its only .zip, else the one .zip whose name starts with
// the repo's name or `id` (when given). Null with `error` (one sentence) otherwise.
const ReleaseAsset* PickAddonReleaseZip(const ReleaseInfo& release, const AddonRepo& repo, const std::string& id,
                                        std::string& error);
// Whether `link` names a shared list (a .json file) rather than a repo.
bool IsAddonListLink(const std::string& link);

// ---- Child side ----

// `ombra.exe addon-fetch catalog`: the catalog into AddonCatalogCachePath.
// `ombra.exe addon-fetch icons`: the pictures the cached catalog's Browse rows name and
// AddonCatalogIconPath doesn't hold yet, each checked; drops those no entry names any more. One
// that fails adds failed=<id>: <why>, and doesn't stop the rest.
// `ombra.exe addon-fetch list <url> <file>`: a shared list into <file>, kept only when it parses.
// `ombra.exe addon-fetch package <url> <sha256> <size> <folder>`: the zip, checked, unpacked into
// <folder> (created; must not exist).
// `ombra.exe addon-fetch link <owner> <repo> <id|-> <folder>`: the repo's latest release's add-on
// zip (PickAddonReleaseZip), checked against GitHub's digest (or hashed here when it lists none),
// unpacked into <folder>; adds tag=, url=, sha256= and asset= (GitHub's id of it).
// `ombra.exe addon-fetch latest <owner/repo>...`: one latest=<owner/repo> <tag> line for each repo
// whose latest release could be read, then asset=<id> and asset=<sha256> (if listed) for each file.
// All print ok=1, or ok=0 and error=<sentence>; a source that isn't there (HTTP 404) adds missing=1.
int RunAddonFetchChild(int argc, wchar_t** argv);

// ---- Engine side ----

// OMBRA_ADDON_CATALOG, else kDefaultAddonCatalog.
std::wstring AddonCatalogSource();
// Whether this instance may fetch add-ons now (see the top of this file).
bool AddonCatalogAllowed();
// <data_dir>\addon-catalog.json, the last catalog fetched.
std::wstring AddonCatalogCachePath();
// <data_dir>\addon-icons\<sha256>.png, where the entry's picture is kept once fetched (another
// picture is another path); empty when it names none.
std::wstring AddonCatalogIconPath(const AddonCatalogEntry& entry);
// The cached catalog and when it was fetched (the file's time), or nullopt when none was.
std::optional<AddonCatalog> LoadCachedAddonCatalog(int64_t* fetched_unix);

struct AddonFetchResult {
    bool        ok = false;
    bool        missing = false;  // the source isn't there (the catalog repo isn't public yet)
    std::string error;            // one sentence
    std::vector<std::pair<std::string, std::string>> values;  // the child's other key=value lines
};
// Runs the child; ended early when `stop` is set ("stopped").
AddonFetchResult FetchAddonCatalog(const StopEvent& stop);
AddonFetchResult FetchAddonPackage(const AddonCatalogEntry& entry, const std::wstring& folder, const StopEvent& stop);

// Automatic updates: only an add-on installed from the catalog, confined,
// not turned off after crashing, whose update is at least kAddonAutoUpdateAgeS old by the entry's
// `published` (hijacked releases are usually pulled within hours) and asks for nothing new, while
// it isn't running. Anything else waits for the user's Update, which shows what is new.
inline constexpr int64_t kAddonAutoUpdateAgeS = 3 * 24 * 3600;
// Why installed add-on `approval`'s update to `entry` may not install by itself, before it is
// downloaded (for the log); null when it may. `updates_on`: `updates.addons`.
const char* AddonAutoUpdateRefusal(const AddonApproval& approval, bool updates_on, const AddonCatalogEntry& entry,
                                   int64_t now_unix);
// The same for the downloaded update as its offer reads it.
const char* AddonAutoUpdateOfferRefusal(const AddonInstallOffer& offer);

// A shared list the user added, as kept.
struct AddonSharedList {
    std::string  id;   // names it in requests: the start of its URL's SHA-256
    std::string  url;
    AddonCatalog catalog;  // its last good copy
};
// The kept lists, in the order added.
std::vector<AddonSharedList> LoadAddonSharedLists();

// What the pipe's catalog requests act through, one per engine. A fetch blocks the request's own
// connection (each is served on its own thread), never the engine.
class AddonCatalogService {
public:
    explicit AddonCatalogService(AddonHost& host) : host_(host) {}
    ~AddonCatalogService();
    AddonCatalogService(const AddonCatalogService&)            = delete;
    AddonCatalogService& operator=(const AddonCatalogService&) = delete;

    struct Listing {
        AddonFetchResult            fetch;  // of the refresh; ok when none was asked for
        std::optional<AddonCatalog> catalog;  // the cached copy, after the refresh
        int64_t                     fetched_unix = 0;
        std::vector<AddonSharedList> lists;
    };
    // The cached catalog and the kept lists; with `refresh`, fetched again first, and the link
    // add-ons' latest releases looked up.
    Listing List(bool refresh);
    // Fetches the pictures of the cached catalog's rows that aren't kept yet (`addon-fetch icons`);
    // apart from List, so the list never waits for them.
    void FetchIcons();
    // Downloads `id` `version` as the cached catalog (or, with `list`, that kept list) lists it and
    // offers it as a folder install is (AddonHost::OfferInstall), its source the catalog's (the
    // list's) URL. Refused unless the manifest inside names that id and version.
    std::optional<AddonInstallOffer> Offer(const std::string& id, const std::string& version, const std::string& list,
                                           std::string& error);

    struct LinkResult {
        std::optional<AddonInstallOffer> offer;    // a repo's add-on
        std::string                      release;  // its release's tag
    };
    // What the user pasted: a repo (its latest release's add-on, offered) or a shared list (fetched
    // and kept: no offer). `update`: the installed add-on this must be a newer release of, from the
    // repo it came from. nullopt with `error` (one sentence naming the cause).
    std::optional<LinkResult> Link(const std::string& link, const std::string& update, std::string& error);
    // Forgets kept list `id`; what was installed from it stays.
    bool RemoveList(const std::string& id, std::string& error);
    // Looks up the latest release of every installed link add-on (one child), for NewerRelease.
    // Nothing runs without one. `unless_within_s`: skipped when the last lookup is that recent
    // (Browse refreshes on every open; the 60 requests an hour are shared with Ombra's update check).
    void CheckLinkReleases(int64_t unless_within_s = 0);
    // The same on a thread of its own, for a reply that shouldn't wait on GitHub; at most one runs.
    void CheckLinkReleasesInBackground(int64_t unless_within_s);
    // What is out of `id` at `link` beyond `installed`, as last looked up. The release's tag says
    // which version, until a download has shown what its zip really holds and needs.
    AddonNewer NewerRelease(const std::string& link, const std::string& id, const AddonVersion& installed);
    // What the cached catalog lists of `id` beyond `installed`.
    AddonNewer NewerInCatalog(const std::string& id, const AddonVersion& installed);

    struct UpdateCheck {
        AddonFetchResult         fetch;      // of the catalog; ok when nothing needed it
        std::vector<std::string> installed;  // "id version", installed by themselves
    };
    // With an add-on installed from the catalog: fetches the catalog and installs the updates
    // AddonAutoUpdateRefusal and AddonAutoUpdateOfferRefusal allow (Ombra's scheduled update
    // check, and the Add-ons page's "Check for updates"). The others show as `newer` on their rows.
    // `updates_on`: `updates.addons`. Blocks for the downloads.
    UpdateCheck CheckUpdates(bool updates_on);
    // Ends every fetch in flight ("stopped"); Stop also refuses new ones (engine exit).
    void Cancel();
    void Stop();

private:
    // A fresh stop event for one fetch, until its End; null once stopped.
    StopEvent* Begin();
    void       End(const StopEvent* stop);
    void       RefreshLists(const StopEvent& stop);
    struct LinkRelease {
        std::string              link, tag;
        std::vector<std::string> assets;  // its files' ids and digests; empty: not looked at, or no files now
        // Once downloaded: the add-on its zip holds, whatever the tag says.
        std::optional<AddonHeader> held;
        std::string                held_asset, held_sha256;  // the zip's
    };
    void RememberReleases(const std::vector<LinkRelease>& releases);

    AddonHost&          host_;
    std::mutex          mutex_;
    std::vector<std::unique_ptr<StopEvent>> stops_;  // one per fetch in flight
    bool                stopped_ = false;
    std::mutex          refresh_mutex_;   // one catalog fetch at a time: they share the cache file
    std::mutex          icons_mutex_;     // one FetchIcons at a time
    std::mutex          lists_mutex_;     // addon-lists.json and its copies
    std::mutex          releases_mutex_;  // addon-link-releases.json
    std::mutex          updates_mutex_;   // one CheckUpdates at a time, and waits_for_user_
    // "id version sha256" of downloaded updates that asked for more: not fetched again each check.
    std::set<std::string> waits_for_user_;
    // The same key -> when its download or install last failed: tried again a day later.
    std::map<std::string, int64_t> failed_unix_;
    std::atomic<int64_t> releases_checked_unix_{0};
    std::mutex           releases_thread_mutex_;
    std::thread          releases_thread_;
    std::atomic<bool>    releases_running_{false};
};

}  // namespace ombra
