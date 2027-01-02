#include "ombra/update.h"
#include "ombra/update_platform.h"

#include "ombra/crash_upload.h"
#include "ombra/files.h"
#include "ombra/http.h"
#include "ombra/json.h"
#include "ombra/log.h"
#include "ombra/paths.h"
#include "ombra/sha256.h"
#include "ombra/util.h"
#include "ombra/version.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <thread>

namespace ombra {

// ---- Versions ----

std::optional<SemVer> ParseSemVer(const std::string& text) {
    std::string s = text;
    if (!s.empty() && (s[0] == 'v' || s[0] == 'V')) s.erase(0, 1);
    if (const size_t plus = s.find('+'); plus != std::string::npos) s.resize(plus);
    SemVer v;
    if (const size_t dash = s.find('-'); dash != std::string::npos) {
        v.pre = s.substr(dash + 1);
        s.resize(dash);
        if (v.pre.empty()) return std::nullopt;
    }
    int*   parts[3] = {&v.major, &v.minor, &v.patch};
    size_t pos      = 0;
    for (int i = 0; i < 3; ++i) {
        if (pos >= s.size() || s[pos] < '0' || s[pos] > '9') return std::nullopt;
        long long n = 0;
        while (pos < s.size() && s[pos] >= '0' && s[pos] <= '9') {
            n = n * 10 + (s[pos++] - '0');
            if (n > 1'000'000) return std::nullopt;
        }
        *parts[i] = static_cast<int>(n);
        if (i < 2) {
            if (pos >= s.size() || s[pos] != '.') return std::nullopt;
            ++pos;
        }
    }
    if (pos != s.size()) return std::nullopt;
    return v;
}

namespace {

bool AllDigits(const std::string& s) {
    if (s.empty()) return false;
    for (char c : s)
        if (c < '0' || c > '9') return false;
    return true;
}

std::vector<std::string> SplitDots(const std::string& s) {
    std::vector<std::string> out;
    size_t start = 0;
    for (;;) {
        const size_t dot = s.find('.', start);
        out.push_back(s.substr(start, dot == std::string::npos ? std::string::npos : dot - start));
        if (dot == std::string::npos) return out;
        start = dot + 1;
    }
}

}  // namespace

int CompareSemVer(const SemVer& a, const SemVer& b) {
    if (a.major != b.major) return a.major < b.major ? -1 : 1;
    if (a.minor != b.minor) return a.minor < b.minor ? -1 : 1;
    if (a.patch != b.patch) return a.patch < b.patch ? -1 : 1;
    if (a.pre.empty() || b.pre.empty()) {
        if (a.pre.empty() && b.pre.empty()) return 0;
        return a.pre.empty() ? 1 : -1;  // 1.0.0-rc < 1.0.0
    }
    const auto pa = SplitDots(a.pre), pb = SplitDots(b.pre);
    for (size_t i = 0; i < pa.size() && i < pb.size(); ++i) {
        const bool na = AllDigits(pa[i]), nb = AllDigits(pb[i]);
        if (na && nb) {
            if (pa[i].size() != pb[i].size()) return pa[i].size() < pb[i].size() ? -1 : 1;
            if (pa[i] != pb[i]) return pa[i] < pb[i] ? -1 : 1;
        } else if (na != nb) {
            return na ? -1 : 1;  // numeric identifiers sort before alphanumeric ones
        } else if (pa[i] != pb[i]) {
            return pa[i] < pb[i] ? -1 : 1;
        }
    }
    if (pa.size() != pb.size()) return pa.size() < pb.size() ? -1 : 1;
    return 0;
}

// ---- The release feed ----

const ReleaseAsset* ReleaseInfo::FindAsset(const std::string& name) const {
    for (const auto& a : assets)
        if (a.name == name) return &a;
    return nullptr;
}

namespace {

std::string StrField(const JsonValue& obj, const char* key) {
    const JsonValue* v = obj.Find(key);
    return v && v->type == JsonValue::Type::String ? v->str : std::string();
}

bool IsHex64(const std::string& s) {
    if (s.size() != 64) return false;
    for (char c : s)
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    return true;
}

std::string Lower(std::string s) {
    for (char& c : s)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return s;
}

std::optional<ReleaseInfo> ParseReleaseObject(const JsonValue& root, std::string* error) {
    const auto fail = [&](const std::string& why) -> std::optional<ReleaseInfo> {
        if (error) *error = why;
        return std::nullopt;
    };
    if (root.type != JsonValue::Type::Object) return fail("feed isn't a release object");
    ReleaseInfo r;
    r.tag      = StrField(root, "tag_name");
    r.page_url = StrField(root, "html_url");
    const auto ver = ParseSemVer(r.tag);
    if (!ver) return fail("release tag isn't a version: \"" + r.tag + "\"");
    r.version = r.tag[0] == 'v' || r.tag[0] == 'V' ? r.tag.substr(1) : r.tag;
    if (const JsonValue* d = root.Find("draft"); d && d->type == JsonValue::Type::Bool && d->b)
        return fail("release is a draft");
    if (const JsonValue* p = root.Find("prerelease"); p && p->type == JsonValue::Type::Bool)
        r.prerelease = p->b;
    for (char c : StrField(root, "body"))
        if (c != '\r') r.body.push_back(c);
    if (const JsonValue* assets = root.Find("assets"); assets && assets->type == JsonValue::Type::Array) {
        for (const JsonValue& a : assets->arr) {
            if (a.type != JsonValue::Type::Object) continue;
            ReleaseAsset asset;
            asset.name = StrField(a, "name");
            asset.url  = StrField(a, "browser_download_url");
            const std::string digest = Lower(StrField(a, "digest"));
            if (digest.rfind("sha256:", 0) == 0 && IsHex64(digest.substr(7))) asset.sha256 = digest.substr(7);
            if (const JsonValue* sz = a.Find("size"); sz && sz->type == JsonValue::Type::Number && sz->num > 0)
                asset.size = static_cast<uint64_t>(sz->num);
            if (const JsonValue* id = a.Find("id"); id && id->type == JsonValue::Type::Number && id->num > 0)
                asset.id = static_cast<uint64_t>(id->num);
            if (!asset.name.empty() && asset.url.rfind("https://", 0) == 0) r.assets.push_back(std::move(asset));
        }
    }
    return r;
}

std::optional<JsonValue> ParseFeed(const std::string& text, std::string* error) {
    try {
        return ParseJson(text);
    } catch (const std::string& e) {
        if (error) *error = "feed isn't JSON: " + e;
        return std::nullopt;
    }
}

}  // namespace

std::optional<ReleaseInfo> ParseReleaseJson(const std::string& text, std::string* error) {
    const auto root = ParseFeed(text, error);
    return root ? ParseReleaseObject(*root, error) : std::nullopt;
}

std::optional<std::vector<ReleaseInfo>> ParseReleaseListJson(const std::string& text, std::string* error) {
    const auto root = ParseFeed(text, error);
    if (!root) return std::nullopt;
    if (root->type == JsonValue::Type::Object) {
        auto one = ParseReleaseObject(*root, error);
        if (!one) return std::nullopt;
        return std::vector<ReleaseInfo>{std::move(*one)};
    }
    if (root->type != JsonValue::Type::Array) {
        if (error) *error = "feed isn't a release list";
        return std::nullopt;
    }
    std::vector<ReleaseInfo> out;
    for (const JsonValue& entry : root->arr) {
        std::string ignored;
        if (auto r = ParseReleaseObject(entry, &ignored)) out.push_back(std::move(*r));
    }
    return out;
}

const ReleaseInfo* NewestStableRelease(const std::vector<ReleaseInfo>& releases) {
    const ReleaseInfo* best = nullptr;
    std::optional<SemVer> best_ver;
    for (const auto& r : releases) {
        const auto v = ParseSemVer(r.version);
        if (r.prerelease || !v || !v->pre.empty()) continue;
        if (!best || CompareSemVer(*v, *best_ver) > 0) best = &r, best_ver = v;
    }
    return best;
}

std::vector<ReleaseNote> NotesSince(const std::vector<ReleaseInfo>& releases, const SemVer& current,
                                    size_t feed_page_size, bool* more) {
    std::vector<std::pair<SemVer, const ReleaseInfo*>> newer;
    bool older_listed = false;
    for (const auto& r : releases) {
        const auto v = ParseSemVer(r.version);
        if (!v) continue;
        if (CompareSemVer(*v, current) <= 0) older_listed = true;
        else if (!r.prerelease && v->pre.empty()) newer.emplace_back(*v, &r);
    }
    std::sort(newer.begin(), newer.end(), [](const auto& a, const auto& b) { return CompareSemVer(a.first, b.first) > 0; });
    // A full page with nothing at or below this build may have more releases past its end.
    *more = !older_listed && releases.size() >= feed_page_size;
    std::vector<ReleaseNote> out;
    size_t total = 0;
    for (const auto& [v, r] : newer) {
        std::string body = r->body;
        if (body.size() > kMaxNoteBytes) {
            const size_t cut = body.rfind('\n', kMaxNoteBytes);
            body.resize(cut == std::string::npos ? kMaxNoteBytes : cut);
            while (!body.empty() && (static_cast<unsigned char>(body.back()) & 0xC0) == 0x80) body.pop_back();
            if (!body.empty() && static_cast<unsigned char>(body.back()) >= 0xC0) body.pop_back();  // a cut lead byte
        }
        if (total + body.size() > kMaxNotesBytes) {
            *more = true;
            break;
        }
        total += body.size();
        out.push_back({r->version, std::move(body)});
    }
    return out;
}

std::string EscapeLineValue(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        if (c == '\\') out += "\\\\";
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else out.push_back(c);
    }
    return out;
}

