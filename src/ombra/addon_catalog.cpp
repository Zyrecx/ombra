#include "ombra/addon_catalog.h"

#include "ombra/app_name.h"
#include "ombra/http.h"
#include "ombra/json.h"
#include "ombra/log.h"
#include "ombra/paths.h"
#include "ombra/update.h"
#include "ombra/util.h"
#include "ombra/zip_reader.h"

#include <windows.h>
#include <bcrypt.h>

#include <algorithm>
#include <chrono>
#include <ctime>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>
#include <tuple>

namespace ombra {

namespace {

namespace fs = std::filesystem;

constexpr size_t   kDescriptionMaxBytes = 500;  // as the manifest's
constexpr size_t   kUrlMaxChars         = 2048;
constexpr uint32_t kCatalogTimeoutMs    = 60 * 1000;
constexpr uint32_t kPackageTimeoutMs    = 10 * 60 * 1000;

const JsonValue* Member(const JsonValue& obj, const char* key, JsonValue::Type type) {
    const JsonValue* v = obj.Find(key);
    return v && v->type == type ? v : nullptr;
}

// A whole number in [lo, hi], or nullopt.
std::optional<uint64_t> WholeNumber(const JsonValue* v, uint64_t lo, uint64_t hi) {
    if (!v || v->type != JsonValue::Type::Number || v->num < static_cast<double>(lo) ||
        v->num > static_cast<double>(hi) || v->num != static_cast<double>(static_cast<uint64_t>(v->num)))
        return std::nullopt;
    return static_cast<uint64_t>(v->num);
}

bool ValidUrlText(const std::string& url) {
    if (url.empty() || url.size() > kUrlMaxChars) return false;
    for (const char c : url)
        if (static_cast<unsigned char>(c) <= 0x20 || c == 0x7f || c == '"') return false;
    return true;
}

// 64 hex digits, lowercased; empty when it isn't.
std::string Sha256Text(const std::string& text) {
    if (text.size() != 64) return {};
    std::string out;
    for (const char c : text) {
        if (c >= '0' && c <= '9') out += c;
        else if (c >= 'a' && c <= 'f') out += c;
        else if (c >= 'A' && c <= 'F') out += static_cast<char>(c - 'A' + 'a');
        else return {};
    }
    return out;
}

// An optional shown string: absent is fine, present must be valid.
bool ShownText(const JsonValue& obj, const char* key, size_t max_bytes, std::string& out) {
    const JsonValue* v = obj.Find(key);
    if (!v) return true;
    if (v->type != JsonValue::Type::String || !ValidShownText(v->str, max_bytes)) return false;
    out = v->str;
    return true;
}

std::optional<AddonCatalogEntry> ParseEntry(const JsonValue& v, std::string& why) {
    AddonCatalogEntry e;
    if (v.type != JsonValue::Type::Object) {
        why = "isn't an object";
        return std::nullopt;
    }
    const JsonValue* id = Member(v, "id", JsonValue::Type::String);
    if (!id || !ValidAddonId(id->str)) {
        why = "has no valid \"id\"";
        return std::nullopt;
    }
    e.id                     = id->str;
    const JsonValue* version = Member(v, "version", JsonValue::Type::String);
    const auto       parsed  = version ? ParseAddonVersion(version->str) : std::nullopt;
    if (!parsed) {
        why = "has no valid \"version\"";
        return std::nullopt;
    }
    e.version = *parsed;
    const auto api = WholeNumber(v.Find("api"), 1, 1000);
    if (!api) {
        why = "has no valid \"api\"";
        return std::nullopt;
    }
    e.api = static_cast<int>(*api);
    if (const JsonValue* min_ombra = v.Find("min_ombra")) {
        if (min_ombra->type == JsonValue::Type::String) e.min_ombra = ParseAddonVersion(min_ombra->str);
        if (!e.min_ombra) {
            why = "has a \"min_ombra\" that isn't MAJOR.MINOR.PATCH";
            return std::nullopt;
        }
    }
    const JsonValue* url = Member(v, "url", JsonValue::Type::String);
    if (!url || !ValidUrlText(url->str)) {
        why = "has no valid \"url\"";
        return std::nullopt;
    }
    e.url           = url->str;
    const auto size = WholeNumber(v.Find("size"), 1, kAddonPackageMaxBytes);
    if (!size) {
        why = "has no \"size\" up to " + std::to_string(kAddonPackageMaxBytes >> 20) + " MB";
        return std::nullopt;
    }
    e.size                  = *size;
    const JsonValue* sha256 = Member(v, "sha256", JsonValue::Type::String);
    e.sha256                = sha256 ? Sha256Text(sha256->str) : std::string();
    if (e.sha256.empty()) {
        why = "has no valid \"sha256\"";
        return std::nullopt;
    }
    if (const JsonValue* published = v.Find("published")) {
        const auto t = published->type == JsonValue::Type::String ? ParseUtcTimestamp(published->str) : std::nullopt;
        if (!t) {
            why = "has a \"published\" that isn't a UTC time like 2026-12-20T12:00:00Z";
            return std::nullopt;
        }
        e.published_unix = *t;
    }
    // Browse's run; a group this Ombra doesn't know (or a malformed one) lists under More.
    if (const JsonValue* group = Member(v, "group", JsonValue::Type::String); group && ValidAddonId(group->str))
        e.group = group->str;
    // Only a hint for the row's tag; one this Ombra doesn't know is left unsaid.
    if (const JsonValue* access = Member(v, "access", JsonValue::Type::String);
        access && (access->str == "confined" || access->str == "full"))
        e.access = access->str;
    // Half a picture is none; the add-on still lists.
    if (const JsonValue* icon = Member(v, "icon", JsonValue::Type::Object)) {
        const JsonValue*  at     = Member(*icon, "url", JsonValue::Type::String);
        const JsonValue*  sum    = Member(*icon, "sha256", JsonValue::Type::String);
        const std::string digest = sum ? Sha256Text(sum->str) : std::string();
        if (at && ValidUrlText(at->str) && !digest.empty()) {
            e.icon_url    = at->str;
            e.icon_sha256 = digest;
        }
    }
    if (!ShownText(v, "name", kAppNameMaxBytes, e.name) || !ShownText(v, "author", kAppNameMaxBytes, e.author) ||
        !ShownText(v, "description", kDescriptionMaxBytes, e.description)) {
        why = "has a \"name\", \"author\" or \"description\" that isn't valid text";
        return std::nullopt;
    }
    if (const JsonValue* l10n = v.Find("l10n")) {
        if (l10n->type != JsonValue::Type::Object) {
            why = "has an \"l10n\" that isn't an object of languages";
            return std::nullopt;
        }
        for (const auto& [code, text] : l10n->obj) {
            AddonCatalogText t;
            if (!ValidAddonLanguageCode(code) || text.type != JsonValue::Type::Object ||
                !ShownText(text, "name", kAppNameMaxBytes, t.name) ||
                !ShownText(text, "description", kDescriptionMaxBytes, t.description)) {
                why = "has an l10n \"" + code + "\" that isn't a language with valid text";
                return std::nullopt;
            }
            e.l10n[code] = std::move(t);
        }
    }
    return e;
}

int64_t DaysFromCivil(int64_t y, unsigned m, unsigned d) {  // Howard Hinnant's days_from_civil
    y -= m <= 2;
    const int64_t  era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(y - era * 400);
    const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + static_cast<int64_t>(doe) - 719468;
}

bool IsLocalSource(const std::wstring& source) {
    return source.rfind(L"https://", 0) != 0 && source.rfind(L"http://", 0) != 0;
}

bool ReadLocalFile(const std::wstring& path, uint64_t max_bytes, std::string& out, bool* missing) {
    std::error_code ec;
    if (!fs::is_regular_file(path, ec)) {
        if (missing) *missing = true;
        return false;
    }
    const uint64_t size = fs::file_size(path, ec);
    if (ec || size > max_bytes) return false;
    std::ifstream in(fs::path(path), std::ios::binary);
    out.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    return static_cast<bool>(in) || in.eof();
}

int Report(const std::string& why, bool missing = false) {
    std::printf("ok=0\n%serror=%s\n", missing ? "missing=1\n" : "", OneLine(why).c_str());
    std::fflush(stdout);
    return 1;
}

std::wstring EnvValue(const wchar_t* name) {
    wchar_t     buf[1024];
    const DWORD n = GetEnvironmentVariableW(name, buf, ARRAYSIZE(buf));
    return n > 0 && n < ARRAYSIZE(buf) ? std::wstring(buf, n) : std::wstring();
}

// OMBRA_ADDON_GITHUB: a local folder standing in for GitHub (tests).
std::wstring GithubStandIn() {
    return EnvValue(L"OMBRA_ADDON_GITHUB");
}

// Whether a local path may stand where a URL would: only while a local catalog or the GitHub
// stand-in is configured (tests); otherwise every source is https.
bool LocalSourcesAllowed() {
    return IsLocalSource(AddonCatalogSource()) || !GithubStandIn().empty();
}

// Writes `body` to `path` through a temporary file, so a reader sees the old copy or the new one.
bool SaveWhole(const std::wstring& path, const std::string& body) {
    const std::wstring tmp = path + L"." + std::to_wstring(GetCurrentProcessId()) + L".tmp";
    if (!EnsureParentDir(tmp)) return false;
    {
        std::ofstream out(fs::path(tmp), std::ios::binary | std::ios::trunc);
        out.write(body.data(), static_cast<std::streamsize>(body.size()));
        if (!out) {
            out.close();
            DeleteFileW(tmp.c_str());
            return false;
        }
    }
    if (!MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        DeleteFileW(tmp.c_str());
        return false;
    }
    return true;
}

// A catalog-format file from `source` into `dest`, kept only when it parses, so a broken publish
// leaves the last good copy. `what` names it in errors ("the add-on catalog", "the list").
int FetchCatalogInto(const std::wstring& source, const std::wstring& dest, const std::string& what,
                     const std::string& missing_text) {
    if (dest.empty()) return Report("no data folder");
    std::string body, error;
    if (IsLocalSource(source)) {
        bool missing = false;
        if (!LocalSourcesAllowed()) return Report(what + " isn't an https address");
        if (!ReadLocalFile(source, kAddonCatalogMaxBytes, body, &missing))
            return missing ? Report(missing_text, true) : Report("couldn't read " + what);
    } else {
        uint32_t status = 0;
        if (!HttpGet(source, L"application/json", kAddonCatalogMaxBytes,
                     [&](const char* p, size_t n) { body.append(p, n); return true; }, &error, &status)) {
            // The catalog's repo answers 404 until it is public.
            if (status == 404) return Report(missing_text, true);
            if (status == 0) return Report("couldn't reach " + what + " (offline?): " + error);
            return Report("couldn't fetch " + what + ": " + error);
        }
    }
    if (!ParseAddonCatalog(body, error)) return Report(what + " isn't an add-on list: " + error);
    if (!SaveWhole(dest, body)) return Report("couldn't save " + what);
    std::printf("ok=1\n");
    std::fflush(stdout);
    return 0;
}

int FetchCatalogChild() {
    return FetchCatalogInto(AddonCatalogSource(), AddonCatalogCachePath(), "the add-on catalog",
                            "no add-ons are published yet");
}

int FetchListChild(const std::wstring& url, const std::wstring& file) {
    if (!fs::path(file).is_absolute()) return Report("usage: addon-fetch list <url> <file>");
    return FetchCatalogInto(url, file, "the list", "nothing is at that address: check the link");
}

// The zip in `zip` unpacked into `folder` (created; must not exist).
bool UnpackInto(const std::string& zip, const std::wstring& folder, std::string& error) {
    if (!EnsureParentDir(folder) || !CreateDirectoryW(folder.c_str(), nullptr)) {
        error = "couldn't make room for the add-on";
        return false;
    }
    if (!UnpackZip(zip, folder, ZipLimits{}, &error)) {
        std::error_code ec;
        fs::remove_all(folder, ec);
        return false;
    }
    return true;
}

// `url` (https, or a local path where LocalSourcesAllowed) into `out`, at most `max_bytes`. `what`
// names it in errors.
bool Download(const std::string& url, uint64_t max_bytes, std::string& out, std::string& error,
              const char* what = "the add-on") {
    std::wstring wide = WideFromUtf8(url);
    // The GitHub stand-in serves a release asset from <owner>\<repo>\<file name>.
    if (const std::wstring stand_in = GithubStandIn(); !stand_in.empty())
        if (const std::optional<AddonRepo> repo = AddonRepoOfAssetUrl(url))
            wide = stand_in + L"\\" + WideFromUtf8(repo->owner) + L"\\" + WideFromUtf8(repo->name) + L"\\" +
                   WideFromUtf8(url.substr(url.rfind('/') + 1));
    if (IsLocalSource(wide)) {
        if (LocalSourcesAllowed() && ReadLocalFile(wide, max_bytes, out, nullptr)) return true;
        error = std::string("couldn't read ") + what;
        return false;
    }
    if (HttpGet(wide, L"application/octet-stream", max_bytes,
                [&](const char* p, size_t n) { out.append(p, n); return true; }, &error, nullptr))
        return true;
    error = std::string("couldn't download ") + what + ": " + error;
    return false;
}

// GitHub's answer for `repo`'s `what` ("" for the repo itself, "/releases/latest"), or the stand-in's
// <owner>\<repo>.json for the latter. *status: the HTTP status (200, 404, ...), 0 when offline.
bool GithubGet(const AddonRepo& repo, const char* what, std::string& body, uint32_t& status, std::string& error) {
    status                     = 0;
    const std::wstring stand_in = GithubStandIn();
    if (!stand_in.empty()) {
        const std::wstring dir = stand_in + L"\\" + WideFromUtf8(repo.owner);
        bool               missing = false;
        if (*what == 0) {
            status = fs::is_directory(dir) ? 200 : 404;
            return status == 200;
        }
        const bool ok = ReadLocalFile(dir + L"\\" + WideFromUtf8(repo.name) + L".json", 1u << 20, body, &missing);
        status        = ok ? 200 : missing ? 404 : 500;
        if (!ok) error = "HTTP " + std::to_string(status);
        return ok;
    }
    const std::wstring url = L"https://api.github.com/repos/" + WideFromUtf8(repo.owner) + L"/" +
                             WideFromUtf8(repo.name) + WideFromUtf8(what);
    return HttpGet(url, L"application/vnd.github+json", 1u << 20,
                   [&](const char* p, size_t n) { body.append(p, n); return true; }, &error, &status);
}

// `repo`'s latest release (GitHub's: neither a draft nor a pre-release), or nullopt with an error
// that names the cause. *missing: GitHub has no such repo, or none it shows.
std::optional<ReleaseInfo> LatestRelease(const AddonRepo& repo, std::string& error, bool* missing = nullptr) {
    const std::string where = AddonRepoLinkText(repo);
    std::string       body, why;
    uint32_t          status = 0;
    if (!GithubGet(repo, "/releases/latest", body, status, why)) {
        if (status == 404) {
            // The same answer for "no such repo", "private" and "no release": ask which.
            std::string repo_body, ignored;
            uint32_t    repo_status = 0;
            GithubGet(repo, "", repo_body, repo_status, ignored);
            if (repo_status == 200) {
                error = where + " has no release yet (drafts and pre-releases don't count)";
            } else {
                error = where + " can't be found: check the link (a private repo can't be read)";
                if (missing) *missing = true;
            }
        } else if (status == 403 || status == 429) {
            // Unauthenticated: 60 requests an hour per address, shared with Ombra's update check.
            error = "GitHub allows 60 lookups an hour from one address and they're used up; try again later";
        } else if (status == 0) {
            error = "couldn't reach GitHub (offline?): " + why;
        } else {
            error = "GitHub didn't answer for " + where + ": " + why;
        }
        return std::nullopt;
    }
    std::optional<ReleaseInfo> release = ParseReleaseJson(body, &why);
    if (!release) error = where + "'s latest release can't be read: " + why;
    return release;
}

int FetchLinkChild(const std::string& owner, const std::string& name, const std::string& id_arg,
                   const std::wstring& folder) {
    const std::optional<AddonRepo> repo = ParseAddonRepoLink("github.com/" + owner + "/" + name);
    const std::string              id   = id_arg == "-" ? std::string() : id_arg;
    if (!repo || (!id.empty() && !ValidAddonId(id)) || !fs::path(folder).is_absolute())
        return Report("usage: addon-fetch link <owner> <repo> <id|-> <folder>");
    std::string                      error;
    const std::optional<ReleaseInfo> release = LatestRelease(*repo, error);
    if (!release) return Report(error);
    const ReleaseAsset* asset = PickAddonReleaseZip(*release, *repo, id, error);
    if (!asset) return Report(error);
    if (asset->size > kAddonPackageMaxBytes)
        return Report("its zip is over " + std::to_string(kAddonPackageMaxBytes >> 20) + " MB");
    std::string zip;
    if (!Download(asset->url, kAddonPackageMaxBytes, zip, error)) return Report(error);
    // GitHub's digest proves the download is what the release holds. An asset older than GitHub's
    // digests has none: the zip is hashed here instead, and the install pins its entry either way.
    const std::string sha256 = Sha256Hex(zip);
    if ((asset->size && zip.size() != asset->size) || (!asset->sha256.empty() && sha256 != asset->sha256))
        return Report("the download doesn't match what GitHub lists for it");
    if (!UnpackInto(zip, folder, error)) return Report(error);
    std::printf("ok=1\ntag=%s\nurl=%s\nsha256=%s\nasset=%s\n", OneLine(release->tag).c_str(),
                OneLine(asset->url).c_str(), sha256.c_str(), std::to_string(asset->id).c_str());
    std::fflush(stdout);
    return 0;
}

int FetchLatestChild(int argc, wchar_t** argv) {
    for (int i = 3; i < argc; ++i) {
        const std::string               text = NarrowUtf8(argv[i]);
        const std::optional<AddonRepo>  repo = ParseAddonRepoLink("github.com/" + text);
        if (!repo) continue;
        std::string                      error;
        const std::optional<ReleaseInfo> release = LatestRelease(*repo, error);
        if (release) {
            std::printf("latest=%s/%s %s\n", repo->owner.c_str(), repo->name.c_str(), OneLine(release->tag).c_str());
            for (const ReleaseAsset& a : release->assets) {  // of the "latest" above
                std::printf("asset=%s\n", std::to_string(a.id).c_str());
                if (!a.sha256.empty()) std::printf("asset=%s\n", a.sha256.c_str());
            }
        } else if (error.find("60 lookups") != std::string::npos) {
            break;  // the rest would be refused too
        }
    }
    std::printf("ok=1\n");
    std::fflush(stdout);
    return 0;
}

int FetchPackageChild(const std::wstring& url, const std::string& want_sha256, const std::wstring& size_text,
                      const std::wstring& folder) {
    const std::string sha256 = Sha256Text(want_sha256);
    wchar_t*          end    = nullptr;
    const uint64_t    size   = std::wcstoull(size_text.c_str(), &end, 10);
    if (sha256.empty() || !end || *end || size == 0 || size > kAddonPackageMaxBytes || !fs::path(folder).is_absolute())
        return Report("usage: addon-fetch package <url> <sha256> <size> <folder>");
    std::string zip, error;
    zip.reserve(static_cast<size_t>(size));
    // A local catalog (tests) may name local zips; the official one names https only.
    if (!Download(NarrowUtf8(url), size, zip, error)) return Report(error);
    if (zip.size() != size || Sha256Hex(zip) != sha256) return Report("the download doesn't match the catalog's checksum");
    if (!UnpackInto(zip, folder, error)) return Report(error);
    std::printf("ok=1\n");
    std::fflush(stdout);
    return 0;
}

std::wstring AddonCatalogIconDir() {
    return Instance().data_dir + L"\\addon-icons";
}

int FetchIconsChild() {
    const std::optional<AddonCatalog> catalog = LoadCachedAddonCatalog(nullptr);
    if (!catalog) return Report("no catalog to fetch pictures for");
    std::set<std::string>  seen;
    std::set<std::wstring> named;
    for (const AddonCatalogEntry& listed : catalog->entries) {
        if (const fs::path path = AddonCatalogIconPath(listed); !path.empty()) named.insert(path.filename().wstring());
        if (!seen.insert(listed.id).second) continue;
        const AddonCatalogEntry& e    = *BrowseAddonEntry(*catalog, listed.id).entry;
        const std::wstring       path = AddonCatalogIconPath(e);
        std::error_code          ec;
        if (path.empty() || fs::exists(path, ec)) continue;
        std::string png, error;
        if (Download(e.icon_url, kAddonIconMaxBytes, png, error, "the picture")) {
            if (Sha256Hex(png) != e.icon_sha256) error = "the picture doesn't match the catalog's checksum";
            else if (CheckAddonIcon(png.substr(0, kAddonIconHeadBytes), png.size(), error) && !SaveWhole(path, png))
                error = "couldn't save the picture";
        }
        if (!error.empty()) std::printf("failed=%s: %s\n", e.id.c_str(), OneLine(error).c_str());
    }
    std::error_code       ec;
    std::vector<fs::path> old;
    for (const fs::directory_entry& f : fs::directory_iterator(AddonCatalogIconDir(), ec))
        if (f.path().extension() == L".png" && !named.contains(f.path().filename().wstring())) old.push_back(f.path());
    for (const fs::path& path : old) DeleteFileW(path.c_str());
    std::printf("ok=1\n");
    std::fflush(stdout);
    return 0;
}

AddonFetchResult ParseFetchOutput(const std::string& out, const std::string& run_error) {
    AddonFetchResult r;
    std::istringstream in(out);
    std::string        line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string key = line.substr(0, eq), value = line.substr(eq + 1);
        if (key == "ok") r.ok = value == "1";
        else if (key == "missing") r.missing = value == "1";
        else if (key == "error") r.error = value;
        else r.values.emplace_back(key, value);
    }
    if (!r.ok && r.error.empty()) r.error = run_error.empty() ? "the download ended without an answer" : run_error;
    return r;
}

std::string RandomHex() {
    uint8_t bytes[8];
    if (!BCRYPT_SUCCESS(BCryptGenRandom(nullptr, bytes, sizeof(bytes), BCRYPT_USE_SYSTEM_PREFERRED_RNG))) return {};
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    for (const uint8_t b : bytes) {
        out += kHex[b >> 4];
        out += kHex[b & 15];
    }
    return out;
}

}  // namespace

