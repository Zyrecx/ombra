#include "ombra/addon_host.h"

#include "ombra/addon_launch.h"
#include "ombra/app_name.h"
#include "ombra/clip_file.h"
#include "ombra/clip_ops.h"
#include "ombra/derived_clip.h"
#include "ombra/json.h"
#include "ombra/log.h"
#include "ombra/paths.h"
#include "ombra/save.h"
#include "ombra/update.h"
#include "ombra/util.h"
#include "ombra/video_codec.h"

#include <bcrypt.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <utility>

namespace ombra {

namespace {

namespace fs = std::filesystem;

constexpr uintmax_t kApprovalsMaxBytes = 1 << 20;

// Every read-modify-write of the approvals file (a crash's disable on a thread-pool thread, an
// approval from the pipe).
std::mutex g_approvals_mutex;

JsonValue ScopesJson(AddonScopes scopes) {
    JsonValue list = JsonValue::MakeArray();
    for (int bit = 0; bit < 32; ++bit) {
        const auto scope = static_cast<AddonScope>(1u << bit);
        if (HasScope(scopes, scope) && std::strcmp(AddonScopeName(scope), "?") != 0)
            list.arr.push_back(JsonValue::MakeStr(AddonScopeName(scope)));
    }
    return list;
}

// Unknown names are dropped: an approval never grants more than it names.
AddonScopes ScopesFrom(const JsonValue* list) {
    AddonScopes scopes = 0;
    if (!list || list->type != JsonValue::Type::Array) return 0;
    for (const JsonValue& name : list->arr) {
        if (name.type != JsonValue::Type::String || name.str == "?") continue;  // every unnamed bit's name
        for (int bit = 0; bit < 32; ++bit) {
            const auto scope = static_cast<AddonScope>(1u << bit);
            if (name.str == AddonScopeName(scope)) scopes |= static_cast<uint32_t>(scope);
        }
    }
    return scopes;
}

std::string StringOf(const JsonValue& obj, const char* key) {
    const JsonValue* v = obj.Find(key);
    return v && v->type == JsonValue::Type::String ? v->str : std::string();
}

std::vector<AddonApproval> LoadLocked() {
    std::vector<AddonApproval> out;
    const std::wstring         path = AddonApprovalsPath();
    std::error_code            ec;
    const uintmax_t            size = path.empty() ? 0 : fs::file_size(path, ec);
    if (path.empty() || ec || size > kApprovalsMaxBytes) return out;
    std::ifstream in(fs::path(path), std::ios::binary);
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    JsonValue root;
    try {
        root = ParseJson(text);
    } catch (const std::string& e) {
        Log::Warn("addons: %ls is unreadable (%s): no add-on is allowed", path.c_str(), e.c_str());
        return out;
    }
    const JsonValue* list = root.Find("approved");
    if (!list || list->type != JsonValue::Type::Array) return out;
    for (const JsonValue& entry : list->arr) {
        AddonApproval a;
        a.id           = StringOf(entry, "id");
        a.entry_sha256 = StringOf(entry, "entry_sha256");
        const JsonValue* dev = entry.Find("dev");
        a.dev                = dev && dev->type == JsonValue::Type::Bool && dev->b;
        const JsonValue* bundled = entry.Find("bundled");
        a.bundled            = bundled && bundled->type == JsonValue::Type::Bool && bundled->b;
        a.crashed_version    = StringOf(entry, "crashed_version");
        a.source             = StringOf(entry, "source");
        a.link               = StringOf(entry, "link");
        if (!ValidAddonId(a.id) || (a.dev && a.bundled)) continue;
        if (a.entry_sha256.size() != (a.Kind() == AddonKind::kInstalled ? 64u : 0u)) continue;
        a.scopes = ScopesFrom(entry.Find("scopes"));
        const std::string access = StringOf(entry, "access");
        if (access != "confined" && access != "full") continue;
        a.access                  = access == "full" ? AddonAccess::kFull : AddonAccess::kConfined;
        const JsonValue* disabled = entry.Find("disabled");
        a.disabled                = disabled && disabled->type == JsonValue::Type::Bool && disabled->b;
        const JsonValue* off      = entry.Find("off");
        a.off                     = off && off->type == JsonValue::Type::Bool && off->b;
        const JsonValue* updates  = entry.Find("updates");
        a.updates                 = !(updates && updates->type == JsonValue::Type::Bool && !updates->b);
        out.push_back(std::move(a));
    }
    return out;
}

bool SaveLocked(const std::vector<AddonApproval>& approvals) {
    const std::wstring path = AddonApprovalsPath();
    if (path.empty() || !EnsureParentDir(path)) return false;
    JsonValue list = JsonValue::MakeArray();
    for (const AddonApproval& a : approvals) {
        JsonValue entry = JsonValue::MakeObject();
        entry.Set("id", JsonValue::MakeStr(a.id));
        entry.Set("entry_sha256", JsonValue::MakeStr(a.entry_sha256));
        entry.Set("scopes", ScopesJson(a.scopes));
        entry.Set("access", JsonValue::MakeStr(a.access == AddonAccess::kFull ? "full" : "confined"));
        entry.Set("disabled", JsonValue::MakeBool(a.disabled));
        if (a.off) entry.Set("off", JsonValue::MakeBool(true));
        if (a.dev) entry.Set("dev", JsonValue::MakeBool(true));
        if (a.bundled) entry.Set("bundled", JsonValue::MakeBool(true));
        if (!a.crashed_version.empty()) entry.Set("crashed_version", JsonValue::MakeStr(a.crashed_version));
        if (!a.source.empty()) entry.Set("source", JsonValue::MakeStr(a.source));
        if (!a.link.empty()) entry.Set("link", JsonValue::MakeStr(a.link));
        if (!a.updates) entry.Set("updates", JsonValue::MakeBool(false));
        list.arr.push_back(std::move(entry));
    }
    JsonValue root = JsonValue::MakeObject();
    root.Set("approved", std::move(list));
    const std::wstring tmp = path + L".tmp";
    {
        std::ofstream out(fs::path(tmp), std::ios::binary | std::ios::trunc);
        WriteJson(out, root);
        out << '\n';
        if (!out) return false;
    }
    if (!MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        Log::Warn("addons: couldn't save %ls (%lu)", path.c_str(), GetLastError());
        return false;
    }
    return true;
}

}  // namespace

std::wstring AddonApprovalsPath() {
    const std::wstring root = AddonsRoot();
    return root.empty() ? std::wstring() : root + L"\\approvals.json";
}

std::vector<AddonApproval> LoadAddonApprovals() {
    std::lock_guard<std::mutex> lock(g_approvals_mutex);
    return LoadLocked();
}

bool SaveAddonApprovals(const std::vector<AddonApproval>& approvals) {
    std::lock_guard<std::mutex> lock(g_approvals_mutex);
    return SaveLocked(approvals);
}

namespace {

bool SaveApproval(AddonApproval a, std::string& error) {
    std::lock_guard<std::mutex> lock(g_approvals_mutex);
    std::vector<AddonApproval>  approvals = LoadLocked();
    // A bundled add-on's switch stays: Ombra may run without its folder beside it (a developer's build).
    std::erase_if(approvals, [&](const AddonApproval& old) { return old.id == a.id && !old.bundled; });
    const std::string id  = a.id;
    const bool        dev = a.dev;
    approvals.push_back(std::move(a));
    if (!SaveLocked(approvals)) {
        error = "couldn't save the add-on's permission";
        return false;
    }
    Log::Info("addons: %s allowed%s", id.c_str(), dev ? " (developer's)" : "");
    return true;
}

// Removes the approval of `id` of one kind; the other kinds' stay.
bool RemoveApproval(const std::string& id, AddonKind kind) {
    std::lock_guard<std::mutex> lock(g_approvals_mutex);
    std::vector<AddonApproval>  approvals = LoadLocked();
    if (std::erase_if(approvals, [&](const AddonApproval& a) { return a.id == id && a.Kind() == kind; }) == 0) return true;
    return SaveLocked(approvals);
}

// The approval of `id` of one kind, to change it. A bundled add-on's is made here if it has none
// yet; null when another kind has none.
AddonApproval* ApprovalToChange(std::vector<AddonApproval>& approvals, const std::string& id, AddonKind kind) {
    for (AddonApproval& a : approvals)
        if (a.id == id && a.Kind() == kind) return &a;
    if (kind != AddonKind::kBundled) return nullptr;
    AddonApproval& made = approvals.emplace_back();
    made.id      = id;
    made.bundled = true;
    return &made;
}

// 24 hex digits, or empty when the system's generator failed.
std::string RandomToken() {
    uint8_t bytes[12];
    if (!BCRYPT_SUCCESS(BCryptGenRandom(nullptr, bytes, sizeof(bytes), BCRYPT_USE_SYSTEM_PREFERRED_RNG))) return {};
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    for (const uint8_t b : bytes) {
        out += kHex[b >> 4];
        out += kHex[b & 15];
    }
    return out;
}

// What can't be removed now is logged; the next Scan sweeps the staging folder again.
void RemoveFolder(const std::wstring& dir) {
    std::error_code ec;
    if (!dir.empty()) fs::remove_all(dir, ec);
    if (ec) Log::Warn("addons: couldn't remove %ls (%s)", dir.c_str(), ec.message().c_str());
}

// Removes installed add-on `id`, which comes with Ombra now: its folder and its permission. Its
// sandbox and its settings are the bundled one's from now on, and so is being turned off. False:
// that couldn't be saved, and nothing changed.
bool ReplaceInstalled(const std::string& id) {
    {
        std::lock_guard<std::mutex> lock(g_approvals_mutex);
        std::vector<AddonApproval>  approvals = LoadLocked();
        const auto                  of_kind   = [&](AddonKind kind) {
            return std::find_if(approvals.begin(), approvals.end(),
                                [&](const AddonApproval& a) { return a.id == id && a.Kind() == kind; });
        };
        if (const auto old = of_kind(AddonKind::kInstalled); old != approvals.end()) {
            const bool off = old->off;
            approvals.erase(old);
            // Over a bundled permission left from before it was installed, too: this is the later choice,
            // and on means running again after crashes, as in SetEnabled.
            if (off || of_kind(AddonKind::kBundled) != approvals.end()) {
                AddonApproval* bundled = ApprovalToChange(approvals, id, AddonKind::kBundled);
                bundled->off           = off;
                if (!off) {
                    bundled->disabled = false;
                    bundled->crashed_version.clear();
                }
            }
            if (!SaveLocked(approvals)) return false;
        }
    }
    RemoveFolder(AddonsRoot() + L"\\" + WideFromUtf8(id));
    return true;
}

}  // namespace

bool ApproveAddon(const InstalledAddon& addon, std::string& error) {
    AddonApproval a;
    a.id           = addon.manifest.id;
    a.entry_sha256 = Sha256File(addon.entry_path);
    a.scopes       = addon.manifest.scopes;
    a.access       = addon.manifest.access;
    if (a.entry_sha256.empty()) {
        error = "couldn't read the add-on";
        return false;
    }
    return SaveApproval(std::move(a), error);
}

bool ApproveDevAddon(const AddonManifest& manifest, std::string& error) {
    AddonApproval a;
    a.id     = manifest.id;
    a.scopes = manifest.scopes;
    a.access = manifest.access;
    a.dev    = true;
    return SaveApproval(std::move(a), error);
}

std::optional<AddonApproval> AddonApprovalOf(const std::vector<AddonApproval>& approvals, const AddonManifest& manifest,
                                             AddonKind kind) {
    std::optional<AddonApproval> out;
    for (const AddonApproval& a : approvals)
        if (a.id == manifest.id && a.Kind() == kind) out = a;
    if (kind != AddonKind::kBundled) return out;
    if (!out) {
        out.emplace();
        out->id      = manifest.id;
        out->bundled = true;
    }
    out->scopes   = manifest.scopes;
    out->access   = manifest.access;
    out->disabled = out->disabled && out->crashed_version == AddonVersionText(manifest.version);
    return out;
}

std::vector<std::string> AddonLogLines(const std::string& raw) {
    // Malformed UTF-8 as U+FFFD (the conversions' default), so the log and the replies stay valid.
    const std::string        text = NarrowUtf8(WideFromUtf8(raw));
    std::vector<std::string> out;
    std::string              line;
    const auto flush = [&] {
        while (!line.empty() && line.back() == ' ') line.pop_back();
        if (line.size() > kAddonLogLineMaxBytes) {
            size_t cut = kAddonLogLineMaxBytes;
            while (cut > 0 && (static_cast<unsigned char>(line[cut]) & 0xC0) == 0x80) --cut;  // not mid-character
            line.resize(cut);
        }
        if (!line.empty()) out.push_back(std::move(line));
        line.clear();
    };
    for (const char c : text) {
        if (c == '\n' || c == '\r') {
            flush();
        } else {
            const auto u = static_cast<unsigned char>(c);
            line += (u < 0x20 || u == 0x7F) ? ' ' : c;  // a tab, an escape: never a forged line
        }
    }
    flush();
    return out;
}

const char* AddonApprovalProblem(const AddonManifest& manifest, const AddonApproval* approval, bool dev) {
    if (!approval || approval->dev != dev) return "this add-on hasn't been allowed yet";
    if (approval->disabled) return "this add-on was turned off after it crashed repeatedly";
    if (approval->off) return "this add-on is turned off";
    if ((manifest.scopes & ~approval->scopes) != 0 || manifest.access != approval->access)
        return "this add-on asks for access it wasn't allowed";
    return nullptr;
}

// What a run's requests use, apart from the run itself: a request may still hold it while the run
// ends, and finds it `ended`.
struct AddonHost::RunState {
    std::mutex                  mutex;  // the clip requests' (disk work under it)
    std::atomic<bool>           ended = false;  // set under `mutex`
    std::string                 id, name, action;
    AddonManifest               manifest;  // as the run started (its settings' declarations)
    std::wstring                clip;  // ClipInsideRoot's path
    std::wstring                asked;  // the path the run was started with (Runs reports it)
    ClipInfo                    info;
    std::optional<ClipBusyLock> busy;              // the overlay leaves the clip alone meanwhile
    HANDLE                      process = nullptr;  // PROCESS_DUP_HANDLE: handles go into it
    DWORD                       pid = 0;            // that process; `process` keeps the id its own
    bool                        cs2_open = false;   // it has CS2's listening socket (Cs2Socket)
    DerivedClip                 derived;
    std::wstring                written;  // the clip it finished
    // A frame pass's `ombra.exe export` (FramePass): its process, and the job that ends it with the run.
    HANDLE                      exporter = nullptr;
    HANDLE                      exporter_job = nullptr;
    // Its own lock, so the overlay's poll (Runs) never waits behind a clip request's disk work.
    std::mutex                  progress_mutex;
    double                      fraction = -1;
    std::string                 text;
    std::string                 reason;      // its last `fail`
    size_t                      logged = 0;  // `log` lines this run put in Ombra's log (kAddonLogLinesPerRun)
    std::shared_ptr<DevLog>     dev;         // a developer's add-on's record; null for an installed one
};

// A developer's add-on's last run (AddonDevRecord), shared by the run and the host's map.
struct AddonHost::DevLog {
    mutable std::mutex mutex;
    AddonDevRecord     record;
    void Append(const std::vector<std::string>& lines) {
        std::lock_guard<std::mutex> lock(mutex);
        for (const std::string& l : lines) record.lines.push_back(l);
        if (record.lines.size() > kAddonDevLogLines) {
            const size_t drop = record.lines.size() - kAddonDevLogLines;
            record.lines.erase(record.lines.begin(), record.lines.begin() + static_cast<ptrdiff_t>(drop));
            record.first_line += drop;
        }
    }
};

struct AddonHost::Run {
    AddonHost*                host = nullptr;
    std::string               id;
    uint64_t                  run_id = 0;
    std::shared_ptr<RunState> state;
    bool                      cancelled = false;  // under the host's mutex
    uint64_t                  game_session = 0;   // a game run: Game::session
    ULONGLONG                 stop_at = 0;        // asked to end: when it is made to (under the host's mutex)
    AddonProcess              process;
    PTP_WAIT                  wait = nullptr;
};

namespace {

constexpr uint64_t kNoGameSession = UINT64_MAX;  // RunForGame's: no game's end ends it

constexpr char kNoClipError[] = "this run wasn't started for a clip";

// The exe a running process was started from; empty when it can't be asked.
std::wstring ImagePathOf(HANDLE process) {
    wchar_t path[32768];
    DWORD   n = static_cast<DWORD>(std::size(path));
    return QueryFullProcessImageNameW(process, 0, path, &n) ? std::wstring(path, n) : std::wstring();
}

bool SameText(const std::wstring& a, const std::wstring& b) {
    return CompareStringOrdinal(a.c_str(), static_cast<int>(a.size()), b.c_str(), static_cast<int>(b.size()), TRUE) ==
           CSTR_EQUAL;
}

std::wstring ExeNameOf(const std::wstring& path) {
    const size_t slash = path.find_last_of(L"\\/");
    return slash == std::wstring::npos ? path : path.substr(slash + 1);
}

// Whether an add-on's "games" name the game whose exe is `exe`.
bool CoversGame(const AddonManifest& m, const std::wstring& exe) {
    if (!HasTrigger(m.triggers, AddonTrigger::kGame)) return false;
    return std::any_of(m.games.begin(), m.games.end(), [&](const std::string& g) {
        return g == kAddonAnyGame || SameText(WideFromUtf8(g), ExeNameOf(exe));
    });
}

// Whether `m` starts with a game that `before` (null: nothing) doesn't start with.
bool RunsWithMoreGames(const AddonManifest& m, const AddonManifest* before) {
    if (!HasTrigger(m.triggers, AddonTrigger::kGame)) return false;
    return std::any_of(m.games.begin(), m.games.end(),
                       [&](const std::string& g) { return !before || !CoversGame(*before, WideFromUtf8(g)); });
}

constexpr char kTooManyRunningError[] = "too many add-ons are running; try again when one finishes";

JsonValue Refused(const char* code, const std::string& message) {
    JsonValue resp = JsonValue::MakeObject();
    resp.Set("ok", JsonValue::MakeBool(false));
    resp.Set("error", JsonValue::MakeStr(code));
    resp.Set("message", JsonValue::MakeStr(message));
    return resp;
}

bool ClipActionOf(const AddonManifest& m, const std::string& action) {
    return HasTrigger(m.triggers, AddonTrigger::kClipAction) &&
           std::any_of(m.clip_actions.begin(), m.clip_actions.end(),
                       [&](const AddonClipAction& a) { return a.id == action; });
}

// `local` (closed either way) as a handle in `process`, with `access` (0: the same), as the number
// the add-on uses; 0 when it couldn't be.
uint64_t HandOver(HANDLE local, HANDLE process, DWORD access) {
    HANDLE remote = nullptr;
    if (!DuplicateHandle(GetCurrentProcess(), local, process, &remote, access, FALSE,
                         DUPLICATE_CLOSE_SOURCE | (access ? 0 : DUPLICATE_SAME_ACCESS))) {
        Log::Warn("addons: couldn't hand a file over (%lu)", GetLastError());
        return 0;
    }
    return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(remote));
}

}  // namespace