std::string UnescapeLineValue(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] != '\\' || i + 1 == s.size()) {
            out.push_back(s[i]);
            continue;
        }
        const char n = s[++i];
        out.push_back(n == 'n' ? '\n' : n == 'r' ? '\r' : n);
    }
    return out;
}

// ---- Install kind and the apply gate ----

const char* InstallKindName(InstallKind kind) {
    switch (kind) {
        case InstallKind::Installer: return "installer";
        case InstallKind::Scoop:     return "scoop";
        case InstallKind::Portable:  return "portable";
    }
    return "portable";
}

InstallKind DetectInstallKind(const std::wstring& exe_dir, bool has_uninstaller, bool dir_writable) {
    std::wstring lower = exe_dir;
    for (wchar_t& c : lower) c = static_cast<wchar_t>(towlower(c));
    if (lower.find(L"\\scoop\\apps\\") != std::wstring::npos) return InstallKind::Scoop;
    if (has_uninstaller && dir_writable) return InstallKind::Installer;
    return InstallKind::Portable;
}

std::wstring ScoopStablePath(const std::wstring& exe_path) {
    std::wstring lower = exe_path;
    for (wchar_t& c : lower) c = static_cast<wchar_t>(towlower(c));
    const std::wstring_view marker = L"\\scoop\\apps\\";
    const size_t at = lower.find(marker);
    if (at == std::wstring::npos) return exe_path;
    const size_t app_end = lower.find(L'\\', at + marker.size());
    if (app_end == std::wstring::npos) return exe_path;
    const size_t version_end = lower.find(L'\\', app_end + 1);
    if (version_end == std::wstring::npos) return exe_path;
    return exe_path.substr(0, app_end + 1) + L"current" + exe_path.substr(version_end);
}

