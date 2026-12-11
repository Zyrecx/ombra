// The add-on catalog (spec-addons "Catalog"): a JSON file listing each published version of each
// add-on, with the release zip's URL, size and SHA-256. Ombra never runs a repo's files: it
// downloads the zip an entry names, refuses it unless the hash matches, unpacks it, and hands the
// folder to the same install offer as "Install from a folder" (AddonHost::OfferInstall), so the
// access card shows what the downloaded manifest asks for, never what the catalog claims.
//
//   {"catalog": 1, "addons": [{"id": "motion-blur", "version": "1.0.0", "api": 1, "type": "addon",
//     "url": "https://github.com/.../motion-blur-1.0.0.zip", "size": 123456, "sha256": "<hex>",
//     "published": "2026-12-20T12:00:00Z", "group": "playing", "name": "Motion blur", "author": "Ombra",
//     "description": "...", "l10n": {"pt-BR": {"name": "...", "description": "..."}}}]}
//
// Name, author, description and l10n are only for browsing; the manifest inside the zip is what
// installs. A malformed entry is skipped with a warning, so one bad line hides one version only.
//
// The network runs in a child (`ombra.exe addon-fetch`, http.h). Nothing is fetched from an
// isolated instance (OMBRA_HOME) or before the first-run setup has finished, unless
// OMBRA_ADDON_CATALOG names a source: a URL, or a local file whose entries may then name local
// zips (tests and add-on development).
#pragma once

#include "ombra/addon_host.h"
#include "ombra/addon_manifest.h"

#include <windows.h>

#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace ombra {

inline constexpr const wchar_t* kDefaultAddonCatalog =
    L"https://raw.githubusercontent.com/Zyrecx/ombra-addons/main/catalog.json";
inline constexpr uint64_t kAddonCatalogMaxBytes = 4ull << 20;
inline constexpr uint64_t kAddonPackageMaxBytes = 64ull << 20;  // the zip as downloaded

struct AddonCatalogText {
    std::string name, description;
};

struct AddonCatalogEntry {
    std::string  id;
    AddonVersion version;
    int          api = 0;
    std::string  url;
    uint64_t     size = 0;
    std::string  sha256;  // lowercase hex
    int64_t      published_unix = 0;
    std::string  group;  // games | clips | playing (Browse's runs); "" or unknown: More
    std::string  name, author, description;
    std::map<std::string, AddonCatalogText> l10n;
};

struct AddonCatalog {
    std::vector<AddonCatalogEntry> entries;   // in file order
    std::vector<std::string>       warnings;  // entries left out, and why
};

// nullopt with `error` (one sentence) when the text isn't a catalog this Ombra reads.
std::optional<AddonCatalog> ParseAddonCatalog(const std::string& text, std::string& error);

// The highest version of `id` that needs no newer API than `api_max`, or null.
const AddonCatalogEntry* NewestAddonEntry(const AddonCatalog& catalog, const std::string& id, int api_max);

// `entry`'s browsing text in `language`: exact code, then its base language, then its own.
AddonCatalogText LocalizedCatalogText(const AddonCatalogEntry& entry, const std::string& language);

// "2026-12-20T12:00:00Z" (UTC, whole seconds) to Unix seconds; nullopt otherwise.
std::optional<int64_t> ParseUtcTimestamp(const std::string& text);

// Where the folder of an unpacked add-on zip is: `dir` when addon.json is at its root, else its one
// folder when the zip held a single folder with addon.json in it. Empty with `error` otherwise.
std::wstring AddonPackageFolder(const std::wstring& dir, std::string& error);

// ---- Child side ----

// `ombra.exe addon-fetch catalog`: the catalog into AddonCatalogCachePath.
// `ombra.exe addon-fetch package <url> <sha256> <size> <folder>`: the zip, checked, unpacked into
// <folder> (created; must not exist). Both print ok=1, or ok=0 and error=<sentence>; a catalog
// source that isn't there (HTTP 404) adds missing=1.
int RunAddonFetchChild(int argc, wchar_t** argv);

// ---- Engine side ----

// OMBRA_ADDON_CATALOG, else kDefaultAddonCatalog.
std::wstring AddonCatalogSource();
// Whether this instance may fetch the catalog now (see the top of this file).
bool AddonCatalogAllowed();
// <data_dir>\addon-catalog.json, the last catalog fetched.
std::wstring AddonCatalogCachePath();
// The cached catalog and when it was fetched (the file's time), or nullopt when none was.
std::optional<AddonCatalog> LoadCachedAddonCatalog(int64_t* fetched_unix);

struct AddonFetchResult {
    bool        ok = false;
    bool        missing = false;  // the source isn't there (the catalog repo isn't public yet)
    std::string error;            // one sentence
};
// Runs the child; ended early when `stop` (may be null) is signalled ("stopped").
AddonFetchResult FetchAddonCatalog(HANDLE stop);
AddonFetchResult FetchAddonPackage(const AddonCatalogEntry& entry, const std::wstring& folder, HANDLE stop);

// What the pipe's catalog requests act through, one per engine. A fetch blocks the request's own
// connection (each is served on its own thread), never the engine.
class AddonCatalogService {
public:
    explicit AddonCatalogService(AddonHost& host) : host_(host) {}
    ~AddonCatalogService() { Stop(); }
    AddonCatalogService(const AddonCatalogService&)            = delete;
    AddonCatalogService& operator=(const AddonCatalogService&) = delete;

    struct Listing {
        AddonFetchResult            fetch;  // of the refresh; ok when none was asked for
        std::optional<AddonCatalog> catalog;  // the cached copy, after the refresh
        int64_t                     fetched_unix = 0;
    };
    // The cached catalog, fetched again first when `refresh`.
    Listing List(bool refresh);
    // Downloads `id` `version` as the cached catalog lists it and offers it as a folder install is
    // (AddonHost::OfferInstall), its source the catalog's. Refused unless the manifest inside names
    // that id and version.
    std::optional<AddonInstallOffer> Offer(const std::string& id, const std::string& version, std::string& error);
    // Ends every fetch in flight ("stopped"); Stop also refuses new ones (engine exit).
    void Cancel();
    void Stop();

private:
    // A fresh stop event for one fetch, null once stopped.
    HANDLE Begin();
    void   End(HANDLE stop);

    AddonHost&          host_;
    std::mutex          mutex_;
    std::vector<HANDLE> stops_;  // one per fetch in flight
    bool                stopped_ = false;
    std::mutex          refresh_mutex_;  // one catalog fetch at a time: they share the cache file
};

}  // namespace ombra