std::optional<int64_t> ParseUtcTimestamp(const std::string& text) {
    // YYYY-MM-DDTHH:MM:SSZ
    if (text.size() != 20 || text[4] != '-' || text[7] != '-' || text[10] != 'T' || text[13] != ':' ||
        text[16] != ':' || text[19] != 'Z')
        return std::nullopt;
    const auto num = [&](size_t at, size_t n) -> int {
        int v = 0;
        for (size_t i = at; i < at + n; ++i) {
            if (text[i] < '0' || text[i] > '9') return -1;
            v = v * 10 + (text[i] - '0');
        }
        return v;
    };
    const int y = num(0, 4), mo = num(5, 2), d = num(8, 2), h = num(11, 2), mi = num(14, 2), s = num(17, 2);
    if (y < 1970 || mo < 1 || mo > 12 || d < 1 || h < 0 || h > 23 || mi < 0 || mi > 59 || s < 0 || s > 59)
        return std::nullopt;
    static constexpr int kDays[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    const bool leap = (y % 4 == 0 && y % 100 != 0) || y % 400 == 0;
    if (d > kDays[mo - 1] + (mo == 2 && leap ? 1 : 0)) return std::nullopt;
    return DaysFromCivil(y, static_cast<unsigned>(mo), static_cast<unsigned>(d)) * 86400 + h * 3600 + mi * 60 + s;
}

std::optional<AddonCatalog> ParseAddonCatalog(const std::string& text, std::string& error) {
    JsonValue root;
    try {
        root = ParseJson(text);
    } catch (const std::string& e) {
        error = "it isn't JSON (" + e + ")";
        return std::nullopt;
    }
    if (root.type != JsonValue::Type::Object) {
        error = "it isn't a catalog";
        return std::nullopt;
    }
    const auto format = WholeNumber(root.Find("catalog"), 0, 1000000);
    if (!format) {
        error = "it isn't a catalog";
        return std::nullopt;
    }
    if (*format != 1) {
        error = "it needs a newer Ombra";
        return std::nullopt;
    }
    const JsonValue* list = Member(root, "addons", JsonValue::Type::Array);
    if (!list) {
        error = "it has no \"addons\" list";
        return std::nullopt;
    }
    AddonCatalog catalog;
    // A shared list's own name and author; bad text is left out, not the list.
    if (!ShownText(root, "name", kAppNameMaxBytes, catalog.name)) catalog.name.clear();
    if (!ShownText(root, "author", kAppNameMaxBytes, catalog.author)) catalog.author.clear();
    for (size_t i = 0; i < list->arr.size(); ++i) {
        const JsonValue& v    = list->arr[i];
        const JsonValue* type = v.type == JsonValue::Type::Object ? v.Find("type") : nullptr;
        // Kinds a newer Ombra reads (a skin) are for it alone.
        if (type && (type->type != JsonValue::Type::String || type->str != "addon")) continue;
        std::string why;
        if (std::optional<AddonCatalogEntry> e = ParseEntry(v, why)) {
            const bool twice = std::any_of(catalog.entries.begin(), catalog.entries.end(), [&](const AddonCatalogEntry& o) {
                return o.id == e->id && o.version == e->version;
            });
            if (twice) catalog.warnings.push_back(e->id + " " + AddonVersionText(e->version) + " is listed twice; the first is kept");
            else catalog.entries.push_back(std::move(*e));
        } else {
            catalog.warnings.push_back("entry " + std::to_string(i + 1) + " " + why + "; left out");
        }
    }
    return catalog;
}

const AddonCatalogEntry* NewestAddonEntry(const AddonCatalog& catalog, const std::string& id, const AddonPlatform& platform) {
    const AddonCatalogEntry* best = nullptr;
    for (const AddonCatalogEntry& e : catalog.entries)
        if (e.id == id && (!best || e.version > best->version) && !AddonOutdated(e.api, platform) &&
            AddonTooNew(e.api, e.min_ombra, platform).empty())
            best = &e;
    return best;
}

AddonBrowseEntry BrowseAddonEntry(const AddonCatalog& catalog, const std::string& id, const AddonPlatform& platform) {
    if (const AddonCatalogEntry* runs = NewestAddonEntry(catalog, id, platform)) return {runs, AddonFit::kRuns};
    const AddonCatalogEntry* too_new  = nullptr;
    const AddonCatalogEntry* outdated = nullptr;
    // One naming the Ombra it needs is first: its row can say which to get. An Ombra this one already
    // reaches says nothing; the API decides then.
    const auto sooner = [&](const AddonCatalogEntry& a, const AddonCatalogEntry& b) {
        const bool a_names = !AddonNeedsOmbra(a.min_ombra, platform).empty();
        const bool b_names = !AddonNeedsOmbra(b.min_ombra, platform).empty();
        if (a_names != b_names) return a_names;
        if (a_names && *a.min_ombra != *b.min_ombra) return *a.min_ombra < *b.min_ombra;
        return std::tie(a.api, b.version) < std::tie(b.api, a.version);
    };
    for (const AddonCatalogEntry& e : catalog.entries) {
        if (e.id != id) continue;
        if (AddonOutdated(e.api, platform)) {
            if (!outdated || e.version > outdated->version) outdated = &e;
        } else if (!too_new || sooner(e, *too_new)) {
            too_new = &e;
        }
    }
    if (too_new) return {too_new, AddonFit::kTooNew};
    return {outdated, AddonFit::kOutdated};
}

AddonCatalogText LocalizedCatalogText(const AddonCatalogEntry& entry, const std::string& language) {
    AddonCatalogText out{entry.name, entry.description};
    auto found = entry.l10n.find(language);
    if (found == entry.l10n.end()) found = entry.l10n.find(language.substr(0, language.find('-')));
    if (found == entry.l10n.end()) return out;
    if (!found->second.name.empty()) out.name = found->second.name;
    if (!found->second.description.empty()) out.description = found->second.description;
    return out;
}

std::wstring AddonPackageFolder(const std::wstring& dir, std::string& error) {
    std::error_code ec;
    if (fs::is_regular_file(dir + L"\\addon.json", ec)) return dir;
    std::vector<fs::directory_entry> items;
    for (const fs::directory_entry& item : fs::directory_iterator(dir, ec))
        if (item.path().filename() != L"__MACOSX") items.push_back(item);  // macOS's Archive Utility adds it
    if (!ec && items.size() == 1 && items[0].is_directory(ec) &&
        fs::is_regular_file(items[0].path() / L"addon.json", ec))
        return items[0].path().wstring();
    error = "the zip has no addon.json at its root or in its one folder";
    return {};
}

int RunAddonFetchChild(int argc, wchar_t** argv) {
    const std::wstring what = argc > 2 ? argv[2] : L"";
    if (what == L"catalog" && argc == 3) return FetchCatalogChild();
    if (what == L"icons" && argc == 3) return FetchIconsChild();
    if (what == L"package" && argc == 7) return FetchPackageChild(argv[3], NarrowUtf8(argv[4]), argv[5], argv[6]);
    if (what == L"list" && argc == 5) return FetchListChild(argv[3], argv[4]);
    if (what == L"link" && argc == 7) return FetchLinkChild(NarrowUtf8(argv[3]), NarrowUtf8(argv[4]), NarrowUtf8(argv[5]), argv[6]);
    if (what == L"latest" && argc > 3) return FetchLatestChild(argc, argv);
    return Report("usage: addon-fetch catalog | icons | list <url> <file> | package <url> <sha256> <size> <folder> | "
                  "link <owner> <repo> <id|-> <folder> | latest <owner/repo>...");
}

std::optional<AddonRepo> ParseAddonRepoLink(const std::string& link) {
    std::string s = link;
    for (const char* prefix : {"https://", "http://"})
        if (s.size() >= strlen(prefix) && _strnicmp(s.c_str(), prefix, strlen(prefix)) == 0) s.erase(0, strlen(prefix));
    if (s.size() >= 4 && _strnicmp(s.c_str(), "www.", 4) == 0) s.erase(0, 4);
    if (s.size() < 11 || _strnicmp(s.c_str(), "github.com/", 11) != 0) return std::nullopt;
    s.erase(0, 11);
    s = s.substr(0, s.find_first_of("?#"));
    const size_t slash = s.find('/');
    if (slash == std::string::npos) return std::nullopt;
    AddonRepo repo{s.substr(0, slash), s.substr(slash + 1)};
    repo.name = repo.name.substr(0, repo.name.find('/'));
    if (repo.name.size() > 4 && _stricmp(repo.name.c_str() + repo.name.size() - 4, ".git") == 0)
        repo.name.resize(repo.name.size() - 4);
    // GitHub's own limits: owners 39 characters, repos 100.
    const auto valid = [](const std::string& part, size_t max) {
        if (part.empty() || part.size() > max || part == "." || part == "..") return false;
        for (const char c : part)
            if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_' ||
                  c == '.'))
                return false;
        return true;
    };
    if (!valid(repo.owner, 39) || !valid(repo.name, 100)) return std::nullopt;
    return repo;
}