bool SafeToApplyNow(const ApplyGate& g) {
    return g.idle_ms >= kApplyIdleMs && !g.busy_fullscreen && !g.game_running && !g.save_in_flight &&
           !g.other_ombra_processes;
}

UpdateCheckResult ParseUpdateCheckOutput(const std::string& text) {
    UpdateCheckResult r;
    std::istringstream in(text);
    std::string        line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string key = line.substr(0, eq), value = line.substr(eq + 1);
        if (key == "ok") r.ok = value == "1";
        else if (key == "error") r.error = value;
        else if (key == "latest") r.latest = value;
        else if (key == "page") r.page_url = value;
        else if (key == "newer") r.newer = value == "1";
        else if (key == "installer") r.installer_path = value;
        else if (key == "installer_sha256") r.installer_sha256 = value;
        else if (key == "notes_more") r.notes_more = value == "1";
        else if (key == "note") {  // note=<version> <escaped body>
            const size_t sp = value.find(' ');
            if (sp != std::string::npos) r.notes.push_back({value.substr(0, sp), UnescapeLineValue(value.substr(sp + 1))});
        }
    }
    return r;
}

// ---- HTTP (child side, plus a re-hash before an apply) ----

namespace {

std::wstring UpdatesDir() {
    return Instance().data_dir.empty() ? L"" : JoinPath(Instance().data_dir, L"updates");
}

// Manual tests against another repo's release: OMBRA_UPDATE_FEED and OMBRA_UPDATE_ASSET.
std::wstring FeedUrl() {
    const std::wstring other = EnvVar("OMBRA_UPDATE_FEED");
    return other.empty() ? kDefaultUpdateFeed : other;
}
std::string InstallerAssetName() {
    const std::wstring other = EnvVar("OMBRA_UPDATE_ASSET");
    return other.empty() ? kInstallerAssetName : NarrowUtf8(other);
}

// The feed's statuses the UI words for the user (screens.cpp matches the 404 text).
std::string DescribeFeedError(uint32_t status, const std::string& error) {
    // releases/latest answers 404 until a release is published (drafts and prereleases don't count).
    if (status == 404) return "no release is published yet";
    if (status == 403 || status == 429) return "GitHub is limiting requests (HTTP " + std::to_string(status) + ")";
    return error;
}

}  // namespace