AddonHost::AddonHost(Serve serve, ClipsRoot clips_root, OnEnd on_end)
    : serve_(std::move(serve)), clips_root_(std::move(clips_root)), on_end_(std::move(on_end)),
      cs2_(std::make_unique<Cs2Data>(Cs2RecordFile(), &Cs2SteamRoots, Instance().isolated)) {
    wchar_t self[MAX_PATH * 2];
    const DWORD n = GetModuleFileNameW(nullptr, self, static_cast<DWORD>(std::size(self)));
    if (n > 0 && n < std::size(self)) exporter_.assign(self, n);
}

AddonHost::~AddonHost() {
    Stop();
    if (sync_work_) CloseThreadpoolWork(sync_work_);
    if (game_wait_) CloseThreadpoolWait(game_wait_);
    if (stop_timer_) CloseThreadpoolTimer(stop_timer_);
}

std::wstring AddonStagingRoot() {
    const std::wstring& data = Instance().data_dir;
    return data.empty() ? std::wstring() : data + L"\\addon-staging";
}

static std::wstring AddonRunRoot() {
    const std::wstring& data = Instance().data_dir;
    return data.empty() ? std::wstring() : data + L"\\addon-run";
}

std::wstring AddonRunSlot(const std::string& id) {
    const std::wstring root = AddonRunRoot();
    return root.empty() ? std::wstring() : root + L"\\" + WideFromUtf8(id);
}

void AddonHost::Scan() {
    // Offers and removed add-ons left by an earlier engine.
    {
        std::lock_guard<std::mutex> lock(mutex_);
        offers_.clear();
    }
    RemoveFolder(AddonStagingRoot());
    RemoveFolder(AddonRunRoot());
    std::vector<InstalledAddon> found   = ScanAddons(AddonsRoot(), platform_);
    std::vector<InstalledAddon> bundled = ScanBundledAddons(bundled_root_, platform_);
    size_t                      with_ombra = bundled.size();
    const std::vector<AddonApproval> approvals = bundled.empty() ? std::vector<AddonApproval>() : LoadAddonApprovals();
    for (InstalledAddon& b : bundled) {
        const std::string id = b.manifest.id;
        const auto at = std::lower_bound(found.begin(), found.end(), id,
                                         [](const InstalledAddon& a, const std::string& v) { return a.manifest.id < v; });
        const bool scanned = at != found.end() && at->manifest.id == id;
        // One whose folder no longer scans still has its permission, and may have been turned off.
        if (scanned || std::any_of(approvals.begin(), approvals.end(), [&](const AddonApproval& a) {
                return a.id == id && a.Kind() == AddonKind::kInstalled;
            })) {
            // Without it the bundled one would run although the user turned this one off.
            if (!ReplaceInstalled(id)) {
                Log::Warn("addons: keeping the installed %s for now: its permission couldn't be saved", id.c_str());
                --with_ombra;
                continue;
            }
            Log::Info("addons: removed the installed %s: it comes with Ombra", id.c_str());
        }
        if (scanned) *at = std::move(b);
        else found.insert(at, std::move(b));
    }
    std::vector<AddonDevLink>   links = LoadAddonDevLinks();
    // An installed add-on owns its id: its data folder, its sandbox and its approval.
    std::erase_if(links, [&](const AddonDevLink& l) {
        const bool taken = std::any_of(found.begin(), found.end(),
                                       [&](const InstalledAddon& a) { return a.manifest.id == l.id; });
        if (taken) Log::Warn("addons: dev: %s isn't linked: an installed or bundled add-on has that id", l.id.c_str());
        return taken;
    });
    Log::Info("addons: %zu installed, %zu with Ombra, %zu linked by a developer", found.size() - with_ombra, with_ombra,
              links.size());
    std::lock_guard<std::mutex> lock(mutex_);
    installed_ = std::move(found);
    dev_links_ = std::move(links);
    // CS2's folder may be out of step with them. The game trigger waits for a game (SetGame).
    if (cs2_->HasRecords() || !dev_links_.empty() ||
        std::any_of(installed_.begin(), installed_.end(),
                    [](const InstalledAddon& a) { return HasScope(a.manifest.scopes, AddonScope::kCs2Data); }))
        QueueSyncLocked();
}

// For the developer, who can update it: which API version to move to.
static std::string DevOutdatedError(const AddonManifest& m, const AddonPlatform& platform) {
    return "addon.json: \"api\" is " + std::to_string(m.api) + ", and the oldest this Ombra runs is " +
           std::to_string(platform.api_min);
}