std::string AddonRepoLinkText(const AddonRepo& repo) {
    return "github.com/" + repo.owner + "/" + repo.name;
}

std::optional<AddonRepo> AddonRepoOfAssetUrl(const std::string& url) {
    constexpr const char* kPrefix = "https://github.com/";
    if (url.rfind(kPrefix, 0) != 0) return std::nullopt;
    const size_t owner_end = url.find('/', strlen(kPrefix));
    const size_t repo_end  = owner_end == std::string::npos ? owner_end : url.find('/', owner_end + 1);
    if (repo_end == std::string::npos || url.compare(repo_end, 19, "/releases/download/") != 0) return std::nullopt;
    return ParseAddonRepoLink(url.substr(0, repo_end));
}

const ReleaseAsset* PickAddonReleaseZip(const ReleaseInfo& release, const AddonRepo& repo, const std::string& id,
                                        std::string& error) {
    const auto lower = [](std::string s) {
        for (char& c : s) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
        return s;
    };
    std::vector<const ReleaseAsset*> zips, named;
    for (const ReleaseAsset& a : release.assets) {
        const std::string name = lower(a.name);
        if (name.size() <= 4 || !name.ends_with(".zip")) continue;
        zips.push_back(&a);
        if (name.rfind(lower(repo.name), 0) == 0 || (!id.empty() && name.rfind(id, 0) == 0)) named.push_back(&a);
    }
    if (zips.size() == 1) return zips[0];
    if (named.size() == 1) return named[0];
    const std::string where = AddonRepoLinkText(repo) + "'s release " + release.tag;
    error = zips.empty() ? where + " has no add-on zip"
                         : where + " has several zips, and not just one is named after the repo or the add-on";
    return nullptr;
}