int RunUpdateCheckChild(int argc, wchar_t** argv) {
    bool download = false;
    for (int i = 2; i < argc; ++i)
        if (std::wstring(argv[i]) == L"--download") download = true;
    const auto report_error = [](const std::string& why) {
        std::printf("ok=0\nerror=%s\n", OneLine(why).c_str());
        std::fflush(stdout);
        return 1;
    };

    std::string body, error;
    uint32_t    status = 0;
    if (!HttpGet(FeedUrl(), L"application/vnd.github+json", 4 << 20,
                 [&](const char* p, size_t n) { body.append(p, n); return true; }, &error, &status))
        return report_error(DescribeFeedError(status, error));
    const auto releases = ParseReleaseListJson(body, &error);
    if (!releases) return report_error(error);
    const ReleaseInfo* release = NewestStableRelease(*releases);
    if (!release) return report_error("no release is published yet");
    const auto latest  = ParseSemVer(release->version);
    const auto current = ParseSemVer(AppVersion());
    const bool newer   = latest && current && CompareSemVer(*latest, *current) > 0;
    std::printf("ok=1\nlatest=%s\npage=%s\nnewer=%d\n", OneLine(release->version).c_str(),
                OneLine(release->page_url).c_str(), newer ? 1 : 0);
    if (newer) {
        bool more = false;
        for (const ReleaseNote& n : NotesSince(*releases, *current, kFeedPageSize, &more))
            std::printf("note=%s %s\n", OneLine(n.version).c_str(), EscapeLineValue(n.body).c_str());
        std::printf("notes_more=%d\n", more ? 1 : 0);
    }
    std::fflush(stdout);
    if (!download || !newer || !update_detail::kRunsSetup) return 0;

    const std::string   asset_name = InstallerAssetName();
    const ReleaseAsset* asset      = release->FindAsset(asset_name);
    if (!asset) return report_error("release has no " + asset_name);
    if (asset->sha256.empty()) return report_error("release lists no SHA-256 for the installer");
    const std::wstring dir = UpdatesDir();
    if (dir.empty()) return report_error("no data folder");
    const std::wstring final_path = JoinPath(dir, L"Ombra-Setup-" + WideFromUtf8(release->version) + L".exe");
    if (Sha256File(final_path) == asset->sha256) {  // already fetched by an earlier check
        std::printf("installer=%s\ninstaller_sha256=%s\n", NarrowUtf8(final_path).c_str(), asset->sha256.c_str());
        return 0;
    }
    const std::wstring part = final_path + L".part";
    if (!EnsureParentDir(part)) return report_error("couldn't create the updates folder");
    DiskFile file(part, DiskFile::Mode::kCreate);
    if (!file.IsOpen()) return report_error("couldn't write the download");
    Sha256         hash;
    const uint64_t cap = asset->size ? asset->size : (256ull << 20);
    const bool     got = HttpGet(WideFromUtf8(asset->url), L"application/octet-stream", cap,
                                 [&](const char* p, size_t n) {
                                 hash.Update(p, n);
                                 return file.Write(p, n);
                             },
                                 &error, &status);
    if (!got && status != 404) error = DescribeFeedError(status, error);  // its 404 says there is no release
    file.Close();
    const std::string digest = got ? hash.Finish() : std::string();
    if (!got || digest != asset->sha256) {
        RemoveFile(part);
        return report_error(got ? "download doesn't match the release's SHA-256" : "download: " + error);
    }
    if (!RenameOver(part, final_path)) {
        RemoveFile(part);
        return report_error("couldn't move the download into place");
    }
    std::printf("installer=%s\ninstaller_sha256=%s\n", NarrowUtf8(final_path).c_str(), digest.c_str());
    std::fflush(stdout);
    return 0;
}

