#include "ombra/addon_catalog.h"

#include "ombra/app_name.h"
#include "ombra/http.h"
#include "ombra/json.h"
#include "ombra/log.h"
#include "ombra/paths.h"
#include "ombra/update.h"
#include "ombra/util.h"
#include "ombra/zip_reader.h"

#include <bcrypt.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace ombra {

namespace {

namespace fs = std::filesystem;

constexpr size_t kDescriptionMaxBytes = 500;  // as the manifest's
constexpr size_t kUrlMaxChars         = 2048;
constexpr DWORD  kCatalogTimeoutMs    = 60 * 1000;
constexpr DWORD  kPackageTimeoutMs    = 10 * 60 * 1000;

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
    e.api                = static_cast<int>(*api);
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

int FetchCatalogChild() {
    const std::wstring source = AddonCatalogSource();
    const std::wstring cache  = AddonCatalogCachePath();
    if (cache.empty()) return Report("no data folder");
    std::string body, error;
    if (IsLocalSource(source)) {
        bool missing = false;
        if (!ReadLocalFile(source, kAddonCatalogMaxBytes, body, &missing))
            return missing ? Report("no add-ons are published yet", true) : Report("couldn't read the add-on catalog");
    } else {
        DWORD status = 0;
        if (!HttpGet(source, L"application/json", kAddonCatalogMaxBytes,
                     [&](const char* p, size_t n) { body.append(p, n); return true; }, &error, &status)) {
            // The catalog's repo answers 404 until it is public.
            if (status == 404) return Report("no add-ons are published yet", true);
            return Report("couldn't reach the add-on catalog: " + error);
        }
    }
    if (!ParseAddonCatalog(body, error)) return Report("the add-on catalog: " + error);
    // Kept only when it parses, so a broken publish leaves the last good copy.
    const std::wstring tmp = cache + L"." + std::to_wstring(GetCurrentProcessId()) + L".tmp";
    if (!EnsureParentDir(tmp)) return Report("couldn't save the add-on catalog");
    {
        std::ofstream out(fs::path(tmp), std::ios::binary | std::ios::trunc);
        out.write(body.data(), static_cast<std::streamsize>(body.size()));
        if (!out) {
            out.close();
            DeleteFileW(tmp.c_str());
            return Report("couldn't save the add-on catalog");
        }
    }
    if (!MoveFileExW(tmp.c_str(), cache.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        DeleteFileW(tmp.c_str());
        return Report("couldn't save the add-on catalog");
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
    // A local catalog (OMBRA_ADDON_CATALOG) may name local zips; the official one names https only.
    if (IsLocalSource(AddonCatalogSource()) && IsLocalSource(url)) {
        if (!ReadLocalFile(url, size, zip, nullptr)) return Report("couldn't read the add-on's zip");
    } else {
        DWORD status = 0;
        if (!HttpGet(url, L"application/octet-stream", size,
                     [&](const char* p, size_t n) { zip.append(p, n); return true; }, &error, &status))
            return Report("couldn't download the add-on: " + error);
    }
    if (zip.size() != size || Sha256Hex(zip) != sha256) return Report("the download doesn't match the catalog's checksum");
    if (!EnsureParentDir(folder) || !CreateDirectoryW(folder.c_str(), nullptr))
        return Report("couldn't make room for the add-on");
    if (!UnpackZip(zip, folder, ZipLimits{}, &error)) {
        std::error_code ec;
        fs::remove_all(folder, ec);
        return Report(error);
    }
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
    }
    if (!r.ok && r.error.empty()) r.error = run_error.empty() ? "the download ended without an answer" : run_error;
    return r;
}

std::wstring EnvValue(const wchar_t* name) {
    wchar_t     buf[1024];
    const DWORD n = GetEnvironmentVariableW(name, buf, ARRAYSIZE(buf));
    return n > 0 && n < ARRAYSIZE(buf) ? std::wstring(buf, n) : std::wstring();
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

const AddonCatalogEntry* NewestAddonEntry(const AddonCatalog& catalog, const std::string& id, int api_max) {
    const AddonCatalogEntry* best = nullptr;
    for (const AddonCatalogEntry& e : catalog.entries)
        if (e.id == id && e.api <= api_max && (!best || e.version > best->version)) best = &e;
    return best;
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
    if (what == L"package" && argc == 7) return FetchPackageChild(argv[3], NarrowUtf8(argv[4]), argv[5], argv[6]);
    return Report("usage: addon-fetch catalog | addon-fetch package <url> <sha256> <size> <folder>");
}

std::wstring AddonCatalogSource() {
    const std::wstring env = EnvValue(L"OMBRA_ADDON_CATALOG");
    return env.empty() ? std::wstring(kDefaultAddonCatalog) : env;
}

bool AddonCatalogAllowed() {
    if (!EnvValue(L"OMBRA_ADDON_CATALOG").empty()) return true;
    return !Instance().isolated && FirstRunDone();
}

std::wstring AddonCatalogCachePath() {
    const std::wstring& data = Instance().data_dir;
    return data.empty() ? std::wstring() : data + L"\\addon-catalog.json";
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

AddonFetchResult FetchAddonCatalog(HANDLE stop) {
    std::string       error;
    const std::string out = RunOmbraChild(L"addon-fetch catalog", stop, kCatalogTimeoutMs, &error);
    return ParseFetchOutput(out, error);
}

AddonFetchResult FetchAddonPackage(const AddonCatalogEntry& entry, const std::wstring& folder, HANDLE stop) {
    // ParseAddonCatalog keeps quotes and spaces out of the URL; a Windows path holds no quote.
    const std::wstring args = L"addon-fetch package \"" + WideFromUtf8(entry.url) + L"\" " + WideFromUtf8(entry.sha256) +
                              L" " + std::to_wstring(entry.size) + L" \"" + folder + L"\"";
    std::string       error;
    const std::string out = RunOmbraChild(args, stop, kPackageTimeoutMs, &error);
    return ParseFetchOutput(out, error);
}

// ---- AddonCatalogService ----

HANDLE AddonCatalogService::Begin() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopped_) return nullptr;
    HANDLE stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (stop) stops_.push_back(stop);
    else Log::Warn("addons: catalog: can't create an event (%lu)", GetLastError());
    return stop;
}

void AddonCatalogService::End(HANDLE stop) {
    std::lock_guard<std::mutex> lock(mutex_);
    std::erase(stops_, stop);
    CloseHandle(stop);
}

void AddonCatalogService::Cancel() {
    std::lock_guard<std::mutex> lock(mutex_);
    for (HANDLE stop : stops_) SetEvent(stop);
}

void AddonCatalogService::Stop() {
    std::lock_guard<std::mutex> lock(mutex_);
    stopped_ = true;
    for (HANDLE stop : stops_) SetEvent(stop);
}

AddonCatalogService::Listing AddonCatalogService::List(bool refresh) {
    Listing out;
    out.fetch.ok = true;
    if (refresh) {
        if (!AddonCatalogAllowed()) {
            out.fetch = {false, false, "this Ombra doesn't fetch add-ons until its setup is done"};
        } else if (HANDLE stop = Begin()) {
            std::lock_guard<std::mutex> lock(refresh_mutex_);
            out.fetch = FetchAddonCatalog(stop);
            End(stop);
        } else {
            out.fetch = {false, false, "stopped"};
        }
        if (!out.fetch.ok && !out.fetch.missing) Log::Warn("addons: catalog: %s", out.fetch.error.c_str());
    }
    out.catalog = LoadCachedAddonCatalog(&out.fetched_unix);
    return out;
}

std::optional<AddonInstallOffer> AddonCatalogService::Offer(const std::string& id, const std::string& version,
                                                            std::string& error) {
    const std::optional<AddonVersion> want = ParseAddonVersion(version);
    std::optional<AddonCatalog>       catalog = LoadCachedAddonCatalog(nullptr);
    const AddonCatalogEntry*          entry   = nullptr;
    if (catalog && want)
        for (const AddonCatalogEntry& e : catalog->entries)
            if (e.id == id && e.version == *want) entry = &e;
    if (!entry) {
        error = "the catalog no longer lists that add-on: refresh it";
        return std::nullopt;
    }
    if (entry->api > kApiVersionMax) {
        error = "it needs a newer Ombra";
        return std::nullopt;
    }
    if (!AddonCatalogAllowed()) {
        error = "this Ombra doesn't fetch add-ons until its setup is done";
        return std::nullopt;
    }
    // Not downloaded to be refused: OfferInstall checks again on the copy.
    for (const InstalledAddon& a : host_.Installed()) {
        if (a.manifest.id != id || a.manifest.version < entry->version) continue;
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
    HANDLE             stop     = Begin();
    if (!stop) {
        error = "stopped";
        return std::nullopt;
    }
    Log::Info("addons: catalog: downloading %s %s", id.c_str(), version.c_str());
    const AddonFetchResult fetched = FetchAddonPackage(*entry, download, stop);
    End(stop);
    std::optional<AddonInstallOffer> offer;
    if (!fetched.ok) {
        error = fetched.error;
    } else if (const std::wstring folder = AddonPackageFolder(download, error); !folder.empty()) {
        // The copy OfferInstall stages is what installs; the download goes either way.
        offer = host_.OfferInstall(folder, error, NarrowUtf8(AddonCatalogSource()));
        if (offer && (offer->manifest.id != entry->id || offer->manifest.version != entry->version)) {
            error = "the download is " + offer->manifest.id + " " + AddonVersionText(offer->manifest.version) +
                    ", not what the catalog lists";
            host_.DropOffer(offer->token);
            offer.reset();
        }
    }
    std::error_code ec;
    fs::remove_all(download, ec);
    if (!offer) Log::Warn("addons: catalog: %s %s: %s", id.c_str(), version.c_str(), error.c_str());
    return offer;
}

}  // namespace ombra