bool AddonHost::LinkDev(const std::wstring& folder, AddonManifest& manifest, std::string& error) {
    if (!dev_enabled_ || !dev_enabled_()) {
        error = kAddonDevOffError;
        return false;
    }
    std::error_code ec;
    if (!fs::path(folder).is_absolute() || !fs::is_directory(folder, ec)) {
        error = "that folder can't be found";
        return false;
    }
    const std::wstring dir = fs::weakly_canonical(folder, ec).wstring();
    std::optional<AddonManifest> m = ReadAddonManifest(dir, error, platform_);
    if (!m) return false;
    if (AddonOutdated(m->api, platform_)) {
        error = DevOutdatedError(*m, platform_);
        return false;
    }
    if (GetFileAttributesW((dir + L"\\" + WideFromUtf8(m->entry)).c_str()) == INVALID_FILE_ATTRIBUTES) {
        error = "its entry, " + m->entry + ", isn't in the folder (build it first)";
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (const InstalledAddon* taken = InstalledLocked(m->id)) {
        error = taken->bundled ? "an add-on that comes with Ombra has the id \"" + m->id + "\""
                               : "an installed add-on already has the id \"" + m->id + "\"";
        return false;
    }
    std::vector<AddonDevLink> links = dev_links_;
    std::erase_if(links, [&](const AddonDevLink& l) {
        std::error_code same_ec;
        return l.id == m->id || fs::equivalent(l.folder, dir, same_ec);
    });
    if (links.size() >= kAddonDevLinksMax) {
        error = "at most " + std::to_string(kAddonDevLinksMax) + " add-ons can be linked";
        return false;
    }
    // Allowed first: an approval without a link starts nothing, a link without one would.
    if (!ApproveDevAddon(*m, error)) return false;
    links.push_back({m->id, dir});
    if (!SaveAddonDevLinks(links)) {
        error = "couldn't save the link";
        return false;
    }
    dev_links_ = std::move(links);
    std::erase(game_done_, m->id);
    QueueSyncLocked();
    Log::Info("addons: dev: linked %s from %ls", m->id.c_str(), dir.c_str());
    manifest = std::move(*m);
    return true;
}

bool AddonHost::UnlinkDev(const std::string& id, std::string& error) {
    // All under the lock, as LinkDev: a link of the same id meanwhile would lose its approval and copy.
    std::lock_guard<std::mutex> lock(mutex_);
    {
        const auto linked = [&](const AddonDevLink& l) { return l.id == id; };
        if (std::none_of(dev_links_.begin(), dev_links_.end(), linked)) {
            error = "no add-on is linked with that id";
            return false;
        }
        // A start copies into the slot unlocked, and a run holds it and its record.
        if (BusyLocked(id)) {
            error = BusyErrorLocked(id);
            return false;
        }
        // The link goes first: without it, a leftover approval starts nothing.
        std::vector<AddonDevLink> links = dev_links_;
        std::erase_if(links, linked);
        if (!SaveAddonDevLinks(links)) {
            error = "couldn't save the links";
            return false;
        }
        dev_links_ = std::move(links);
        dev_logs_.erase(id);
        QueueSyncLocked();  // its file in CS2's folder, if it had one
    }
    // A leftover approval starts nothing without the link, and a link approves again.
    if (!RemoveApproval(id, AddonKind::kDev)) Log::Warn("addons: dev: couldn't remove %s's permission", id.c_str());
    // Its copy. Its sandbox stays for a link again (an installed add-on of the same id shares it).
    std::error_code ec;
    const std::wstring slot = AddonDevSlot(id);
    if (!slot.empty()) fs::remove_all(slot, ec);
    if (ec) Log::Warn("addons: dev: couldn't remove %ls (%s)", slot.c_str(), ec.message().c_str());
    Log::Info("addons: dev: unlinked %s", id.c_str());
    return true;
}

bool AddonHost::IsDevLinked(const std::string& id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return std::any_of(dev_links_.begin(), dev_links_.end(), [&](const AddonDevLink& l) { return l.id == id; });
}

std::optional<AddonDevRecord> AddonHost::DevRecord(const std::string& id, uint64_t from) const {
    std::shared_ptr<DevLog> log;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = dev_logs_.find(id);
        if (it == dev_logs_.end()) return std::nullopt;
        log = it->second;
    }
    std::lock_guard<std::mutex> lock(log->mutex);
    const AddonDevRecord& rec = log->record;
    AddonDevRecord out;
    out.running    = rec.running;
    out.ended      = rec.ended;
    out.exit_code  = rec.exit_code;
    out.crashed    = rec.crashed;
    out.cancelled  = rec.cancelled;
    out.error      = rec.error;
    out.reason     = rec.reason;
    out.written    = rec.written;
    const size_t skip = from > rec.first_line
                            ? static_cast<size_t>((std::min<uint64_t>)(from - rec.first_line, rec.lines.size()))
                            : 0;
    out.first_line = rec.first_line + skip;
    size_t bytes = 0;
    for (size_t i = skip; i < rec.lines.size(); ++i) {
        bytes += rec.lines[i].size() + 1;
        if (!out.lines.empty() && bytes > kAddonDevStatusBytes) {
            out.more = true;
            break;
        }
        out.lines.push_back(rec.lines[i]);
    }
    return out;
}

void AddonHost::SetStoredSettings(const JsonValue& all) {
    std::lock_guard<std::mutex> lock(mutex_);
    stored_settings_ = all.type == JsonValue::Type::Object ? all : JsonValue::MakeObject();
}

void AddonHost::SettingsSaved(const std::string& id, const JsonValue& values) {
    std::vector<std::shared_ptr<RunState>> running;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto& obj = stored_settings_.obj;
        obj.erase(std::remove_if(obj.begin(), obj.end(), [&](const auto& kv) { return kv.first == id; }), obj.end());
        if (values.type == JsonValue::Type::Object) obj.emplace_back(id, values);
        for (const auto& [run_id, state] : states_)
            if (state->id == id && !state->ended) running.push_back(state);
        // A game add-on that gave up (a required setting was empty, say) gets another go, and one
        // whose game's switch changed starts or ends.
        std::erase(game_done_, id);
        QueueSyncLocked();
    }
    if (!events_) return;
    for (const std::shared_ptr<RunState>& state : running) {
        JsonValue fields = JsonValue::MakeObject();
        fields.Set("settings", AddonSettingValues(state->manifest, &values));
        events_->PublishToAddon(id, "settings", fields);
    }
}

std::optional<AddonManifest> AddonHost::ManifestOf(const std::string& id) const {
    std::wstring folder;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const InstalledAddon& a : installed_)
            if (a.manifest.id == id) return a.manifest;
        for (const AddonDevLink& l : dev_links_)
            if (l.id == id) folder = l.folder;
    }
    if (folder.empty()) return std::nullopt;
    std::string                  error;
    std::optional<AddonManifest> m = ReadAddonManifest(folder, error, platform_);
    if (!m || m->id != id) return std::nullopt;
    return m;
}

void AddonHost::AddHelloFields(const PipeCaller& caller, JsonValue& resp) const {
    const std::shared_ptr<RunState> state = StateOf(caller.addon_run_id);
    if (state) {
        std::lock_guard<std::mutex> lock(mutex_);
        resp.Set("settings", AddonSettingValues(state->manifest, stored_settings_.Find(state->id)));
    }
    resp.Set("language", JsonValue::MakeStr(language_ ? language_() : std::string("en")));
}

const InstalledAddon* AddonHost::InstalledLocked(const std::string& id) const {
    for (const InstalledAddon& a : installed_)
        if (a.manifest.id == id) return &a;
    return nullptr;
}

std::vector<InstalledAddon> AddonHost::Installed() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return installed_;
}

std::vector<AddonListing> AddonHost::List() const {
    std::vector<AddonListing> out;
    JsonValue                 stored;
    std::vector<AddonDevLink> links;
    const bool dev_on = dev_enabled_ && dev_enabled_();  // reads the config: not under mutex_
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const InstalledAddon& a : installed_) {
            AddonListing entry;
            entry.manifest = a.manifest;
            entry.bundled  = a.bundled;
            out.push_back(std::move(entry));
        }
        if (dev_on) links = dev_links_;
        stored = stored_settings_;
    }
    const size_t installed = out.size();
    // As RunClipAction reads a developer's add-on.
    for (const AddonDevLink& link : links) {
        AddonListing entry;
        entry.dev        = true;
        entry.dev_folder = link.folder;
        std::string                  error;
        std::optional<AddonManifest> m = ReadAddonManifest(link.folder, error, platform_);
        const auto same = std::find_if(out.begin(), out.begin() + installed,
                                       [&](const AddonListing& e) { return m && e.manifest.id == m->id; });
        if (same != out.begin() + installed) {
            error = same->bundled ? "an add-on that comes with Ombra has the same id" : "an installed add-on has the same id";
            m.reset();
        }
        if (m) {
            entry.manifest = std::move(*m);
        } else {
            entry.manifest.id = link.id;
            entry.state       = AddonListState::kBroken;
            entry.error       = error;
        }
        out.push_back(std::move(entry));
    }
    const std::vector<AddonApproval> approvals = LoadAddonApprovals();
    const std::string                language  = language_ ? language_() : std::string("en");
    std::optional<uint64_t>          cs2_started;  // asked once, if an add-on needs it
    for (AddonListing& entry : out) {
        if (entry.state == AddonListState::kBroken) continue;
        const AddonManifest& m    = entry.manifest;
        const AddonKind      kind = entry.bundled ? AddonKind::kBundled : entry.dev ? AddonKind::kDev : AddonKind::kInstalled;
        const std::optional<AddonApproval> approval = AddonApprovalOf(approvals, m, kind);
        const AddonManifest  shown  = LocalizedAddonManifest(m, language);
        const AddonSetting*  missing = MissingRequiredSetting(m, AddonSettingValues(m, stored.Find(m.id)));
        // Outdated first, then AddonApprovalProblem's order, so the row says what a start would.
        if (approval && kind == AddonKind::kInstalled) {
            entry.link    = approval->link;
            entry.source  = approval->source;
            entry.updates = approval->updates;
        }
        if (AddonOutdated(m.api, platform_)) {
            entry.state = AddonListState::kOutdated;
            if (entry.dev) entry.error = DevOutdatedError(m, platform_);
        } else if (!approval)
            entry.state = AddonListState::kNotAllowed;
        else if (approval->disabled)
            entry.state = AddonListState::kCrashed;
        else if (approval->off)
            entry.state = AddonListState::kTurnedOff;
        else if ((m.scopes & ~approval->scopes) != 0 || m.access != approval->access)
            entry.state = AddonListState::kNotAllowed;
        else if (missing)
            entry.state = AddonListState::kNeedsSetting;
        if (missing)
            for (const AddonSetting& s : shown.settings)
                if (s.id == missing->id) entry.missing_setting = s.title;
        if (entry.state == AddonListState::kReady && HasScope(m.scopes, AddonScope::kCs2Data)) {
            if (!cs2_started) cs2_started = Cs2Started();
            entry.cs2_restart = cs2_->NeedsRestart(m.id, *cs2_started);
        }
        entry.manifest = shown;
    }
    return out;
}

std::vector<AddonClipActions> AddonHost::ClipActions() const {
    std::vector<AddonClipActions> out;
    for (AddonListing& a : List()) {
        if (a.state == AddonListState::kBroken || a.manifest.clip_actions.empty()) continue;
        AddonClipActions entry;
        entry.id      = a.manifest.id;
        entry.name    = a.manifest.name;
        entry.actions = std::move(a.manifest.clip_actions);
        entry.dev     = a.dev;
        entry.state   = a.state == AddonListState::kNotAllowed                                    ? AddonActionsState::kNotAllowed
                        : a.state == AddonListState::kCrashed || a.state == AddonListState::kTurnedOff ? AddonActionsState::kOff
                        : a.state == AddonListState::kNeedsSetting                                ? AddonActionsState::kNeedsSetting
                        : a.state == AddonListState::kOutdated                                    ? AddonActionsState::kOutdated
                                                                                                  : AddonActionsState::kReady;
        out.push_back(std::move(entry));
    }
    return out;
}