bool IsAddonListLink(const std::string& link) {
    const std::string path = link.substr(0, link.find_first_of("?#"));
    return path.size() > 5 && _stricmp(path.c_str() + path.size() - 5, ".json") == 0;
}

std::wstring AddonCatalogSource() {
    const std::wstring env = EnvValue(L"OMBRA_ADDON_CATALOG");
    return env.empty() ? std::wstring(kDefaultAddonCatalog) : env;
}

bool AddonCatalogAllowed() {
    if (!EnvValue(L"OMBRA_ADDON_CATALOG").empty() || !GithubStandIn().empty()) return true;
    return !Instance().isolated && FirstRunDone();
}

std::wstring AddonCatalogCachePath() {
    const std::wstring& data = Instance().data_dir;
    return data.empty() ? std::wstring() : data + L"\\addon-catalog.json";
}

std::wstring AddonCatalogIconPath(const AddonCatalogEntry& entry) {
    if (Instance().data_dir.empty() || entry.icon_sha256.empty()) return {};
    return AddonCatalogIconDir() + L"\\" + WideFromUtf8(entry.icon_sha256) + L".png";
}

std::optional<AddonCatalog> LoadCachedAddonCatalog(int64_t* fetched_unix) {
    const std::wstring path = AddonCatalogCachePath();
    std::string        text, error;
    if (path.empty() || !ReadLocalFile(path, kAddonCatalogMaxBytes, text, nullptr)) return std::nullopt;
    std::optional<AddonCatalog> catalog = ParseAddonCatalog(text, error);
    if (!catalog) {
        Log::Warn("addons: catalog: the saved copy is unreadable (%s)", error.c_str());
        return std::nullopt;
    }
    if (fetched_unix) {
        std::error_code ec;
        const auto      written = fs::last_write_time(path, ec);
        *fetched_unix           = ec ? 0
                                     : std::chrono::duration_cast<std::chrono::seconds>(
                                 std::chrono::clock_cast<std::chrono::system_clock>(written).time_since_epoch())
                                 .count();
    }
    return catalog;
}