// ---- Engine side ----

std::atomic<Updater*> g_updater_for_engine{nullptr};

namespace {

constexpr auto     kFirstCheckDelay = std::chrono::minutes(3);
constexpr int64_t  kCheckIntervalS  = 12 * 3600;
constexpr int64_t  kRetryIntervalS  = 3600;
constexpr int64_t  kReapplyAfterS   = 24 * 3600;
constexpr auto     kGatePoll        = std::chrono::minutes(1);
constexpr uint32_t kChildTimeoutMs  = 10 * 60 * 1000;

bool SetupFinished() { return FirstRunDone(); }

std::wstring StatePath() {
    const std::wstring dir = UpdatesDir();
    return dir.empty() ? L"" : JoinPath(dir, L"state.json");
}

// updates\state.json: survives the engine's restarts.
struct PersistedState {
    int64_t     last_check_unix = 0;
    std::string attempted_version;  // the last update handed to setup, and when
    int64_t     attempted_unix = 0;
    bool        attempt_checked = false;  // a later start compared it with the running version
};

PersistedState ReadState() {
    PersistedState st;
    std::ifstream  in(std::filesystem::path(StatePath()), std::ios::binary);
    if (!in) return st;
    std::stringstream ss;
    ss << in.rdbuf();
    try {
        const JsonValue v   = ParseJson(ss.str());
        const auto      num = [&](const char* key) {
            const JsonValue* t = v.Find(key);
            return t && t->type == JsonValue::Type::Number ? static_cast<int64_t>(t->num) : 0;
        };
        st.last_check_unix = num("last_check_unix");
        st.attempted_unix  = num("attempted_unix");
        if (const JsonValue* a = v.Find("attempted_version"); a && a->type == JsonValue::Type::String)
            st.attempted_version = a->str;
        if (const JsonValue* c = v.Find("attempt_checked"); c && c->type == JsonValue::Type::Bool)
            st.attempt_checked = c->b;
    } catch (const std::string&) {
    }
    return st;
}

void WriteState(const PersistedState& st) {
    const std::wstring path = StatePath();
    if (path.empty() || !EnsureParentDir(path)) return;
    JsonValue v = JsonValue::MakeObject();
    v.Set("last_check_unix", JsonValue::MakeNum(static_cast<double>(st.last_check_unix)));
    v.Set("attempted_version", JsonValue::MakeStr(st.attempted_version));
    v.Set("attempted_unix", JsonValue::MakeNum(static_cast<double>(st.attempted_unix)));
    v.Set("attempt_checked", JsonValue::MakeBool(st.attempt_checked));
    std::ofstream out(std::filesystem::path(path), std::ios::binary | std::ios::trunc);
    out << WriteJsonCompact(v);
}

}  // namespace