bool AddonHost::SetEnabled(const std::string& id, bool enabled, std::string& error) {
    if (!ManifestOf(id)) {
        error = "that add-on isn't installed";
        return false;
    }
    AddonKind kind = AddonKind::kDev;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (const InstalledAddon* a = InstalledLocked(id)) kind = a->Kind();
    }
    {
        std::lock_guard<std::mutex> lock(g_approvals_mutex);
        std::vector<AddonApproval>  approvals = LoadLocked();
        AddonApproval*              it        = ApprovalToChange(approvals, id, kind);
        if (!it) {
            error = "this add-on hasn't been allowed yet";
            return false;
        }
        if (it->off == !enabled && (!enabled || !it->disabled)) return true;
        it->off = !enabled;
        if (enabled) {
            it->disabled = false;
            it->crashed_version.clear();
        }
        if (!SaveLocked(approvals)) {
            error = "couldn't save the add-on's switch";
            return false;
        }
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (enabled) {
            strikes_.erase(id);  // a fresh count of crashes
            std::erase(game_done_, id);
        }
        QueueSyncLocked();
    }
    Log::Info("addons: %s turned %s", id.c_str(), enabled ? "on" : "off");
    return true;
}

bool AddonHost::SetUpdates(const std::string& id, bool on, std::string& error) {
    if (IsDevLinked(id) || !ManifestOf(id)) {  // a developer's add-on has no source to update from
        error = "that add-on isn't installed";
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (const InstalledAddon* a = InstalledLocked(id); a && a->bundled) {
            error = kAddonBundledError;
            return false;
        }
    }
    std::lock_guard<std::mutex> lock(g_approvals_mutex);
    std::vector<AddonApproval>  approvals = LoadLocked();
    AddonApproval*              it        = ApprovalToChange(approvals, id, AddonKind::kInstalled);
    if (!it) {
        error = "this add-on hasn't been allowed yet";
        return false;
    }
    if (it->updates == on) return true;
    it->updates = on;
    if (!SaveLocked(approvals)) {
        error = "couldn't save the add-on's update choice";
        return false;
    }
    Log::Info("addons: %s updates by itself: %s", id.c_str(), on ? "on" : "off");
    return true;
}

bool AddonHost::Busy(const std::string& id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return BusyLocked(id);
}

bool AddonHost::BusyLocked(const std::string& id) const {
    return std::any_of(starting_.begin(), starting_.end(), [&](const auto& s) { return s.first == id; }) ||
           std::any_of(runs_.begin(), runs_.end(), [&](const std::unique_ptr<Run>& r) { return r->id == id; });
}

const char* AddonHost::BusyErrorLocked(const std::string& id) const {
    const bool game =
        std::any_of(starting_.begin(), starting_.end(), [&](const auto& s) { return s.first == id && s.second; }) ||
        std::any_of(runs_.begin(), runs_.end(), [&](const std::unique_ptr<Run>& r) {
            return r->id == id && r->game_session && r->game_session != kNoGameSession;
        });
    return game ? "it's running with your game: turn it off first, or close the game"
                : "it's running: wait for it to end, or cancel it";
}

std::optional<AddonInstallOffer> AddonHost::OfferInstall(const std::wstring& folder, std::string& error,
                                                         const std::string& source, const std::string& link) {
    std::error_code ec;
    if (!fs::path(folder).is_absolute() || !fs::is_directory(folder, ec)) {
        error = "that folder can't be found";
        return std::nullopt;
    }
    // A folder that isn't an add-on isn't copied. The copy is read again: it is what installs.
    const std::optional<AddonManifest> source_manifest = ReadAddonManifest(folder, error, platform_);
    if (!source_manifest) return std::nullopt;
    if (AddonOutdated(source_manifest->api, platform_)) {
        error = kAddonOutdatedError;
        return std::nullopt;
    }
    const std::wstring staging = AddonStagingRoot();
    Offer              offer;
    offer.token = RandomToken();
    offer.source = source;
    offer.link   = link;
    if (staging.empty() || offer.token.empty()) {
        error = "couldn't make room for the add-on";
        return std::nullopt;
    }
    offer.dir       = staging + L"\\" + WideFromUtf8(offer.token);
    const auto fail = [&]() -> std::optional<AddonInstallOffer> {
        RemoveFolder(offer.dir);
        return std::nullopt;
    };
    fs::create_directories(offer.dir, ec);
    if (ec) {
        error = "couldn't make room for the add-on";
        Log::Warn("addons: install: can't make %ls (%s)", offer.dir.c_str(), ec.message().c_str());
        return fail();
    }
    if (!CopyAddonFolder(folder, offer.dir, AddonFolderSource::kInstall, error)) return fail();
    std::optional<AddonManifest> m = ReadAddonManifest(offer.dir, error, platform_);
    if (!m) return fail();
    if (AddonOutdated(m->api, platform_)) {
        error = kAddonOutdatedError;
        return fail();
    }
    for (const std::string& w : m->warnings) Log::Warn("addons: install: %s: %s", m->id.c_str(), w.c_str());
    std::error_code    entry_ec;
    const std::wstring entry = offer.dir + L"\\" + WideFromUtf8(m->entry);
    if (fs::is_regular_file(entry, entry_ec)) offer.entry_sha256 = Sha256File(entry);
    if (offer.entry_sha256.empty()) {
        error = "its entry, " + m->entry + ", isn't in the folder";
        return fail();
    }

    AddonInstallOffer            out;
    std::optional<AddonManifest> installed;  // the version it replaces
    std::vector<std::wstring>    dropped;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (std::any_of(dev_links_.begin(), dev_links_.end(), [&](const AddonDevLink& l) { return l.id == m->id; })) {
            error = "a developer's add-on is linked as \"" + m->id + "\": unlink it first";
            return fail();
        }
        for (const InstalledAddon& a : installed_) {
            if (a.manifest.id != m->id) continue;
            if (a.bundled) {
                error = kAddonBundledError;
                return fail();
            }
            if (a.manifest.version >= m->version) {
                error = a.manifest.version == m->version
                            ? "version " + AddonVersionText(m->version) + " is already installed"
                            : "a newer version (" + AddonVersionText(a.manifest.version) + ") is installed";
                return fail();
            }
            out.replaces = a.manifest.version;
            installed    = a.manifest;
        }
        offer.manifest = *m;
        offers_.push_back(offer);
        while (offers_.size() > kAddonOffersMax) {
            dropped.push_back(offers_.front().dir);
            offers_.pop_front();
        }
    }
    for (const std::wstring& dir : dropped) RemoveFolder(dir);

    // What the installed version was allowed; an update asks only for what's beyond it.
    out.new_scopes      = m->scopes;
    out.new_full_access = m->access == AddonAccess::kFull;
    out.new_games       = RunsWithMoreGames(*m, installed ? &*installed : nullptr);
    if (out.replaces) {
        for (const AddonApproval& a : LoadAddonApprovals()) {
            if (a.id != m->id || a.Kind() != AddonKind::kInstalled) continue;
            out.new_scopes      = m->scopes & ~a.scopes;
            out.new_full_access = m->access == AddonAccess::kFull && a.access != AddonAccess::kFull;
        }
    }
    out.token    = offer.token;
    out.manifest = LocalizedAddonManifest(*m, language_ ? language_() : std::string("en"));
    Log::Info("addons: install: offered %s %s from %ls", m->id.c_str(), AddonVersionText(m->version).c_str(),
              folder.c_str());
    return out;
}

void AddonHost::DropOffer(const std::string& token) {
    std::wstring dir;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = std::find_if(offers_.begin(), offers_.end(), [&](const Offer& o) { return o.token == token; });
        if (it == offers_.end()) return;
        dir = it->dir;
        offers_.erase(it);
    }
    RemoveFolder(dir);
}

bool AddonHost::Install(const std::string& token, std::string& id, std::string& error) {
    std::vector<std::wstring> remove;  // after the lock: old versions, a refused copy
    bool                      ok = false;
    {
        // All under the lock, as LinkDev: a start, another install or a link of the same id waits.
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = std::find_if(offers_.begin(), offers_.end(), [&](const Offer& o) { return o.token == token; });
        if (it == offers_.end()) {
            error = "that add-on is no longer waiting to install: pick its folder again";
            return false;
        }
        if (BusyLocked(it->manifest.id)) {
            error = BusyErrorLocked(it->manifest.id);
            return false;  // the offer stays for another try
        }
        const Offer offer = std::move(*it);
        offers_.erase(it);
        const AddonManifest& m = offer.manifest;
        bool       refused = false;
        const auto refuse  = [&](std::string why) {
            error   = std::move(why);
            refused = true;
            remove.push_back(offer.dir);
        };
        const auto installed = std::find_if(installed_.begin(), installed_.end(),
                                            [&](const InstalledAddon& a) { return a.manifest.id == m.id; });
        const std::wstring id_dir = AddonsRoot() + L"\\" + WideFromUtf8(m.id);
        const std::wstring target = id_dir + L"\\" + WideFromUtf8(AddonVersionText(m.version));
        const std::wstring entry  = offer.dir + L"\\" + WideFromUtf8(m.entry);
        std::error_code    ec;
        if (std::any_of(dev_links_.begin(), dev_links_.end(), [&](const AddonDevLink& l) { return l.id == m.id; })) {
            refuse("a developer's add-on is linked as \"" + m.id + "\": unlink it first");
        } else if (installed != installed_.end() && installed->manifest.version >= m.version) {
            refuse("version " + AddonVersionText(installed->manifest.version) + " is installed already");
        } else if (Sha256File(entry) != offer.entry_sha256) {
            refuse("the add-on changed since it was shown: pick its folder again");
        } else {
            // A folder of this version the scan skipped (an invalid manifest) is in the way.
            fs::remove_all(target, ec);
            fs::create_directories(id_dir, ec);
            if (!MoveFileExW(offer.dir.c_str(), target.c_str(), 0)) {
                Log::Warn("addons: install: can't move %ls to %ls (%lu)", offer.dir.c_str(), target.c_str(), GetLastError());
                refuse("couldn't install the add-on");
            }
        }
        if (!refused) {
            // The user's switch and update pick carry over to the new version; a turn-off after
            // crashing doesn't.
            AddonApproval a;
            a.id           = m.id;
            a.entry_sha256 = offer.entry_sha256;
            a.source       = offer.source;
            a.link         = offer.link;
            a.scopes       = m.scopes;
            a.access       = m.access;
            for (const AddonApproval& old : LoadAddonApprovals())
                if (old.id == m.id && old.Kind() == AddonKind::kInstalled) {
                    a.off     = old.off;
                    a.updates = old.updates;
                }
            if (!SaveApproval(std::move(a), error)) {
                // Not left installed without its permission: back where it waited, then gone.
                if (!MoveFileExW(target.c_str(), offer.dir.c_str(), 0)) remove.push_back(target);
                else remove.push_back(offer.dir);
            } else {
                InstalledAddon addon;
                addon.manifest   = m;
                addon.dir        = target;
                addon.entry_path = target + L"\\" + WideFromUtf8(m.entry);
                if (installed != installed_.end()) {
                    for (const fs::directory_entry& old : fs::directory_iterator(id_dir, ec))
                        if (old.path().wstring() != target) remove.push_back(old.path().wstring());
                    *installed = std::move(addon);
                } else {
                    installed_.insert(std::lower_bound(installed_.begin(), installed_.end(), m.id,
                                                       [](const InstalledAddon& a, const std::string& v) {
                                                           return a.manifest.id < v;
                                                       }),
                                      std::move(addon));
                }
                strikes_.erase(m.id);
                std::erase(game_done_, m.id);
                QueueSyncLocked();
                id = m.id;
                ok = true;
                Log::Info("addons: install: installed %s %s", m.id.c_str(), AddonVersionText(m.version).c_str());
            }
        }
    }
    for (const std::wstring& dir : remove) RemoveFolder(dir);
    return ok;
}