AddonFetchResult FetchAddonCatalog(const StopEvent& stop) {
    std::string       error;
    const std::string out = RunOmbraChild(L"addon-fetch catalog", stop.Native(), kCatalogTimeoutMs, &error);
    return ParseFetchOutput(out, error);
}

AddonFetchResult FetchAddonPackage(const AddonCatalogEntry& entry, const std::wstring& folder, const StopEvent& stop) {
    // ParseAddonCatalog keeps quotes and spaces out of the URL; a Windows path holds no quote.
    const std::wstring args = L"addon-fetch package \"" + WideFromUtf8(entry.url) + L"\" " + WideFromUtf8(entry.sha256) +
                              L" " + std::to_wstring(entry.size) + L" \"" + folder + L"\"";
    std::string       error;
    const std::string out = RunOmbraChild(args, stop.Native(), kPackageTimeoutMs, &error);
    return ParseFetchOutput(out, error);
}

// ---- AddonCatalogService ----

StopEvent* AddonCatalogService::Begin() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopped_) return nullptr;
    auto stop = std::make_unique<StopEvent>();
    if (!stop->Valid()) {
        Log::Warn("addons: catalog: can't create an event (%lu)", GetLastError());
        return nullptr;
    }
    stops_.push_back(std::move(stop));
    return stops_.back().get();
}

void AddonCatalogService::End(const StopEvent* stop) {
    std::lock_guard<std::mutex> lock(mutex_);
    std::erase_if(stops_, [&](const auto& s) { return s.get() == stop; });
}

void AddonCatalogService::Cancel() {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& stop : stops_) stop->Set();
}

void AddonCatalogService::Stop() {
    std::lock_guard<std::mutex> lock(mutex_);
    stopped_ = true;
    for (const auto& stop : stops_) stop->Set();
}

AddonCatalogService::~AddonCatalogService() {
    Stop();
    std::lock_guard<std::mutex> lock(releases_thread_mutex_);
    if (releases_thread_.joinable()) releases_thread_.join();
}

AddonCatalogService::Listing AddonCatalogService::List(bool refresh) {
    Listing out;
    out.fetch.ok = true;
    if (refresh) {
        if (!AddonCatalogAllowed()) {
            out.fetch = {false, false, "this Ombra doesn't fetch add-ons until its setup is done", {}};
        } else if (const StopEvent* stop = Begin()) {
            {
                std::lock_guard<std::mutex> lock(refresh_mutex_);
                out.fetch = FetchAddonCatalog(*stop);
                RefreshLists(*stop);
            }
            End(stop);
            CheckLinkReleasesInBackground(60 * 60);  // `newer` is for the Add-ons tab, not this reply
        } else {
            out.fetch = {false, false, "stopped", {}};
        }
        if (!out.fetch.ok && !out.fetch.missing) Log::Warn("addons: catalog: %s", out.fetch.error.c_str());
    }
    out.catalog = LoadCachedAddonCatalog(&out.fetched_unix);
    std::lock_guard<std::mutex> lock(lists_mutex_);
    out.lists = LoadAddonSharedLists();
    return out;
}

void AddonCatalogService::FetchIcons() {
    if (!AddonCatalogAllowed()) return;
    std::lock_guard<std::mutex> lock(icons_mutex_);
    const StopEvent* stop = Begin();
    if (!stop) return;
    std::string            error;
    const std::string      out = RunOmbraChild(L"addon-fetch icons", stop->Native(), kCatalogTimeoutMs, &error);
    const AddonFetchResult r   = ParseFetchOutput(out, error);
    End(stop);
    if (!r.ok) Log::Warn("addons: catalog: pictures: %s", r.error.c_str());
    for (const auto& [key, value] : r.values)
        if (key == "failed") Log::Warn("addons: catalog: %s", value.c_str());
}

std::optional<AddonInstallOffer> AddonCatalogService::Offer(const std::string& id, const std::string& version,
                                                            const std::string& list, std::string& error) {
    const std::optional<AddonVersion> want = ParseAddonVersion(version);
    std::optional<AddonCatalog>       catalog;
    std::string                       source;  // kept with the approval
    if (list.empty()) {
        catalog = LoadCachedAddonCatalog(nullptr);
        source  = NarrowUtf8(AddonCatalogSource());
    } else {
        std::lock_guard<std::mutex> lock(lists_mutex_);
        for (AddonSharedList& l : LoadAddonSharedLists())
            if (l.id == list) {
                catalog = std::move(l.catalog);
                source  = l.url;
            }
    }
    const AddonCatalogEntry* entry = nullptr;
    if (catalog && want)
        for (const AddonCatalogEntry& e : catalog->entries)
            if (e.id == id && e.version == *want) entry = &e;
    if (!entry) {
        error = list.empty() ? "the catalog no longer lists that add-on: refresh it"
                             : "that list no longer has that add-on: refresh it";
        return std::nullopt;
    }
    if (std::string why = AddonTooNew(entry->api, entry->min_ombra); !why.empty()) {
        error = std::move(why);
        return std::nullopt;
    }
    if (AddonOutdated(entry->api)) {
        error = kAddonOutdatedError;
        return std::nullopt;
    }
    if (!AddonCatalogAllowed()) {
        error = "this Ombra doesn't fetch add-ons until its setup is done";
        return std::nullopt;
    }
    // Not downloaded to be refused: OfferInstall checks again on the copy.
    for (const InstalledAddon& a : host_.Installed()) {
        if (a.manifest.id == id && a.bundled) {
            error = kAddonBundledError;
            return std::nullopt;
        }
        if (a.manifest.id != id || a.manifest.version < entry->version) continue;
        if (!AddonTooNew(a.manifest.api, a.manifest.min_ombra, host_.Platform()).empty()) continue;  // as OfferInstall
        error = a.manifest.version == entry->version
                    ? "version " + version + " is already installed"
                    : "a newer version (" + AddonVersionText(a.manifest.version) + ") is installed";
        return std::nullopt;
    }
    const std::wstring staging = AddonStagingRoot();
    const std::string  token   = RandomHex();
    if (staging.empty() || token.empty()) {
        error = "couldn't make room for the add-on";
        return std::nullopt;
    }
    const std::wstring download = staging + L"\\download-" + WideFromUtf8(token);
    const StopEvent*   stop     = Begin();
    if (!stop) {
        error = "stopped";
        return std::nullopt;
    }
    Log::Info("addons: catalog: downloading %s %s", id.c_str(), version.c_str());
    const AddonFetchResult fetched = FetchAddonPackage(*entry, download, *stop);
    End(stop);
    std::optional<AddonInstallOffer> offer;
    if (!fetched.ok) {
        error = fetched.error;
    } else if (const std::wstring folder = AddonPackageFolder(download, error); !folder.empty()) {
        // The copy OfferInstall stages is what installs; the download goes either way.
        // From a list, the add-on still belongs to its own repo: its
        // updates come from there, not from whoever keeps the list.
        const std::optional<AddonRepo> repo = list.empty() ? std::nullopt : AddonRepoOfAssetUrl(entry->url);
        offer = host_.OfferInstall(folder, error, source, repo ? AddonRepoLinkText(*repo) : std::string());
        if (offer && (offer->manifest.id != entry->id || offer->manifest.version != entry->version)) {
            error = "the download is " + offer->manifest.id + " " + AddonVersionText(offer->manifest.version) +
                    ", not what the " + (list.empty() ? "catalog" : "list") + " lists";
            host_.DropOffer(offer->token);
            offer.reset();
        }
    }
    std::error_code ec;
    fs::remove_all(download, ec);
    if (!offer) Log::Warn("addons: catalog: %s %s: %s", id.c_str(), version.c_str(), error.c_str());
    return offer;
}