Updater::Updater(Hooks hooks) : hooks_(std::move(hooks)) {
    kind_                = update_detail::ThisInstallKind();
    updates_dir_         = UpdatesDir();
    status_.current      = AppVersion();
    status_.install_kind = InstallKindName(kind_);
    status_.last_check_unix = ReadState().last_check_unix;
}

Updater::~Updater() { Stop(); }

void Updater::Start() {
    if (worker_.joinable() || Instance().isolated) return;
    CleanupStaleInstallers(updates_dir_, AppVersion());
    // Setup restarts the engine whether or not the install worked (Apply).
    if (PersistedState st = ReadState(); !st.attempted_version.empty() && !st.attempt_checked) {
        if (st.attempted_version != AppVersion()) {
            Log::Warn("update            setup for %s left %s installed", st.attempted_version.c_str(), AppVersion());
            update_detail::ReportSetupLeftOldVersion(JoinPath(updates_dir_, L"setup.log"), st.attempted_unix);
        }
        st.attempt_checked = true;
        WriteState(st);
    }
    worker_ = std::thread([this] { WorkerLoop(); });
}

void Updater::Stop() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stop_ = true;
    }
    stop_child_.Set();
    cv_.notify_all();
    if (worker_.joinable()) worker_.join();
}

Updater::Status Updater::GetStatus() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return status_;
}

void Updater::RequestCheck() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        check_requested_ = true;
    }
    cv_.notify_all();
}

bool Updater::RequestInstall(std::string* error) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (status_.state != "ready") {
            if (error) *error = kind_ == InstallKind::Installer ? "no update is ready to install"
                                                                 : "this copy is updated outside Ombra";
            return false;
        }
        install_requested_ = true;
    }
    cv_.notify_all();
    return true;
}

void Updater::SetState(const char* state, const std::string& error) {
    std::lock_guard<std::mutex> lock(mutex_);
    status_.state = state;
    status_.error = error;
}

void Updater::RunCheck(bool download) {
    SetState(download ? "downloading" : "checking");
    std::string error;
    const std::string out = RunOmbraChild(download ? std::vector<std::wstring>{L"update-check", L"--download"}
                                                   : std::vector<std::wstring>{L"update-check"},
                                          stop_child_.Native(), kChildTimeoutMs, &error);
    if (error == "stopped") return;
    const UpdateCheckResult r = ParseUpdateCheckOutput(out);
    const int64_t now = static_cast<int64_t>(std::time(nullptr));
    std::string ready_version;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (r.ok) status_.last_check_unix = now;
        if (!r.latest.empty()) status_.latest = r.latest;
        if (!r.page_url.empty()) status_.page_url = r.page_url;
        if (r.ok) {
            status_.notes      = r.notes;
            status_.notes_more = r.notes_more;
        }
        if (!error.empty() || (!r.ok && r.latest.empty())) {
            status_.state = "failed";
            status_.error = !error.empty() ? error : r.error;
        } else if (!r.newer) {
            status_.state = "up_to_date";
            status_.error.clear();
        } else if (!r.installer_path.empty() && !r.installer_sha256.empty()) {
            status_.state     = "ready";
            status_.error.clear();
            ready_installer_  = WideFromUtf8(r.installer_path);
            ready_sha256_     = r.installer_sha256;
            ready_version     = r.latest;
        } else {
            // Newer, but not downloaded: this kind doesn't self-update, or the download failed.
            status_.state = "available";
            status_.error = r.error;
        }
    }
    if (r.ok) {
        PersistedState st  = ReadState();
        st.last_check_unix = now;
        WriteState(st);
    }
    const Status s = GetStatus();
    Log::Info("update check      %s (this %s, latest %s, %s)%s%s", s.state.c_str(), s.current.c_str(),
              s.latest.empty() ? "?" : s.latest.c_str(), s.install_kind.c_str(), s.error.empty() ? "" : ": ",
              s.error.c_str());
    if (!ready_version.empty() && hooks_.on_ready) hooks_.on_ready(ready_version);
}