bool AddonHost::Uninstall(const std::string& id, std::string& error) {
    std::wstring moved;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = std::find_if(installed_.begin(), installed_.end(),
                                     [&](const InstalledAddon& a) { return a.manifest.id == id; });
        if (it == installed_.end()) {
            error = "that add-on isn't installed";
            return false;
        }
        if (it->bundled) {
            error = "that add-on comes with Ombra: turn it off instead";
            return false;
        }
        if (BusyLocked(id)) {
            error = BusyErrorLocked(id);
            return false;
        }
        // Moved out in one step, so it is either all there or gone from the add-ons root; deleting
        // what was moved may then take a while, or fail on a file something holds.
        const std::wstring staging = AddonStagingRoot();
        const std::string  token   = RandomToken();
        std::error_code    ec;
        if (!staging.empty()) fs::create_directories(staging, ec);
        if (staging.empty() || token.empty() || ec) {
            error = "couldn't remove the add-on";
            return false;
        }
        moved = staging + L"\\removed-" + WideFromUtf8(token);
        const std::wstring id_dir = AddonsRoot() + L"\\" + WideFromUtf8(id);
        if (!MoveFileExW(id_dir.c_str(), moved.c_str(), 0)) {
            const DWORD e = GetLastError();
            Log::Warn("addons: uninstall: can't move %ls (%lu)", id_dir.c_str(), e);
            error = e == ERROR_SHARING_VIOLATION || e == ERROR_ACCESS_DENIED
                        ? "a file of the add-on is in use: close what uses it and try again"
                        : "couldn't remove the add-on";
            return false;
        }
        installed_.erase(it);
        strikes_.erase(id);
        // Under the lock: an install of the same id meanwhile would lose its new permission.
        if (!RemoveApproval(id, AddonKind::kInstalled)) Log::Warn("addons: uninstall: couldn't remove %s's permission", id.c_str());
        // Its sandbox, and the data it kept in it; under the lock too, or a reinstall's first run
        // could make the profile this then deletes. No developer's link has this id (LinkDev
        // refuses an installed id), so no linked add-on shares it.
        if (!DeleteAddonContainer(id)) Log::Warn("addons: uninstall: couldn't remove %s's sandbox", id.c_str());
        QueueSyncLocked();  // its file in CS2's folder, if it had one
    }
    RemoveFolder(moved);
    Log::Info("addons: uninstall: removed %s", id.c_str());
    return true;
}

size_t AddonHost::Running() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return runs_.size();
}

std::vector<AddonRunInfo> AddonHost::Runs() const {
    std::vector<std::shared_ptr<RunState>> states;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const std::unique_ptr<Run>& run : runs_)
            if (!run->game_session) states.push_back(run->state);
    }
    std::vector<AddonRunInfo> out;
    for (const std::shared_ptr<RunState>& s : states) {
        std::lock_guard<std::mutex> lock(s->progress_mutex);
        if (s->ended) continue;
        out.push_back({s->id, s->name, s->action, s->asked, s->fraction, s->text});
    }
    return out;
}

bool AddonHost::Cancel(const std::string& id) {
    std::lock_guard<std::mutex> lock(mutex_);  // keeps the run (and its job) from Exited meanwhile
    for (const std::unique_ptr<Run>& run : runs_) {
        if (run->id != id) continue;
        run->cancelled = true;
        run->process.Terminate(kAddonCancelledExit);
        Log::Info("addons: %s cancelled", id.c_str());
        return true;
    }
    return false;
}

std::shared_ptr<AddonHost::RunState> AddonHost::StateOf(uint64_t run_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = states_.find(run_id);
    return it == states_.end() ? nullptr : it->second;
}

std::wstring AddonHost::EndState(RunState& state) {
    std::lock_guard<std::mutex> lock(state.mutex);
    state.ended = true;
    // The export first: it may still write the file Abandon deletes.
    if (state.exporter_job) {
        TerminateJobObject(state.exporter_job, ERROR_PROCESS_ABORTED);
        CloseHandle(std::exchange(state.exporter_job, nullptr));
    }
    if (state.exporter) {
        WaitForSingleObject(state.exporter, 5000);  // its handle to the file closes with it
        CloseHandle(std::exchange(state.exporter, nullptr));
    }
    state.derived.Abandon();
    state.busy.reset();
    if (state.process) CloseHandle(std::exchange(state.process, nullptr));
    return state.written;
}

JsonValue AddonHost::ClipRead(uint64_t run_id, const JsonValue&) {
    const std::shared_ptr<RunState> state = StateOf(run_id);
    if (!state) return Refused("not_allowed", "this connection has no clip");
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->ended) return Refused("not_allowed", "this run has ended");
    if (state->clip.empty()) return Refused("not_allowed", kNoClipError);
    // Read sharing only: nothing writes, renames or deletes the clip while the add-on reads it.
    const HANDLE file = CreateFileW(state->clip.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        Log::Warn("addons: %s couldn't open its clip (%lu)", state->id.c_str(), GetLastError());
        return Refused("failed", "the clip can't be opened");
    }
    const uint64_t handle = HandOver(file, state->process, FILE_GENERIC_READ);
    if (!handle) return Refused("failed", "the clip couldn't be handed over");
    const ClipInfo& info = state->info;
    JsonValue       resp = JsonValue::MakeObject();
    resp.Set("path", JsonValue::MakeStr(NarrowUtf8(state->clip)));
    resp.Set("handle", JsonValue::MakeNum(static_cast<double>(handle)));
    resp.Set("codec", JsonValue::MakeStr(VideoCodecName(info.codec)));
    resp.Set("width", JsonValue::MakeNum(info.picture_width));
    resp.Set("height", JsonValue::MakeNum(info.picture_height));
    resp.Set("fps", JsonValue::MakeNum(info.fps));
    resp.Set("duration", JsonValue::MakeNum(info.duration_s));
    JsonValue tracks = JsonValue::MakeArray();
    for (const std::string& name : info.audio_track_names) tracks.arr.push_back(JsonValue::MakeStr(name));
    resp.Set("audio_tracks", std::move(tracks));
    return resp;
}

JsonValue AddonHost::ClipWrite(uint64_t run_id, const JsonValue& req) {
    const std::shared_ptr<RunState> state = StateOf(run_id);
    if (!state) return Refused("not_allowed", "this connection has no clip");
    const JsonValue* label_v = req.Find("label");
    if (label_v && (label_v->type != JsonValue::Type::String || !ValidShownText(label_v->str, kAddonLabelMaxBytes)))
        return Refused("bad_request", "\"label\" must be 1-" + std::to_string(kAddonLabelMaxBytes) +
                                          " bytes of visible text, the word the new clip's name ends in");
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->ended) return Refused("not_allowed", "this run has ended");
    if (state->clip.empty()) return Refused("not_allowed", kNoClipError);
    if (!state->written.empty() || state->derived.Started())
        return Refused("busy", "this run already writes its clip");
    const std::wstring label = ClipTitleForName(WideFromUtf8(label_v ? label_v->str : state->name));
    if (label.empty()) return Refused("bad_request", "\"label\" has nothing a file name can hold");
    HANDLE      writer = INVALID_HANDLE_VALUE;
    std::string error;
    if (!state->derived.Begin(state->clip, label, writer, error)) return Refused("failed", error);
    const uint64_t handle = HandOver(writer, state->process, 0);
    if (!handle) {
        state->derived.Abandon();
        return Refused("failed", "the new file couldn't be handed over");
    }
    JsonValue resp = JsonValue::MakeObject();
    resp.Set("handle", JsonValue::MakeNum(static_cast<double>(handle)));
    return resp;
}

JsonValue AddonHost::ClipWriteFinish(uint64_t run_id, const JsonValue&) {
    const std::shared_ptr<RunState> state = StateOf(run_id);
    if (!state) return Refused("not_allowed", "this connection has no clip");
    // A frame pass: wait for its export to exit (it says "done" just before, so this rarely waits),
    // without the run's lock, which Cancel needs.
    HANDLE exporter = nullptr;
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        if (state->ended) return Refused("not_allowed", "this run has ended");
        if (state->exporter &&
            !DuplicateHandle(GetCurrentProcess(), state->exporter, GetCurrentProcess(), &exporter, SYNCHRONIZE, FALSE, 0))
            return Refused("failed", "the frame pass can't be waited on");
    }
    if (exporter) {
        const DWORD waited = WaitForSingleObject(exporter, kFramePassFinishWaitMs);
        CloseHandle(exporter);
        if (waited != WAIT_OBJECT_0) return Refused("still_open", "the frame pass is still writing the clip");
    }
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->ended) return Refused("not_allowed", "this run has ended");
    if (state->exporter) {
        DWORD code = 1;
        GetExitCodeProcess(state->exporter, &code);
        CloseHandle(std::exchange(state->exporter, nullptr));
        CloseHandle(std::exchange(state->exporter_job, nullptr));
        if (code != 0) {
            Log::Warn("addons: %s's frame pass ended with %lu", state->id.c_str(), code);
            state->derived.Abandon();
            return Refused("failed", "the frame pass failed");
        }
    }
    std::wstring path;
    std::string  error;
    switch (state->derived.Finish(path, error)) {
    case DerivedClip::Result::kDone: break;
    case DerivedClip::Result::kStillOpen: return Refused("still_open", error);
    case DerivedClip::Result::kNotAClip: return Refused("not_a_clip", error);
    case DerivedClip::Result::kFailed: return Refused("failed", error);
    }
    state->written = path;
    Log::Info("addons: %s made %ls", state->id.c_str(), path.c_str());
    JsonValue resp = JsonValue::MakeObject();
    resp.Set("path", JsonValue::MakeStr(NarrowUtf8(path)));
    return resp;
}

JsonValue AddonHost::Progress(uint64_t run_id, const JsonValue& req) {
    const std::shared_ptr<RunState> state = StateOf(run_id);
    if (!state) return Refused("not_allowed", "this connection has no run");
    const JsonValue* fraction = req.Find("fraction");
    const JsonValue* text     = req.Find("text");
    if (fraction && (fraction->type != JsonValue::Type::Number || !(fraction->num >= 0 && fraction->num <= 1)))
        return Refused("bad_request", "\"fraction\" must be a number from 0 to 1");
    if (text && (text->type != JsonValue::Type::String ||
                 (!text->str.empty() && !ValidShownText(text->str, kAddonProgressTextMaxBytes))))
        return Refused("bad_request", "\"text\" must be at most " + std::to_string(kAddonProgressTextMaxBytes) +
                                          " bytes of visible text, or empty");
    std::lock_guard<std::mutex> lock(state->progress_mutex);
    if (state->ended) return Refused("not_allowed", "this run has ended");
    if (fraction) state->fraction = fraction->num;
    if (text) state->text = text->str;
    return JsonValue::MakeObject();
}

JsonValue AddonHost::LogText(uint64_t run_id, const JsonValue& req) {
    const std::shared_ptr<RunState> state = StateOf(run_id);
    if (!state) return Refused("not_allowed", "this connection has no run");
    const JsonValue* text = req.Find("text");
    if (!text || text->type != JsonValue::Type::String) return Refused("bad_request", "\"text\" must be a string");
    const std::vector<std::string> lines = AddonLogLines(text->str);
    {
        std::lock_guard<std::mutex> lock(state->progress_mutex);
        if (state->ended) return Refused("not_allowed", "this run has ended");
        for (const std::string& line : lines) {
            if (state->logged < kAddonLogLinesPerRun) Log::Info("addon %s: %s", state->id.c_str(), line.c_str());
            else if (state->logged == kAddonLogLinesPerRun)
                Log::Info("addon %s: (more lines than Ombra's log keeps for one run)", state->id.c_str());
            ++state->logged;
        }
    }
    if (state->dev) state->dev->Append(lines);
    return JsonValue::MakeObject();
}

JsonValue AddonHost::FailText(uint64_t run_id, const JsonValue& req) {
    const std::shared_ptr<RunState> state = StateOf(run_id);
    if (!state) return Refused("not_allowed", "this connection has no run");
    const JsonValue* text = req.Find("text");
    if (!text || text->type != JsonValue::Type::String || !ValidShownText(text->str, kAddonFailTextMaxBytes))
        return Refused("bad_request", "\"text\" must be 1-" + std::to_string(kAddonFailTextMaxBytes) +
                                          " bytes of visible text, one sentence for the user");
    std::lock_guard<std::mutex> lock(state->progress_mutex);
    if (state->ended) return Refused("not_allowed", "this run has ended");
    state->reason = text->str;
    return JsonValue::MakeObject();
}