// ---- Updates from the catalog ----

const char* AddonAutoUpdateRefusal(const AddonApproval& approval, bool updates_on, const AddonCatalogEntry& entry,
                                   int64_t now_unix) {
    if (approval.dev || approval.source != NarrowUtf8(AddonCatalogSource())) return "it isn't from the catalog";
    if (!updates_on) return "automatic updates are off";
    if (!approval.updates) return "its automatic updates are off";
    // A bad update would have the user's full rights; a crashed one's update is the user's to try.
    if (approval.access != AddonAccess::kConfined) return "it has full access";
    if (approval.disabled) return "it was turned off after crashing";
    if (entry.published_unix == 0) return "the catalog doesn't say when it was published";
    if (now_unix - entry.published_unix < kAddonAutoUpdateAgeS) return "it was published less than 3 days ago";
    return nullptr;
}

const char* AddonAutoUpdateOfferRefusal(const AddonInstallOffer& offer) {
    if (!offer.replaces) return "it isn't installed";
    if (offer.new_full_access || offer.manifest.access != AddonAccess::kConfined) return "it asks for full access";
    if (offer.new_scopes) return "it asks for more access";
    if (offer.new_games) return "it runs with more games";
    if (offer.new_on_save) return "it now runs for every saved clip";
    return nullptr;
}

AddonNewer AddonCatalogService::NewerInCatalog(const std::string& id, const AddonVersion& installed) {
    std::optional<AddonCatalog> catalog = LoadCachedAddonCatalog(nullptr);
    if (!catalog) return {};
    std::erase_if(catalog->entries, [&](const AddonCatalogEntry& e) { return e.id != id || e.version <= installed; });
    const auto [entry, fit] = BrowseAddonEntry(*catalog, id, host_.Platform());
    if (!entry || fit == AddonFit::kOutdated) return {};
    const std::string version = AddonVersionText(entry->version);
    if (fit == AddonFit::kRuns) return {version, {}, {}};
    return {{}, version, AddonNeedsOmbra(entry->min_ombra, host_.Platform())};
}

AddonCatalogService::UpdateCheck AddonCatalogService::CheckUpdates(bool updates_on) {
    UpdateCheck out;
    out.fetch.ok = true;
    const std::string source = NarrowUtf8(AddonCatalogSource());
    std::vector<AddonApproval> from_catalog;
    for (const AddonApproval& a : LoadAddonApprovals())
        if (a.Kind() == AddonKind::kInstalled && a.source == source) from_catalog.push_back(a);
    // Nothing is fetched without an add-on from the catalog (a user without add-ons never asks).
    if (from_catalog.empty() || !AddonCatalogAllowed()) return out;
    std::lock_guard<std::mutex> one_at_a_time(updates_mutex_);
    const StopEvent* stop = Begin();
    if (!stop) {
        out.fetch = {false, false, "stopped", {}};
        return out;
    }
    {
        std::lock_guard<std::mutex> lock(refresh_mutex_);
        out.fetch = FetchAddonCatalog(*stop);
    }
    End(stop);
    if (!out.fetch.ok) {
        Log::Warn("addons: updates: %s", out.fetch.error.c_str());
        return out;
    }
    const std::optional<AddonCatalog> catalog = LoadCachedAddonCatalog(nullptr);
    if (!catalog) return out;
    const int64_t now = static_cast<int64_t>(std::time(nullptr));
    for (const AddonApproval& approval : from_catalog) {
        std::optional<AddonVersion> installed;
        for (const InstalledAddon& a : host_.Installed())
            if (a.manifest.id == approval.id) installed = a.manifest.version;
        const AddonCatalogEntry* entry = NewestAddonEntry(*catalog, approval.id);
        if (!installed || !entry || !(*installed < entry->version)) continue;
        const std::string what = approval.id + " " + AddonVersionText(entry->version);
        if (const char* why = AddonAutoUpdateRefusal(approval, updates_on, *entry, now)) {
            Log::Info("addons: updates: %s waits for the user: %s", what.c_str(), why);
            continue;
        }
        const std::string seen = what + " " + entry->sha256;
        if (waits_for_user_.count(seen)) continue;  // logged when it was downloaded
        if (const auto f = failed_unix_.find(seen); f != failed_unix_.end() && now - f->second < 24 * 3600) continue;
        if (host_.Busy(approval.id)) {  // not downloaded to be refused: the next check tries again
            Log::Info("addons: updates: %s waits: it's running", what.c_str());
            continue;
        }
        std::string                            error, id;
        const std::optional<AddonInstallOffer> offer = Offer(approval.id, AddonVersionText(entry->version), {}, error);
        if (!offer) {  // Offer logged why
            failed_unix_[seen] = now;
            continue;
        }
        // No `hooks_games` in the manifest yet; once there, it waits for the user here too.
        if (const char* why = AddonAutoUpdateOfferRefusal(*offer)) {
            Log::Info("addons: updates: %s waits for the user: %s", what.c_str(), why);
            host_.DropOffer(offer->token);
            waits_for_user_.insert(seen);
            continue;
        }
        // The user may have turned its updates off or uninstalled it during the download.
        const std::vector<AddonApproval> now_approvals = LoadAddonApprovals();
        const auto current = std::find_if(
            now_approvals.begin(), now_approvals.end(),
            [&](const AddonApproval& a) { return a.id == approval.id && a.Kind() == AddonKind::kInstalled; });
        if (current == now_approvals.end() || AddonAutoUpdateRefusal(*current, updates_on, *entry, now)) {
            host_.DropOffer(offer->token);
            continue;
        }
        if (!host_.Install(offer->token, id, error)) {
            Log::Warn("addons: updates: %s: %s", what.c_str(), error.c_str());
            host_.DropOffer(offer->token);  // refused while it runs: the offer stays otherwise
            failed_unix_[seen] = now;
            continue;
        }
        Log::Info("addons: updates: installed %s by itself", what.c_str());
        out.installed.push_back(what);
    }
    return out;
}

// ---- Links and shared lists ----