bool Updater::Apply(std::string* error) {
    std::wstring path;
    std::string  sha;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        path = ready_installer_;
        sha  = ready_sha256_;
    }
    // Re-hashed right before it runs: the file sat on disk since the download.
    if (path.empty() || Sha256File(path) != sha) {
        *error = "the downloaded installer changed or is gone";
        crash_upload::ReportError(crash_upload::ErrorKind::Update, "installer_changed", "", "downloaded installer changed");
        std::lock_guard<std::mutex> lock(mutex_);
        status_.state = "failed";
        status_.error = *error;
        ready_installer_.clear();
        return false;
    }
    if (const uint32_t start_error = update_detail::StartSetup(
            path, updates_dir_.empty() ? std::wstring() : JoinPath(updates_dir_, L"setup.log"))) {
        *error = "couldn't start the installer (" + std::to_string(start_error) + ")";
        crash_upload::ReportError(crash_upload::ErrorKind::Update, "installer_start:" + std::to_string(start_error), "",
                                  "couldn't start the installer");
        SetState("failed", *error);
        return false;
    }
    {
        // If setup fails and Ombra comes back on the old version, the same update isn't
        // auto-applied again for a day (Install now still can), so a broken setup can't loop.
        PersistedState st    = ReadState();
        st.attempted_version = GetStatus().latest;
        st.attempted_unix    = static_cast<int64_t>(std::time(nullptr));
        st.attempt_checked   = false;
        WriteState(st);
    }
    SetState("installing");
    Log::Info("update            installing %s, engine exits for setup", NarrowUtf8(path).c_str());
    if (hooks_.request_exit) hooks_.request_exit();
    return true;
}

void Updater::WorkerLoop() {
    const auto started = std::chrono::steady_clock::now();
    std::unique_lock<std::mutex> lock(mutex_);
    while (!stop_) {
        const bool requested_check   = check_requested_;
        const bool requested_install = install_requested_;
        check_requested_   = false;
        install_requested_ = false;
        const std::string state = status_.state;
        const int64_t     last  = status_.last_check_unix;
        lock.unlock();

        const bool may_check = SetupFinished() && (requested_check || !hooks_.check_enabled || hooks_.check_enabled());
        const bool installs  = kind_ == InstallKind::Installer;
        const int64_t now  = static_cast<int64_t>(std::time(nullptr));
        // The first check of each run ignores the interval: what a check found (a ready installer,
        // the notes Home shows) isn't kept across restarts, and an installer already on disk
        // isn't fetched again. A failed check (offline, GitHub down) retries hourly, not every poll.
        const bool due = std::chrono::steady_clock::now() - started >= kFirstCheckDelay &&
                         (last_attempt_unix_ == 0 || now - last >= kCheckIntervalS) &&
                         now - last_attempt_unix_ >= kRetryIntervalS;
        if (state == "ready") {
            const PersistedState st = ReadState();
            std::string latest;
            {
                std::lock_guard<std::mutex> l(mutex_);
                latest = status_.latest;
            }
            const bool retried_lately = st.attempted_version == latest && now - st.attempted_unix < kReapplyAfterS;
            const bool auto_ok = !retried_lately && hooks_.auto_install && hooks_.auto_install() && hooks_.gate &&
                                 SafeToApplyNow(hooks_.gate());
            if (requested_install || auto_ok) {
                std::string error;
                if (Apply(&error)) return;
                Log::Warn("update            %s", error.c_str());
            } else if (requested_check) {
                RunCheck(installs);
            }
        } else if (may_check && (requested_check || due)) {
            // Downloads only where an apply can follow; "Install now" waits for this to finish.
            last_attempt_unix_ = now;
            RunCheck(installs);
            if (due && hooks_.after_check) hooks_.after_check();
        }

        lock.lock();
        if (stop_) break;
        cv_.wait_for(lock, kGatePoll, [this] { return stop_ || check_requested_ || install_requested_; });
    }
}

}  // namespace ombra