uint64_t AddonHost::Cs2Started() const {
    std::optional<Game> game;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        game = cs2_game_;
    }
    if (!game) return 0;
    const HANDLE h = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, game->pid);
    if (!h) return 0;
    FILETIME   created{}, exited{}, kernel{}, user{};
    // An ended process can be opened while anything holds a handle to it.
    const bool known = SameText(ImagePathOf(h), game->exe) && WaitForSingleObject(h, 0) == WAIT_TIMEOUT &&
                       GetProcessTimes(h, &created, &exited, &kernel, &user);
    CloseHandle(h);
    return known ? (static_cast<uint64_t>(created.dwHighDateTime) << 32) | created.dwLowDateTime : 0;
}

JsonValue AddonHost::Cs2Socket(uint64_t run_id) {
    const std::shared_ptr<RunState> state = StateOf(run_id);
    if (!state) return Refused("not_allowed", "this connection has no run");
    const uint64_t cs2_started = Cs2Started();
    bool           off         = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        off = AddonGameSwitchedOff(state->manifest, kCs2Exe, stored_settings_.Find(state->id));
    }
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->ended) return Refused("not_allowed", "this run has ended");
    if (off) return Refused("failed", "Counter-Strike 2 is switched off in this add-on's settings");
    // Its own listening socket would look like another program's.
    if (state->cs2_open) return Refused("bad_request", "this run already has Counter-Strike 2's socket");
    Cs2Data::Handover socket;
    std::string       error;
    if (!cs2_->Listen(state->id, state->pid, cs2_started, socket, error)) {
        Log::Warn("addons: %s gets no Counter-Strike 2 data: %s", state->id.c_str(), error.c_str());
        return Refused("failed", error);
    }
    state->cs2_open = true;
    JsonValue resp = JsonValue::MakeObject();
    resp.Set("socket", JsonValue::MakeStr(socket.socket));
    resp.Set("token", JsonValue::MakeStr(socket.token));
    return resp;
}

JsonValue AddonHost::FramePass(uint64_t run_id, const JsonValue& req) {
    const std::shared_ptr<RunState> state = StateOf(run_id);
    if (!state) return Refused("not_allowed", "this connection has no clip");
    const JsonValue* label_v = req.Find("label");
    if (label_v && (label_v->type != JsonValue::Type::String || !ValidShownText(label_v->str, kAddonLabelMaxBytes)))
        return Refused("bad_request", "\"label\" must be 1-" + std::to_string(kAddonLabelMaxBytes) +
                                          " bytes of visible text, the word the new clip's name ends in");
    if (state->clip.empty()) return Refused("not_allowed", kNoClipError);  // set before the run is served
    const uint32_t   clip_fps = static_cast<uint32_t>(std::lround(state->info.fps));
    const JsonValue* fps_v    = req.Find("fps");
    if (fps_v && (fps_v->type != JsonValue::Type::Number || fps_v->num != std::floor(fps_v->num) || fps_v->num < 1 ||
                  fps_v->num > clip_fps))
        return Refused("bad_request", "\"fps\" must be a whole number from 1 to the clip's " +
                                          std::to_string(clip_fps));
    const uint32_t fps = fps_v ? static_cast<uint32_t>(fps_v->num) : clip_fps;

    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->ended) return Refused("not_allowed", "this run has ended");
    if (!state->written.empty() || state->derived.Started())
        return Refused("busy", "this run already writes its clip");
    const std::wstring label = ClipTitleForName(WideFromUtf8(label_v ? label_v->str : state->name));
    if (label.empty()) return Refused("bad_request", "\"label\" has nothing a file name can hold");

    // Handles the export inherits, and the ones that stay here; all closed on the way out.
    struct Owned {
        HANDLE h = nullptr;
        ~Owned() { if (h && h != INVALID_HANDLE_VALUE) CloseHandle(h); }
    } writer, writer_inherit, pipe_addon, pipe_export, pipe_export_inherit, addon_inherit, job;
    std::string error;
    if (!state->derived.Begin(state->clip, label, writer.h, error)) return Refused("failed", error);
    const auto fail = [&](const char* message) {
        state->derived.Abandon();
        return Refused("failed", message);
    };
    if (!DuplicateHandle(GetCurrentProcess(), writer.h, GetCurrentProcess(), &writer_inherit.h, 0, TRUE,
                         DUPLICATE_SAME_ACCESS) ||
        !DuplicateHandle(GetCurrentProcess(), state->process, GetCurrentProcess(), &addon_inherit.h, 0, TRUE,
                         DUPLICATE_SAME_ACCESS) ||
        // The export's end is the overlapped one: it waits for the add-on's answers with a deadline.
        !MakeAddonConnection(pipe_export.h, pipe_addon.h, error) ||
        !DuplicateHandle(GetCurrentProcess(), pipe_export.h, GetCurrentProcess(), &pipe_export_inherit.h, 0, TRUE,
                         DUPLICATE_SAME_ACCESS)) {
        Log::Warn("addons: %s: frame pass handles failed (%lu)", state->id.c_str(), GetLastError());
        return fail("the frame pass couldn't be set up");
    }

    job.h = CreateJobObjectW(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!job.h || !SetInformationJobObject(job.h, JobObjectExtendedLimitInformation, &limits, sizeof(limits)))
        return fail("the frame pass couldn't be set up");
    HANDLE inherited[] = {writer_inherit.h, addon_inherit.h, pipe_export_inherit.h};
    SIZE_T attr_size   = 0;
    InitializeProcThreadAttributeList(nullptr, 2, 0, &attr_size);
    std::vector<uint8_t> attr_buf(attr_size);
    auto* attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attr_buf.data());
    if (!InitializeProcThreadAttributeList(attrs, 2, 0, &attr_size)) return fail("the frame pass couldn't be set up");
    const bool attrs_set =
        UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherited, sizeof(inherited), nullptr,
                                  nullptr) &&
        UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_JOB_LIST, &job.h, sizeof(job.h), nullptr, nullptr);
    const auto number = [](HANDLE h) { return std::to_wstring(reinterpret_cast<uintptr_t>(h)); };
    // The whole clip (ReencodeClip clamps the end to it).
    const std::wstring end_s = std::to_wstring(state->info.video_offset_s + state->info.duration_s + 1.0);
    std::wstring cmd = L"\"" + exporter_ + L"\" export \"" + state->clip + L"\" \"" + state->derived.TempPath() +
                       L"\" 0 " + end_s + L" --frame-pass " + number(pipe_export_inherit.h) + L" --frame-addon " +
                       number(addon_inherit.h) + L" --frame-fps " + std::to_wstring(fps) + L" --output " +
                       number(writer_inherit.h);
    if (state->dev) cmd += L" --frame-patient";  // a developer's add-on may sit at a breakpoint
    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof(si);
    si.lpAttributeList = attrs;
    PROCESS_INFORMATION pi{};
    const BOOL created = attrs_set && CreateProcessW(exporter_.c_str(), cmd.data(), nullptr, nullptr, TRUE,
                                                     CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT |
                                                         BELOW_NORMAL_PRIORITY_CLASS,
                                                     nullptr, nullptr, &si.StartupInfo, &pi);
    const DWORD spawn_error = GetLastError();
    DeleteProcThreadAttributeList(attrs);
    if (!created) {
        Log::Warn("addons: %s: starting the frame pass (%ls) failed (%lu)", state->id.c_str(), exporter_.c_str(),
                  spawn_error);
        return fail("the frame pass couldn't start");
    }
    CloseHandle(pi.hThread);
    const uint64_t handle = HandOver(std::exchange(pipe_addon.h, nullptr), state->process, 0);
    if (!handle) {
        TerminateJobObject(job.h, ERROR_PROCESS_ABORTED);
        WaitForSingleObject(pi.hProcess, 5000);
        CloseHandle(pi.hProcess);
        return fail("the frame pass couldn't be handed over");
    }
    state->exporter     = pi.hProcess;
    state->exporter_job = std::exchange(job.h, nullptr);
    Log::Info("addons: %s started a frame pass at %u fps (export pid %lu)", state->id.c_str(), fps, pi.dwProcessId);
    JsonValue resp = JsonValue::MakeObject();
    resp.Set("handle", JsonValue::MakeNum(static_cast<double>(handle)));
    return resp;
}

bool AddonHost::RunClipAction(const std::string& id, const std::string& action, const std::wstring& clip,
                              std::string& error) {
    return Start(id, {action, clip, std::nullopt}, error);
}

bool AddonHost::RunForGame(const std::string& id, const std::string& exe, std::string& error) {
    const std::wstring name = WideFromUtf8(exe);
    {
        std::lock_guard<std::mutex> sync(sync_mutex_);  // the port it may ask for, if just linked
        SyncCs2();
    }
    return Start(id, {{}, {}, Game{name, NarrowUtf8(name.substr(0, name.find_last_of(L'.'))), 0, kNoGameSession}}, error);
}