namespace {

std::wstring SharedListsIndexPath() {
    const std::wstring& data = Instance().data_dir;
    return data.empty() ? std::wstring() : data + L"\\addon-lists.json";
}

std::wstring SharedListCopyPath(const std::string& id) {
    const std::wstring& data = Instance().data_dir;
    return data.empty() ? std::wstring() : data + L"\\addon-lists\\" + WideFromUtf8(id) + L".json";
}

std::wstring LinkReleasesPath() {
    const std::wstring& data = Instance().data_dir;
    return data.empty() ? std::wstring() : data + L"\\addon-link-releases.json";
}

std::optional<JsonValue> ReadJsonFile(const std::wstring& path) {
    std::string text;
    if (path.empty() || !ReadLocalFile(path, kAddonCatalogMaxBytes, text, nullptr)) return std::nullopt;
    try {
        return ParseJson(text);
    } catch (const std::string&) {
        return std::nullopt;
    }
}

// The index: [{id, url}] in the order added.
std::vector<std::pair<std::string, std::string>> LoadListIndex() {
    std::vector<std::pair<std::string, std::string>> out;
    const std::optional<JsonValue> root = ReadJsonFile(SharedListsIndexPath());
    const JsonValue* lists = root && root->type == JsonValue::Type::Object ? Member(*root, "lists", JsonValue::Type::Array) : nullptr;
    if (!lists) return out;
    for (const JsonValue& l : lists->arr) {
        const JsonValue* id  = l.type == JsonValue::Type::Object ? Member(l, "id", JsonValue::Type::String) : nullptr;
        const JsonValue* url = id ? Member(l, "url", JsonValue::Type::String) : nullptr;
        if (url && ValidAddonId(id->str) && ValidUrlText(url->str)) out.emplace_back(id->str, url->str);
    }
    return out;
}

bool SaveListIndex(const std::vector<std::pair<std::string, std::string>>& index) {
    JsonValue lists = JsonValue::MakeArray();
    for (const auto& [id, url] : index) {
        JsonValue l = JsonValue::MakeObject();
        l.Set("id", JsonValue::MakeStr(id));
        l.Set("url", JsonValue::MakeStr(url));
        lists.arr.push_back(std::move(l));
    }
    JsonValue root = JsonValue::MakeObject();
    root.Set("lists", std::move(lists));
    const std::wstring path = SharedListsIndexPath();
    return !path.empty() && SaveWhole(path, WriteJsonCompact(root));
}

// A list's id: the start of its URL's SHA-256, stable across engines and safe as a file name.
std::string SharedListId(const std::string& url) {
    return Sha256Hex(url).substr(0, 16);
}

AddonFetchResult FetchSharedList(const std::string& url, const std::string& id, const StopEvent& stop) {
    const std::wstring args = L"addon-fetch list \"" + WideFromUtf8(url) + L"\" \"" + SharedListCopyPath(id) + L"\"";
    std::string        error;
    const std::string  out = RunOmbraChild(args, stop.Native(), kCatalogTimeoutMs, &error);
    return ParseFetchOutput(out, error);
}

std::string Lowered(std::string s) {
    for (char& c : s) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    return s;
}

// The version a release's tag claims ("v1.2.0", "1.2.0").
std::optional<AddonVersion> ReleaseTagVersion(const std::string& tag) {
    return ParseAddonVersion(!tag.empty() && (tag[0] == 'v' || tag[0] == 'V') ? tag.substr(1) : tag);
}

// `link`'s entry in addon-link-releases.json's root, null when it has none.
const JsonValue* LinkReleaseEntry(const std::optional<JsonValue>& root, const std::string& link) {
    if (!root || root->type != JsonValue::Type::Object) return nullptr;
    return Member(*root, Lowered(link).c_str(), JsonValue::Type::Object);
}

}  // namespace

std::vector<AddonSharedList> LoadAddonSharedLists() {
    std::vector<AddonSharedList> out;
    for (const auto& [id, url] : LoadListIndex()) {
        AddonSharedList l{id, url, {}};
        std::string     text, error;
        if (ReadLocalFile(SharedListCopyPath(id), kAddonCatalogMaxBytes, text, nullptr)) {
            if (std::optional<AddonCatalog> c = ParseAddonCatalog(text, error)) l.catalog = std::move(*c);
            else Log::Warn("addons: list %s: the saved copy is unreadable (%s)", id.c_str(), error.c_str());
        }
        out.push_back(std::move(l));
    }
    return out;
}

void AddonCatalogService::RefreshLists(const StopEvent& stop) {
    std::vector<std::pair<std::string, std::string>> index;
    {
        std::lock_guard<std::mutex> lock(lists_mutex_);
        index = LoadListIndex();
    }
    for (const auto& [id, url] : index) {
        if (stop.IsSet()) return;
        const AddonFetchResult r = FetchSharedList(url, id, stop);
        if (!r.ok) Log::Warn("addons: list %s: %s", id.c_str(), r.error.c_str());
        // Removed while it was being fetched: the child wrote the copy back.
        std::lock_guard<std::mutex> lock(lists_mutex_);
        const auto now = LoadListIndex();
        if (std::none_of(now.begin(), now.end(), [&](const auto& l) { return l.first == id; }))
            DeleteFileW(SharedListCopyPath(id).c_str());
    }
}

std::optional<AddonCatalogService::LinkResult> AddonCatalogService::Link(const std::string& link, const std::string& update,
                                                                         std::string& error) {
    if (!AddonCatalogAllowed()) {
        error = "this Ombra doesn't fetch add-ons until its setup is done";
        return std::nullopt;
    }
    if (IsAddonListLink(link)) {
        if (!update.empty()) {
            error = "an add-on updates from its repo, not a list";
            return std::nullopt;
        }
        // https only, but for the tests' local stand-ins (the child checks again).
        if (link.rfind("https://", 0) != 0 && !(LocalSourcesAllowed() && IsLocalSource(WideFromUtf8(link)))) {
            error = "a list's address must start with https://";
            return std::nullopt;
        }
        if (!ValidUrlText(link)) {
            error = "that isn't a valid address";
            return std::nullopt;
        }
        const std::string id = SharedListId(link);
        {
            std::lock_guard<std::mutex> lock(lists_mutex_);
            const auto index = LoadListIndex();
            const bool known = std::any_of(index.begin(), index.end(), [&](const auto& l) { return l.first == id; });
            if (!known && index.size() >= kAddonSharedListsMax) {
                error = "there are already " + std::to_string(kAddonSharedListsMax) + " lists: remove one first";
                return std::nullopt;
            }
        }
        const StopEvent* stop = Begin();
        if (!stop) {
            error = "stopped";
            return std::nullopt;
        }
        const AddonFetchResult r = FetchSharedList(link, id, *stop);
        End(stop);
        if (!r.ok) {
            error = r.error;
            Log::Warn("addons: list %s: %s", id.c_str(), error.c_str());
            return std::nullopt;
        }
        std::lock_guard<std::mutex> lock(lists_mutex_);
        auto index = LoadListIndex();
        if (std::none_of(index.begin(), index.end(), [&](const auto& l) { return l.first == id; })) {
            index.emplace_back(id, link);
            if (!SaveListIndex(index)) {
                error = "couldn't keep the list";
                return std::nullopt;
            }
        }
        Log::Info("addons: list %s added", id.c_str());
        return LinkResult{};
    }

    const std::optional<AddonRepo> repo = ParseAddonRepoLink(link);
    if (!repo) {
        error = "that isn't a link to a GitHub repo or to a list's .json file";
        return std::nullopt;
    }
    const std::string where = AddonRepoLinkText(*repo);
    if (!update.empty()) {
        const AddonApproval* from = nullptr;
        const auto approvals = LoadAddonApprovals();
        for (const AddonApproval& a : approvals)
            if (a.id == update && a.Kind() == AddonKind::kInstalled) from = &a;
        if (!from) {
            error = update + " isn't installed";
            return std::nullopt;
        }
        if (Lowered(from->link) != Lowered(where)) {
            error = update + " didn't come from " + where;
            return std::nullopt;
        }
    }
    const std::wstring staging = AddonStagingRoot();
    const std::string  token   = RandomHex();
    if (staging.empty() || token.empty()) {
        error = "couldn't make room for the add-on";
        return std::nullopt;
    }
    const std::wstring download = staging + L"\\download-" + WideFromUtf8(token);
    const StopEvent*   stop     = Begin();
    if (!stop) {
        error = "stopped";
        return std::nullopt;
    }
    Log::Info("addons: link: looking at %s", where.c_str());
    // ParseAddonRepoLink kept quotes and spaces out of the names, and ValidAddonId out of the id.
    const std::wstring args = L"addon-fetch link " + WideFromUtf8(repo->owner) + L" " + WideFromUtf8(repo->name) + L" " +
                              WideFromUtf8(update.empty() ? std::string("-") : update) + L" \"" + download + L"\"";
    std::string            run_error;
    const AddonFetchResult fetched = ParseFetchOutput(RunOmbraChild(args, stop->Native(), kPackageTimeoutMs, &run_error), run_error);
    End(stop);
    LinkResult out;
    std::string asset, zip_sha256;
    for (const auto& [key, value] : fetched.values) {
        if (key == "tag") out.release = value;
        else if (key == "asset") asset = value;
        else if (key == "sha256") zip_sha256 = value;
    }
    if (!fetched.ok) {
        error = fetched.error;
    } else if (const std::wstring folder = AddonPackageFolder(download, error); !folder.empty()) {
        // What the zip holds, whatever its tag says: NewerRelease goes by it from now on.
        const std::optional<AddonHeader> held = ReadAddonHeader(folder);
        RememberReleases({{where, out.release, {}, held, asset, zip_sha256}});
        out.offer = host_.OfferInstall(folder, error, {}, where);
        // Only an update was promised a newer version; a pasted link's error already says what is installed.
        if (const auto tagged = ReleaseTagVersion(out.release); !out.offer && held && held->id == update && tagged) {
            for (const AddonListing& a : host_.List()) {
                const AddonVersion& have = a.manifest.version;
                if (a.dev || a.bundled || a.manifest.id != held->id || have >= *tagged || held->version > have) continue;
                Log::Info("addons: link: %s: release %s holds version %s, installed %s", where.c_str(),
                          out.release.c_str(), AddonVersionText(held->version).c_str(), AddonVersionText(have).c_str());
                // Short: it shows on one line of the add-on's row.
                error = "Can't update: the latest release contains version " + AddonVersionText(held->version) +
                        ", and you already have " + AddonVersionText(have) + ".";
            }
        }
        // Another add-on, whether it could install or not.
        if (held && !update.empty() && held->id != update) {
            error = where + "'s latest release is " + held->id + ", not " + update;
            if (out.offer) host_.DropOffer(out.offer->token);
            out.offer.reset();
        }
    }
    std::error_code ec;
    fs::remove_all(download, ec);
    if (!out.offer) {
        Log::Warn("addons: link: %s: %s", where.c_str(), error.c_str());
        return std::nullopt;
    }
    return out;
}