bool AddonHost::Start(const std::string& id, const StartFor& what, std::string& error) {
    const bool          for_game = what.game.has_value();
    const std::wstring& clip     = what.clip;
    std::string         action   = what.action;  // a developer's add-on: empty picks its first
    // The id is reserved in starting_ under the lock; the launch (a hash, a CreateProcess, a clip
    // on a slow drive) runs outside it, so exits and Running() never wait behind it.
    std::optional<InstalledAddon> addon;
    std::wstring                  dev_folder;  // a developer's add-on: its linked folder
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopped_) {
            error = "Ombra is closing";
            return false;
        }
        if (const InstalledAddon* a = InstalledLocked(id)) addon = *a;
        if (!addon)
            for (const AddonDevLink& l : dev_links_)
                if (l.id == id) dev_folder = l.folder;
        if (!addon && dev_folder.empty()) {
            error = "that add-on isn't installed";
            return false;
        }
        if (addon && !for_game && !ClipActionOf(addon->manifest, action)) {
            error = "that add-on has no such clip action";
            return false;
        }
        if (BusyLocked(id)) {
            error = "this add-on is already running";
            return false;
        }
        // Counted apart, so add-ons that run for hours with a game never keep a clip action waiting.
        // Those of the game before, still ending, leave their places to this game's.
        const size_t running =
            std::count_if(runs_.begin(), runs_.end(),
                          [&](const std::unique_ptr<Run>& r) { return (r->game_session != 0) == for_game && !r->stop_at; }) +
            std::count_if(starting_.begin(), starting_.end(), [&](const auto& s) { return s.second == for_game; });
        if (running >= kMaxRunningAddons) {
            error = kTooManyRunningError;
            return false;
        }
        starting_.emplace_back(id, for_game);
    }
    // Every return below drops the reservation; a started run is in runs_ by then (Stop waits for
    // starting_ to empty, so it sees the run).
    struct Reserved {
        AddonHost*         host;
        const std::string& id;
        ~Reserved() {
            std::lock_guard<std::mutex> lock(host->mutex_);
            std::erase_if(host->starting_, [&](const auto& s) { return s.first == id; });  // one per id
            host->ended_.notify_all();
        }
    } reserved{this, id};

    // A developer's add-on: this run's record (its card shows why one didn't start), and its
    // manifest as the folder holds it now.
    std::shared_ptr<DevLog> dev;
    if (!dev_folder.empty()) {
        dev = std::make_shared<DevLog>();
        {
            std::lock_guard<std::mutex> lock(mutex_);
            dev_logs_[id] = dev;
        }
        const auto refuse = [&](std::string why) {
            error = std::move(why);
            std::lock_guard<std::mutex> lock(dev->mutex);
            dev->record.error = error;
            Log::Info("addons: dev: %s not started: %s", id.c_str(), error.c_str());
            return false;
        };
        if (!dev_enabled_ || !dev_enabled_()) return refuse(kAddonDevOffError);
        std::optional<AddonManifest> manifest = ReadAddonManifest(dev_folder, error, platform_);
        if (!manifest) return refuse(error);
        if (manifest->id != id) return refuse("its addon.json now says it is \"" + manifest->id + "\": link the folder again");
        if (!for_game) {
            if (action.empty() && !manifest->clip_actions.empty()) action = manifest->clip_actions.front().id;
            if (!ClipActionOf(*manifest, action)) return refuse("that add-on has no such clip action");
        } else if (!CoversGame(*manifest, what.game->exe)) {
            return refuse("that add-on isn't for that game");
        }
        // Its card and `ombra addon run` show what its manifest lost (an l10n mistake).
        std::vector<std::string> warnings;
        for (const std::string& w : manifest->warnings) warnings.push_back("addon.json: " + w);
        if (!warnings.empty()) dev->Append(warnings);
        addon.emplace();
        addon->dir        = AddonDevSlot(id);
        addon->entry_path = addon->dir + L"\\" + WideFromUtf8(manifest->entry);
        addon->dev_source = dev_folder;
        addon->manifest   = std::move(*manifest);
    }
    const AddonManifest& m = addon->manifest;
    // Every return from here on that a developer's add-on should see on its card.
    const auto failed = [&] {
        if (dev) {
            std::lock_guard<std::mutex> lock(dev->mutex);
            dev->record.error = error;
        }
        return false;
    };

    if (AddonOutdated(m.api, platform_)) {
        error = dev ? DevOutdatedError(m, platform_) : std::string(kAddonOutdatedError);
        Log::Info("addons: %s not started: it is made for API version %d", id.c_str(), m.api);
        return failed();
    }
    auto state = std::make_shared<RunState>();
    if (!for_game) {
        const DWORD attrs = GetFileAttributesW(clip.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY)) {
            error = "that clip can't be found";
            return failed();
        }
        // Only the user's clips: the overlay asks for a path, and an add-on reads and writes beside it.
        state->clip  = ClipInsideRoot(clip, clips_root_ ? clips_root_() : std::wstring());
        state->asked = clip;
        if (state->clip.empty()) {
            error = "that file isn't in Ombra's clips folder";
            return failed();
        }
        if (std::string why; !ReadClipInfo(state->clip, state->info, &why)) {
            Log::Info("addons: %ls isn't a clip (%s)", state->clip.c_str(), why.c_str());
            error = "that file isn't a clip Ombra can read";
            return failed();
        }
        // Checked and claimed in one step: two add-ons started at once can't both have it.
        state->busy.emplace(state->clip);
        if (!state->busy->Alone()) {
            error = "that clip is being edited";
            return failed();
        }
    }
    state->id       = id;
    state->name     = m.name;
    state->action   = action;
    state->dev      = dev;
    state->manifest = m;

    {
        std::unique_lock<std::mutex> lock(mutex_);
        const JsonValue values = AddonSettingValues(m, stored_settings_.Find(id));
        lock.unlock();
        if (const AddonSetting* missing = MissingRequiredSetting(m, values)) {
            error = "set \"" + missing->title + "\" in its settings first";
            Log::Info("addons: %s not started: %s is empty", id.c_str(), missing->id.c_str());
            return failed();
        }
    }

    const std::optional<AddonApproval> approval = AddonApprovalOf(LoadAddonApprovals(), m, addon->Kind());
    if (const char* problem = AddonApprovalProblem(m, approval ? &*approval : nullptr, dev != nullptr)) {
        error = problem;
        if (dev) error += ": link its folder again to allow it";
        Log::Info("addons: %s not started: %s", id.c_str(), problem);
        return failed();
    }
    // A developer's add-on runs from a fresh copy of its folder, its entry unhashed.
    if (dev && !CopyAddonFolder(addon->dev_source, addon->dir, AddonFolderSource::kDeveloper, error)) return failed();
    // One that comes with Ombra sits wherever Ombra was put, where its sandbox may not be let in.
    if (addon->bundled && AddonNeedsFolderCopy(*addon)) {
        const std::wstring slot = AddonRunSlot(id);
        if (slot.empty()) {
            error = "couldn't make the folder the add-on runs from";
            return failed();
        }
        if (!CopyAddonFolder(addon->dir, slot, AddonFolderSource::kBundled, error)) return failed();
        addon->dir        = slot;
        addon->entry_path = slot + L"\\" + WideFromUtf8(m.entry);
    }

    std::optional<AddonProcess> process = LaunchAddon(*addon, approval->entry_sha256, error);
    if (!process) return failed();

    auto run     = std::make_unique<Run>();
    run->host    = this;
    run->id      = id;
    run->state   = state;
    run->game_session = for_game ? what.game->session : 0;
    run->process = std::move(*process);
    run->wait    = CreateThreadpoolWait(&AddonHost::OnProcessExit, run.get(), nullptr);
    if (!run->wait ||
        !DuplicateHandle(GetCurrentProcess(), run->process.process(), GetCurrentProcess(), &state->process,
                         PROCESS_DUP_HANDLE, FALSE, 0)) {
        error = "couldn't start the add-on";
        if (run->wait) CloseThreadpoolWait(run->wait);
        EndState(*state);
        return failed();  // `run` closes the job, which ends the process
    }

    state->pid = run->process.pid();

    PipeCaller caller;
    caller.app          = m.name;
    caller.pid          = state->pid;
    caller.exe          = addon->entry_path;
    caller.addon        = id;
    caller.addon_scopes = m.scopes;
    caller.addon_dev    = dev != nullptr;
    caller.addon_run    = JsonValue::MakeObject();
    if (for_game) {  // which game, not where it is installed
        caller.addon_run.Set("trigger", JsonValue::MakeStr("game"));
        caller.addon_run.Set("game", JsonValue::MakeStr(NarrowUtf8(ExeNameOf(what.game->exe))));
        caller.addon_run.Set("name", JsonValue::MakeStr(what.game->name));
    } else {
        caller.addon_run.Set("trigger", JsonValue::MakeStr("clip_action"));
        caller.addon_run.Set("action", JsonValue::MakeStr(action));
        if (HasScope(m.scopes, AddonScope::kClipRead))
            caller.addon_run.Set("path", JsonValue::MakeStr(NarrowUtf8(state->clip)));
    }
    {
        // In place before the connection is served: its first request may come at once.
        std::lock_guard<std::mutex> lock(mutex_);
        run->run_id = caller.addon_run_id = next_run_id_++;
        states_[run->run_id] = state;
    }
    if (!serve_(run->process.TakePipe(), std::move(caller))) {
        error = "Ombra couldn't talk to the add-on";
        CloseThreadpoolWait(run->wait);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            states_.erase(run->run_id);
        }
        run->process.Close();
        EndState(*state);
        return failed();
    }
    if (dev) {
        std::lock_guard<std::mutex> lock(dev->mutex);
        dev->record.running = true;
    }
    std::lock_guard<std::mutex> lock(mutex_);  // before the wait: its callback looks the run up
    SetThreadpoolWait(run->wait, run->process.process(), nullptr);
    runs_.push_back(std::move(run));
    return true;
}

void CALLBACK AddonHost::OnProcessExit(PTP_CALLBACK_INSTANCE, void* context, PTP_WAIT, TP_WAIT_RESULT) {
    Run* run = static_cast<Run*>(context);
    run->host->Exited(run);
}

void AddonHost::Exited(Run* run) {
    std::unique_ptr<Run> owned;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = std::find_if(runs_.begin(), runs_.end(),
                                     [&](const std::unique_ptr<Run>& r) { return r.get() == run; });
        if (it == runs_.end()) return;  // Stop took it, and ends it
        owned = std::move(*it);
        runs_.erase(it);
        states_.erase(owned->run_id);
        ++ending_;
        // Not started again for this game, until a crash below says it may be.
        if (owned->game_session && !owned->stop_at && game_ && game_->session == owned->game_session)
            game_done_.push_back(owned->id);
    }
    // Stop waits for this: past here the run is no longer in runs_, but `this` is still used.
    struct Done {
        AddonHost* host;
        ~Done() {
            std::lock_guard<std::mutex> lock(host->mutex_);
            if (--host->ending_ == 0) host->ended_.notify_all();
        }
    } done{this};
    AddonRunEnd end;
    GetExitCodeProcess(owned->process.process(), &end.exit_code);
    // Cancelled only if the cancel ended it: a run that crashed just before still counts its strike.
    end.cancelled = owned->cancelled && end.exit_code == kAddonCancelledExit;
    end.crashed   = !end.cancelled && AddonExitIsCrash(end.exit_code);
    end.game      = owned->game_session != 0;
    // Its game ended: however it left, that is no failure to tell of.
    if (owned->stop_at && !end.crashed) end.cancelled = true;
    const std::shared_ptr<DevLog> dev = owned->state->dev;
    if (end.cancelled) {
        Log::Info("addons: %s ended (%s)", owned->id.c_str(), owned->stop_at ? "with its game" : "cancelled");
    } else if (end.crashed) {
        end.disabled = !dev && Strike(owned->id);  // a developer's add-on is expected to crash
        Log::Warn("addons: %s crashed (0x%08lX)%s", owned->id.c_str(), end.exit_code,
                  end.disabled ? " repeatedly: turned off" : "");
    } else if (end.exit_code != 0) {
        Log::Info("addons: %s failed (exit %lu)", owned->id.c_str(), end.exit_code);
    } else {
        Log::Info("addons: %s finished", owned->id.c_str());
    }
    // From its own callback, the wait is freed once this returns. Closing the job ends anything
    // the add-on left running, which may hold its end of the connection open.
    CloseThreadpoolWait(owned->wait);
    owned->process.Close();
    end.written = EndState(*owned->state);
    end.name    = owned->state->name;
    if (!end.cancelled && !end.crashed && end.exit_code != 0) {
        std::lock_guard<std::mutex> lock(owned->state->progress_mutex);  // ended now: no fail changes it
        end.reason = owned->state->reason;
    }
    if (!end.reason.empty()) Log::Info("addons: %s said: %s", owned->id.c_str(), end.reason.c_str());
    if (dev) {
        std::lock_guard<std::mutex> lock(dev->mutex);
        dev->record.running   = false;
        dev->record.ended     = true;
        dev->record.exit_code = end.exit_code;
        dev->record.crashed   = end.crashed;
        dev->record.cancelled = end.cancelled;
        dev->record.reason    = end.reason;
        dev->record.written   = end.written;
    }
    if (!end.game) ended_runs_.fetch_add(1);  // after EndState: a list taken on seeing it has the clip in place
    // A developer's add-on has no strikes to stop it, so its crash ends it for this game.
    const bool again = end.game && end.crashed && !end.disabled && !dev;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (again) std::erase(game_done_, owned->id);
        QueueSyncLocked();  // also a clip action's end: its add-on may be one the game waits for
    }
    if (on_end_ && !again) on_end_(owned->id, end);
}

void AddonHost::SetGame(const std::wstring& exe, const std::string& name, DWORD pid) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopped_) return;
    if (const ULONGLONG at = cs2_retry_at_; at && GetTickCount64() >= at) QueueSyncLocked();
    if (exe.empty()) {
        // Its process is waited on; one that couldn't be opened is looked at when the focus moves.
        if (game_ && game_unwatched_) QueueSyncLocked();
        return;
    }
    if (game_ && game_->pid == pid && SameText(game_->exe, exe)) return;
    game_ = Game{exe, name, pid, ++game_sessions_};
    if (SameText(ExeNameOf(exe), WideFromUtf8(kCs2Exe))) cs2_game_ = game_;
    game_done_.clear();
    QueueSyncLocked();
}

void AddonHost::DevSwitched() {
    std::lock_guard<std::mutex> lock(mutex_);
    QueueSyncLocked();
}