bool AddonCatalogService::RemoveList(const std::string& id, std::string& error) {
    std::lock_guard<std::mutex> lock(lists_mutex_);
    auto index = LoadListIndex();
    if (std::erase_if(index, [&](const auto& l) { return l.first == id; }) == 0) {
        error = "no such list";
        return false;
    }
    if (!SaveListIndex(index)) {
        error = "couldn't forget the list";
        return false;
    }
    DeleteFileW(SharedListCopyPath(id).c_str());
    Log::Info("addons: list %s removed", id.c_str());
    return true;
}

void AddonCatalogService::CheckLinkReleases(int64_t unless_within_s) {
    const int64_t now = static_cast<int64_t>(std::time(nullptr));
    if (unless_within_s > 0 && now - releases_checked_unix_.load() < unless_within_s) return;
    std::wstring          args = L"addon-fetch latest";
    bool                  any  = false;
    std::set<std::string> asked;  // one lookup per repo: they spend GitHub's 60 an hour
    for (const AddonApproval& a : LoadAddonApprovals()) {
        const std::optional<AddonRepo> repo =
            a.Kind() == AddonKind::kInstalled ? ParseAddonRepoLink(a.link) : std::nullopt;
        if (!repo) continue;
        const std::string name = repo->owner + "/" + repo->name;
        if (!asked.insert(Lowered(name)).second) continue;
        args += L" " + WideFromUtf8(name);
        any = true;
    }
    if (!any || !AddonCatalogAllowed()) return;  // nothing is asked of GitHub without a link add-on
    const StopEvent* stop = Begin();
    if (!stop) return;
    std::string            run_error;
    const AddonFetchResult r = ParseFetchOutput(RunOmbraChild(args, stop->Native(), kCatalogTimeoutMs, &run_error), run_error);
    End(stop);
    if (r.ok) releases_checked_unix_ = now;
    std::vector<LinkRelease> found;
    for (const auto& [key, value] : r.values) {
        const size_t space = value.find(' ');
        if (key == "latest" && space != std::string::npos)
            found.push_back({"github.com/" + value.substr(0, space), value.substr(space + 1), {}, {}, {}, {}});
        else if (key == "asset" && !found.empty())
            found.back().assets.push_back(value);
    }
    RememberReleases(found);
}

void AddonCatalogService::CheckLinkReleasesInBackground(int64_t unless_within_s) {
    const int64_t now = static_cast<int64_t>(std::time(nullptr));
    if (now - releases_checked_unix_.load() < unless_within_s) return;
    std::lock_guard<std::mutex> lock(releases_thread_mutex_);
    if (releases_running_.exchange(true)) return;
    if (releases_thread_.joinable()) releases_thread_.join();  // the last one, already done
    releases_thread_ = std::thread([this, unless_within_s] {
        CheckLinkReleases(unless_within_s);
        releases_running_ = false;
    });
}

// addon-link-releases.json: {"<lowercased link>": {"tag", "held": {"<add-on id>": {"version", "asset",
// "sha256", "api", "min_ombra"?}}}}, "held" being what that release's downloaded zips turned out to hold.
void AddonCatalogService::RememberReleases(const std::vector<LinkRelease>& releases) {
    if (releases.empty()) return;
    std::lock_guard<std::mutex> lock(releases_mutex_);
    std::optional<JsonValue> root = ReadJsonFile(LinkReleasesPath());
    if (!root || root->type != JsonValue::Type::Object) root = JsonValue::MakeObject();
    for (const LinkRelease& r : releases) {
        if (r.tag.empty()) continue;
        // "held" stays while the release does; a zip replaced under the same tag is unknown again.
        JsonValue        held = JsonValue::MakeObject();
        const JsonValue* old  = LinkReleaseEntry(root, r.link);
        const JsonValue* tag  = old ? Member(*old, "tag", JsonValue::Type::String) : nullptr;
        if (const JsonValue* had = tag && tag->str == r.tag ? Member(*old, "held", JsonValue::Type::Object) : nullptr) {
            for (const auto& [id, h] : had->obj) {
                if (h.type != JsonValue::Type::Object) continue;
                const auto there = [&](const char* key) {
                    const JsonValue* v = Member(h, key, JsonValue::Type::String);
                    return v && std::find(r.assets.begin(), r.assets.end(), v->str) != r.assets.end();
                };
                // By the id, which an old upload without a digest has too, or by the digest: the same
                // zip uploaded again gets a new id.
                if (r.assets.empty() || there("asset") || there("sha256")) held.Set(id, h);
            }
        }
        if (r.held) {
            JsonValue h = JsonValue::MakeObject();
            h.Set("version", JsonValue::MakeStr(AddonVersionText(r.held->version)));
            h.Set("asset", JsonValue::MakeStr(r.held_asset));
            h.Set("sha256", JsonValue::MakeStr(r.held_sha256));
            h.Set("api", JsonValue::MakeNum(r.held->api));
            if (r.held->min_ombra) h.Set("min_ombra", JsonValue::MakeStr(AddonVersionText(*r.held->min_ombra)));
            held.Set(r.held->id, std::move(h));
        }
        JsonValue entry = JsonValue::MakeObject();
        entry.Set("tag", JsonValue::MakeStr(r.tag));
        entry.Set("held", std::move(held));
        root->Set(Lowered(r.link), std::move(entry));
    }
    const std::wstring path = LinkReleasesPath();
    if (path.empty() || !SaveWhole(path, WriteJsonCompact(*root))) Log::Warn("addons: link: couldn't keep the latest releases");
}

AddonNewer AddonCatalogService::NewerRelease(const std::string& link, const std::string& id, const AddonVersion& installed) {
    if (link.empty()) return {};
    std::lock_guard<std::mutex> lock(releases_mutex_);
    const std::optional<JsonValue> root  = ReadJsonFile(LinkReleasesPath());
    const JsonValue*               entry = LinkReleaseEntry(root, link);
    const JsonValue*               tag   = entry ? Member(*entry, "tag", JsonValue::Type::String) : nullptr;
    if (!tag) return {};
    const JsonValue* held    = Member(*entry, "held", JsonValue::Type::Object);
    const JsonValue* h       = held ? Member(*held, id.c_str(), JsonValue::Type::Object) : nullptr;
    const JsonValue* version = h ? Member(*h, "version", JsonValue::Type::String) : nullptr;
    const std::optional<AddonVersion> v = version ? ParseAddonVersion(version->str) : ReleaseTagVersion(tag->str);
    if (!v || *v <= installed) return {};
    // Judged at each look, not once at the download: the next Ombra may run it.
    if (const auto needs = h ? WholeNumber(h->Find("api"), 1, 1'000'000) : std::nullopt) {
        const int                         api       = static_cast<int>(*needs);
        const JsonValue*                  min_text  = Member(*h, "min_ombra", JsonValue::Type::String);
        const std::optional<AddonVersion> min_ombra = min_text ? ParseAddonVersion(min_text->str) : std::nullopt;
        if (AddonOutdated(api, host_.Platform())) return {};
        if (!AddonTooNew(api, min_ombra, host_.Platform()).empty())
            return {{}, AddonVersionText(*v), AddonNeedsOmbra(min_ombra, host_.Platform())};
    }
    return {AddonVersionText(*v), {}, {}};
}

}  // namespace ombra