void AddonHost::QueueSyncLocked() {
    if (stopped_) return;
    // Nothing is made or queued while no add-on has the trigger or a file in CS2's folder (a linked
    // one's manifest isn't kept).
    const bool any = !dev_links_.empty() || cs2_->HasRecords() ||
                     std::any_of(installed_.begin(), installed_.end(), [](const InstalledAddon& a) {
                         return HasTrigger(a.manifest.triggers, AddonTrigger::kGame) ||
                                HasScope(a.manifest.scopes, AddonScope::kCs2Data);
                     }) ||
                     std::any_of(runs_.begin(), runs_.end(), [](const std::unique_ptr<Run>& r) { return r->game_session != 0; });
    if (!any) return;
    if (!sync_work_) sync_work_ = CreateThreadpoolWork(&AddonHost::OnSync, this, nullptr);
    if (!game_wait_) game_wait_ = CreateThreadpoolWait(&AddonHost::OnGameExit, this, nullptr);
    if (!stop_timer_) stop_timer_ = CreateThreadpoolTimer(&AddonHost::OnStopTimer, this, nullptr);
    if (!sync_work_ || !game_wait_ || !stop_timer_) {
        Log::Warn("addons: no thread pool: game add-ons won't start");
        return;
    }
    SubmitThreadpoolWork(sync_work_);
}

void CALLBACK AddonHost::OnSync(PTP_CALLBACK_INSTANCE, void* context, PTP_WORK) {
    static_cast<AddonHost*>(context)->SyncGames();
}

void CALLBACK AddonHost::OnGameExit(PTP_CALLBACK_INSTANCE, void* context, PTP_WAIT, TP_WAIT_RESULT) {
    AddonHost*                  host = static_cast<AddonHost*>(context);
    std::lock_guard<std::mutex> lock(host->mutex_);
    host->QueueSyncLocked();
}

bool AddonHost::GameAlive(const Game& game) {
    if (game_process_session_ != game.session) {
        CloseGame();
        game_process_session_ = game.session;
        // The process may be gone, and its id another's, by now.
        HANDLE h = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, game.pid);
        if (h && !SameText(ImagePathOf(h), game.exe)) {
            CloseHandle(h);
            return false;
        }
        game_process_   = h;
        game_unwatched_ = !h;
        if (h) SetThreadpoolWait(game_wait_, h, nullptr);
        else Log::Info("addons: the game's process can't be waited on (%lu)", GetLastError());
    }
    if (game_process_) return WaitForSingleObject(game_process_, 0) == WAIT_TIMEOUT;
    if (!game_unwatched_) return false;
    const HANDLE h     = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, game.pid);
    const bool   alive = h && SameText(ImagePathOf(h), game.exe);
    if (h) CloseHandle(h);
    return alive;
}

void AddonHost::CloseGame() {
    if (game_process_) {
        SetThreadpoolWait(game_wait_, nullptr, nullptr);
        WaitForThreadpoolWaitCallbacks(game_wait_, TRUE);
        CloseHandle(std::exchange(game_process_, nullptr));
    }
    game_unwatched_       = false;
    game_process_session_ = 0;
}

void AddonHost::SyncCs2() {
    std::vector<std::pair<AddonManifest, AddonKind>> asking;
    std::vector<AddonDevLink>                        links;
    JsonValue                                        stored;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopped_) return;
        for (const InstalledAddon& a : installed_)
            if (HasScope(a.manifest.scopes, AddonScope::kCs2Data)) asking.emplace_back(a.manifest, a.Kind());
        links  = dev_links_;
        stored = stored_settings_;
    }
    if (!links.empty() && dev_enabled_ && dev_enabled_()) {
        for (const AddonDevLink& l : links) {
            std::string                  why;
            std::optional<AddonManifest> m = ReadAddonManifest(l.folder, why, platform_);
            if (m && m->id == l.id && HasScope(m->scopes, AddonScope::kCs2Data))
                asking.emplace_back(std::move(*m), AddonKind::kDev);
        }
    }
    cs2_retry_at_ = 0;
    if (asking.empty() && !cs2_->HasRecords()) return;
    const std::vector<AddonApproval> approvals = LoadAddonApprovals();
    std::vector<std::string>         ids;
    for (const auto& [m, kind] : asking) {
        if (AddonGameSwitchedOff(m, kCs2Exe, stored.Find(m.id))) continue;
        const std::optional<AddonApproval> approval = AddonApprovalOf(approvals, m, kind);
        if (!AddonOutdated(m.api, platform_) &&
            !AddonApprovalProblem(m, approval ? &*approval : nullptr, kind == AddonKind::kDev))
            ids.push_back(m.id);
    }
    if (!cs2_->Sync(ids)) cs2_retry_at_ = GetTickCount64() + cs2_retry_ms_;
}

void AddonHost::SyncGames() {
    std::lock_guard<std::mutex> sync(sync_mutex_);
    SyncCs2();
    std::optional<Game>                              game;
    std::vector<std::pair<AddonManifest, AddonKind>> covering;  // the add-ons whose "games" name it
    std::vector<AddonDevLink>                        links;
    JsonValue                                        stored;
    bool                                             running = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopped_) return;
        game = game_;
        if (game) {
            for (const InstalledAddon& a : installed_)
                if (CoversGame(a.manifest, game->exe)) covering.emplace_back(a.manifest, a.Kind());
            links  = dev_links_;
            stored = stored_settings_;
        }
        running = std::any_of(runs_.begin(), runs_.end(), [](const std::unique_ptr<Run>& r) { return r->game_session != 0; });
    }
    if (!links.empty() && dev_enabled_ && dev_enabled_()) {
        for (const AddonDevLink& l : links) {
            std::string                  why;
            std::optional<AddonManifest> m = ReadAddonManifest(l.folder, why, platform_);
            if (m && m->id == l.id && CoversGame(*m, game->exe)) covering.emplace_back(std::move(*m), AddonKind::kDev);
        }
    }
    if (game && !covering.empty() && !GameAlive(*game)) {
        covering.clear();
        std::lock_guard<std::mutex> lock(mutex_);
        if (game_ && game_->session == game->session) {
            game_.reset();
            game_done_.clear();
        }
    }
    if (covering.empty()) CloseGame();
    if (covering.empty() && !running) return;

    std::vector<std::string> wanted;
    if (!covering.empty()) {
        const std::vector<AddonApproval> approvals = LoadAddonApprovals();
        const std::string                exe       = NarrowUtf8(ExeNameOf(game->exe));
        for (const auto& [m, kind] : covering) {
            if (AddonGameSwitchedOff(m, exe, stored.Find(m.id))) continue;
            const std::optional<AddonApproval> approval = AddonApprovalOf(approvals, m, kind);
            if (!AddonOutdated(m.api, platform_) &&
                !AddonApprovalProblem(m, approval ? &*approval : nullptr, kind == AddonKind::kDev))
                wanted.push_back(m.id);
        }
    }
    std::vector<std::string> start;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const std::unique_ptr<Run>& run : runs_) {
            if (!run->game_session || run->game_session == kNoGameSession) continue;
            const bool keep = game && run->game_session == game->session &&
                              std::find(wanted.begin(), wanted.end(), run->id) != wanted.end();
            if (!keep) EndGameRunLocked(*run);
        }
        for (const std::string& id : wanted)  // one that is still ending starts from its Exited
            if (!BusyLocked(id) && std::find(game_done_.begin(), game_done_.end(), id) == game_done_.end())
                start.push_back(id);
    }
    for (const std::string& id : start) {
        std::string error;
        if (Start(id, {{}, {}, game}, error)) {
            Log::Info("addons: %s started for %ls", id.c_str(), ExeNameOf(game->exe).c_str());
            continue;
        }
        Log::Warn("addons: %s not started for %ls: %s", id.c_str(), ExeNameOf(game->exe).c_str(), error.c_str());
        if (error == kTooManyRunningError) continue;  // the next one to end makes room
        std::lock_guard<std::mutex> lock(mutex_);
        if (!BusyLocked(id) && game_ && game_->session == game->session) game_done_.push_back(id);
    }
}

void AddonHost::EndGameRunLocked(Run& run) {
    if (run.stop_at) return;
    run.stop_at = GetTickCount64() + kAddonStopGraceMs;
    if (events_) events_->PublishToAddon(run.id, "stopping", JsonValue::MakeObject());
    ArmStopTimerLocked();
}

void AddonHost::ArmStopTimerLocked() {
    ULONGLONG first = kStopDone;
    for (const std::unique_ptr<Run>& run : runs_)
        if (run->stop_at) first = (std::min)(first, run->stop_at);
    if (first == kStopDone) return;
    const ULONGLONG now = GetTickCount64();
    const ULONGLONG ms  = first > now ? first - now : 0;
    ULARGE_INTEGER  due{};
    due.QuadPart = static_cast<ULONGLONG>(-(static_cast<LONGLONG>(ms) * 10000));
    FILETIME at{due.LowPart, due.HighPart};
    SetThreadpoolTimer(stop_timer_, &at, 0, 0);
}

void CALLBACK AddonHost::OnStopTimer(PTP_CALLBACK_INSTANCE, void* context, PTP_TIMER) {
    AddonHost*                  host = static_cast<AddonHost*>(context);
    std::lock_guard<std::mutex> lock(host->mutex_);
    if (host->stopped_) return;
    const ULONGLONG now = GetTickCount64();
    for (const std::unique_ptr<Run>& run : host->runs_) {
        if (!run->stop_at || run->stop_at == kStopDone || now + 16 < run->stop_at) continue;  // 16: the tick's own step
        run->process.Terminate(kAddonCancelledExit);
        run->stop_at = kStopDone;
    }
    host->ArmStopTimerLocked();
}

bool AddonHost::Strike(const std::string& id) {
    AddonKind   kind = AddonKind::kInstalled;
    std::string version;
    {
        std::lock_guard<std::mutex>   lock(mutex_);
        std::deque<ULONGLONG>&        times = strikes_[id];
        const ULONGLONG               now   = GetTickCount64();
        while (!times.empty() && now - times.front() > kAddonStrikeWindowMs) times.pop_front();
        times.push_back(now);
        if (times.size() < static_cast<size_t>(kAddonStrikes)) return false;
        if (const InstalledAddon* a = InstalledLocked(id)) {
            kind    = a->Kind();
            version = AddonVersionText(a->manifest.version);
        }
    }
    {
        std::lock_guard<std::mutex> lock(g_approvals_mutex);
        std::vector<AddonApproval>  approvals = LoadLocked();
        if (AddonApproval* a = ApprovalToChange(approvals, id, kind)) {
            a->disabled = true;
            if (a->bundled) a->crashed_version = version;
        }
        if (!SaveLocked(approvals)) {
            Log::Warn("addons: %s couldn't be turned off; its crashes still count", id.c_str());
            return false;
        }
    }
    std::lock_guard<std::mutex> lock(mutex_);
    strikes_.erase(id);
    return true;
}

void AddonHost::Stop() {
    std::vector<std::unique_ptr<Run>> runs;
    {
        std::unique_lock<std::mutex> lock(mutex_);
        stopped_ = true;
        // Exits already being reported, and launches under way (each ends in runs_ or not at all).
        ended_.wait(lock, [&] { return ending_ == 0 && starting_.empty(); });
        runs = std::move(runs_);
        runs_.clear();
        states_.clear();
        game_.reset();
    }
    // stopped_ lets nothing be queued any more; what already was finds it set.
    if (sync_work_) WaitForThreadpoolWorkCallbacks(sync_work_, TRUE);
    if (stop_timer_) {
        SetThreadpoolTimer(stop_timer_, nullptr, 0, 0);
        WaitForThreadpoolTimerCallbacks(stop_timer_, TRUE);
    }
    {
        std::lock_guard<std::mutex> sync(sync_mutex_);
        CloseGame();
    }
    // Not under mutex_: a callback already running waits on it, then finds its run gone.
    for (std::unique_ptr<Run>& run : runs) {
        SetThreadpoolWait(run->wait, nullptr, nullptr);
        WaitForThreadpoolWaitCallbacks(run->wait, TRUE);
        CloseThreadpoolWait(run->wait);
        run->process.Close();
        EndState(*run->state);
        Log::Info("addons: ended %s", run->id.c_str());
    }
}

}  // namespace ombra
