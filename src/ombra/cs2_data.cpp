#include "ombra/cs2_data.h"
#include "ombra/cs2_data_platform.h"

#include "ombra/addon_manifest.h"
#include "ombra/files.h"
#include "ombra/game_library.h"
#include "ombra/json.h"
#include "ombra/log.h"
#include "ombra/paths.h"
#include "ombra/util.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <ratio>
#include <sstream>

namespace ombra {

namespace {

namespace fs = std::filesystem;
using cs2_data_detail::kFirstPort;
using cs2_data_detail::LoopbackPort;

constexpr uint16_t  kPortsTried     = 100;
constexpr uintmax_t kRecordMaxBytes = 256 * 1024;
// A file written this soon after CS2's process began was there when CS2 read its folder (100 ms;
// also the two clocks' steps).
constexpr uint64_t  kReadAfterStart = 100 * 10'000;

bool IsHex(const std::string& s) {
    return !s.empty() && s.find_first_not_of("0123456789abcdef") == std::string::npos;
}

std::string ReadAll(const std::wstring& path) {
    std::ifstream      in(fs::path(path), std::ios::binary);
    std::ostringstream text;
    text << in.rdbuf();  // not an istreambuf_iterator: on Linux that throws when `path` is a folder
    return text.str();
}

uint64_t Now() {
    using Ticks = std::chrono::duration<int64_t, std::ratio<1, 10'000'000>>;
    return static_cast<uint64_t>(
        kTicksTo1970 + std::chrono::duration_cast<Ticks>(std::chrono::system_clock::now().time_since_epoch()).count());
}

// When `path` was last written; 0 when it isn't there.
uint64_t WrittenAt(const std::wstring& path) {
    const std::optional<FileFacts> facts = LookAtFile(path);
    return facts ? static_cast<uint64_t>(kTicksTo1970 + facts->written_ns / 100) : 0;
}

// Through a temporary file, so CS2 never reads half of one. False with `why`, the system's error.
bool WriteWhole(const std::wstring& path, const std::string& text, int& why) {
    const std::wstring tmp = path + L".tmp";
    {
        std::ofstream out(fs::path(tmp), std::ios::binary | std::ios::trunc);
        out << text;
        out.close();
        if (!out) {
            why = LastFileError();
            RemoveFile(tmp);
            return false;
        }
    }
    if (RenameOver(tmp, path)) return true;
    why = LastFileError();
    RemoveFile(tmp);
    return false;
}

// True once `path` isn't there.
bool RemoveConfig(const std::wstring& path) {
    if (path.empty() || RemoveFile(path)) return true;
    const int why = LastFileError();
    if (DiskFile(path, DiskFile::Mode::kRead).problem() == DiskFile::Problem::kMissing) return true;
    Log::Warn("cs2: couldn't remove %ls (%d)", path.c_str(), why);
    return false;
}

// CS2's config folder under any of `steam_roots`; empty when it isn't installed.
std::wstring ConfigDir(const std::vector<std::wstring>& steam_roots) {
    for (const std::wstring& root : steam_roots) {
        const std::wstring folder = SteamAppFolder(root, kCs2SteamAppId);
        if (folder.empty()) continue;
        const std::wstring dir = JoinPath(JoinPath(JoinPath(folder, L"game"), L"csgo"), L"cfg");
        std::error_code    ec;
        if (fs::is_directory(dir, ec)) return dir;
    }
    return {};
}

}  // namespace

std::wstring Cs2ConfigName(const std::string& id) {
    std::string name = id;
    std::replace(name.begin(), name.end(), '.', '_');  // an id never has a '_' of its own
    return L"gamestate_integration_ombra_" + WideFromUtf8(name) + L".cfg";
}

// timeout: seconds CS2 waits for an answer before it calls a post lost and sends everything again.
// buffer, throttle: it gathers changes this long, and waits this long between posts.
// heartbeat: with nothing new, it posts this often.
std::string Cs2ConfigText(const std::string& id, uint16_t port, const std::string& token) {
    std::ostringstream out;
    out << "// Written by Ombra for its add-on \"" << id << "\", and removed when that is turned off.\n"
        << "\"Ombra " << id << "\"\n"
        << "{\n"
        << "\t\"uri\" \"http://127.0.0.1:" << port << "/\"\n"
        << "\t\"timeout\" \"5.0\"\n"
        << "\t\"buffer\" \"0.1\"\n"
        << "\t\"throttle\" \"0.1\"\n"
        << "\t\"heartbeat\" \"10.0\"\n"
        << "\t\"auth\"\n"
        << "\t{\n"
        << "\t\t\"token\" \"" << token << "\"\n"
        << "\t}\n"
        << "\t\"data\"\n"
        << "\t{\n";
    for (const char* part : {"provider", "map", "round", "player_id", "player_state", "player_match_stats"})
        out << "\t\t\"" << part << "\" \"1\"\n";
    out << "\t}\n"
        << "}\n";
    return out.str();
}

Cs2Data::Cs2Data(std::wstring record_file, SteamRoots steam_roots, bool any_port)
    : record_file_(std::move(record_file)), steam_roots_(std::move(steam_roots)), any_port_(any_port) {
    Load();
}

void Cs2Data::Load() {
    std::error_code ec;
    const uintmax_t size = record_file_.empty() ? 0 : fs::file_size(record_file_, ec);
    if (ec || size == 0 || size > kRecordMaxBytes) return;
    JsonValue root;
    try {
        root = ParseJson(ReadAll(record_file_));
    } catch (const std::string& e) {
        Log::Warn("cs2: %ls is unreadable (%s)", record_file_.c_str(), e.c_str());
        return;
    }
    const JsonValue* list = root.Find("files");
    if (!list || list->type != JsonValue::Type::Array) return;
    const auto text = [](const JsonValue& o, const char* key) {
        const JsonValue* v = o.Find(key);
        return v && v->type == JsonValue::Type::String ? v->str : std::string();
    };
    for (const JsonValue& entry : list->arr) {
        Record           r;
        const JsonValue* port = entry.Find("port");
        r.id    = text(entry, "id");
        r.token = text(entry, "token");
        r.file  = WideFromUtf8(text(entry, "file"));
        if (port && port->type == JsonValue::Type::Number && port->num >= 1 && port->num <= 65535)
            r.port = static_cast<uint16_t>(port->num);
        // The file is deleted by this path one day: only ever one of ours.
        const bool ours = PathText(fs::path(r.file).filename()) == Cs2ConfigName(r.id);
        if (!ValidAddonId(r.id) || !r.port || !IsHex(r.token) || !ours) continue;
        r.since = WrittenAt(r.file);
        records_.push_back(std::move(r));
    }
    UpdateHasRecordsLocked();
}

bool Cs2Data::SaveLocked() const {
    if (record_file_.empty()) return false;
    if (std::all_of(records_.begin(), records_.end(), [](const Record& r) { return r.file.empty(); })) {
        RemoveFile(record_file_);
        return true;
    }
    JsonValue list = JsonValue::MakeArray();
    for (const Record& r : records_) {
        if (r.file.empty()) continue;
        JsonValue entry = JsonValue::MakeObject();
        entry.Set("id", JsonValue::MakeStr(r.id));
        entry.Set("port", JsonValue::MakeNum(r.port));
        entry.Set("token", JsonValue::MakeStr(r.token));
        entry.Set("file", JsonValue::MakeStr(NarrowUtf8(r.file)));
        list.arr.push_back(std::move(entry));
    }
    JsonValue root = JsonValue::MakeObject();
    root.Set("files", std::move(list));
    std::ostringstream text;
    WriteJson(text, root);
    text << '\n';
    OsError no_folder = 0;
    int     why       = 0;
    if (EnsureParentDir(record_file_, &no_folder) && WriteWhole(record_file_, text.str(), why)) return true;
    Log::Warn("cs2: couldn't save %ls (%d)", record_file_.c_str(), no_folder ? static_cast<int>(no_folder) : why);
    return false;
}

uint16_t Cs2Data::PickPortLocked() const {
    LoopbackPort probe;
    const auto   used = [&](uint16_t port) {
        return std::any_of(records_.begin(), records_.end(), [&](const Record& r) {
            return r.port == port || std::any_of(r.past.begin(), r.past.end(), [&](const Past& p) { return p.port == port; });
        });
    };
    for (uint16_t i = 0; i < kPortsTried; ++i) {
        const uint16_t ask = any_port_ ? uint16_t{0} : static_cast<uint16_t>(kFirstPort + i);
        if (used(ask) || probe.Open(ask) != LoopbackPort::Opened::kYes) continue;
        const uint16_t port = any_port_ ? probe.Number() : ask;
        if (port && !used(port)) return port;
    }
    return 0;
}

// Recorded before it is written, so a file never outlives what is known of it.
bool Cs2Data::WriteLocked(Record& r, const std::wstring& dir) {
    const std::wstring file = JoinPath(dir, Cs2ConfigName(r.id));
    const std::string  text = Cs2ConfigText(r.id, r.port, r.token);
    if (r.file == file && ReadAll(file) == text) {
        r.since = WrittenAt(file);
        return true;
    }
    if (r.file != file && !RemoveConfig(r.file)) return false;
    EndSpan(r, false);
    r.file = file;
    if (!SaveLocked()) return false;
    if (int why = 0; !WriteWhole(file, text, why)) {
        Log::Warn("cs2: couldn't write %ls (%d)", file.c_str(), why);
        return false;
    }
    r.since = WrittenAt(file);
    Log::Info("cs2: %ls written for %s; Counter-Strike 2 reads it when it starts", file.c_str(), r.id.c_str());
    return true;
}

bool Cs2Data::Sync(const std::vector<std::string>& ids) {
    std::lock_guard<std::mutex> lock(mutex_);
    bool all     = true;
    bool removed = false;
    unwritten_.clear();
    for (Record& r : records_) {
        if (r.file.empty() || std::find(ids.begin(), ids.end(), r.id) != ids.end()) continue;
        if (!RemoveConfig(r.file)) {
            all = false;
            continue;
        }
        Log::Info("cs2: %ls removed", r.file.c_str());
        EndSpan(r, false);
        r.file.clear();
        removed = true;
    }
    if (removed) SaveLocked();
    UpdateHasRecordsLocked();
    if (ids.empty()) return all;

    const std::wstring dir = ConfigDir(steam_roots_ ? steam_roots_() : std::vector<std::wstring>());
    if (dir.empty()) {
        unwritten_ = ids;
        return false;
    }
    for (const std::string& id : ids) {
        auto it = std::find_if(records_.begin(), records_.end(), [&](const Record& r) { return r.id == id; });
        if (it == records_.end()) {
            Record r;
            r.id    = id;
            r.port  = PickPortLocked();
            r.token = RandomHex(16);
            if (!r.port || r.token.empty()) {
                Log::Warn("cs2: no port or token for %s", id.c_str());
                unwritten_.push_back(id);
                continue;
            }
            records_.push_back(std::move(r));
            it = std::prev(records_.end());
        }
        if (!WriteLocked(*it, dir)) unwritten_.push_back(id);
    }
    UpdateHasRecordsLocked();
    return all && unwritten_.empty();
}

void Cs2Data::UpdateHasRecordsLocked() {
    has_records_ = std::any_of(records_.begin(), records_.end(), [](const Record& r) { return !r.file.empty(); });
}

bool Cs2Data::HasFileFor(const Record& r, uint64_t cs2_started) {
    return !r.file.empty() && r.since && r.since <= cs2_started + kReadAfterStart;
}

Cs2Data::Past* Cs2Data::PastFor(Record& r, uint64_t cs2_started) {
    const auto it = std::find_if(r.past.rbegin(), r.past.rend(), [&](const Past& p) {
        return p.from <= cs2_started + kReadAfterStart && cs2_started < p.until;
    });
    return it == r.past.rend() ? nullptr : &*it;
}

void Cs2Data::EndSpan(Record& r, bool taken) {
    if (r.since) r.past.push_back({r.port, r.since, Now(), taken});
    if (r.past.size() > kPastMax) r.past.erase(r.past.begin());
    r.since = 0;
}

bool Cs2Data::NeedsRestart(const std::string& id, uint64_t cs2_started) {
    if (!cs2_started) return false;
    std::lock_guard<std::mutex> lock(mutex_);
    if (std::find(unwritten_.begin(), unwritten_.end(), id) != unwritten_.end()) return false;
    const auto it = std::find_if(records_.begin(), records_.end(), [&](const Record& r) { return r.id == id; });
    if (it == records_.end()) return true;
    if (HasFileFor(*it, cs2_started)) return false;
    const Past* past = PastFor(*it, cs2_started);
    return !past || past->taken;
}

bool Cs2Data::Listen(const std::string& id, uint32_t pid, uint64_t cs2_started, Handover& out, std::string& error) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = std::find_if(records_.begin(), records_.end(), [&](const Record& r) { return r.id == id; });
    // A record alone proves nothing: its write may have failed, or CS2 may be gone since.
    const std::wstring dir = ConfigDir(steam_roots_ ? steam_roots_() : std::vector<std::wstring>());
    if (it == records_.end() || dir.empty() || it->file != JoinPath(dir, Cs2ConfigName(id)) ||
        ReadAll(it->file) != Cs2ConfigText(id, it->port, it->token)) {
        error = "Counter-Strike 2 isn't installed, or its folder can't be written to";
        return false;
    }
    // The port this CS2 read when it started, if that was an earlier file.
    Past* const                past = cs2_started && !HasFileFor(*it, cs2_started) ? PastFor(*it, cs2_started) : nullptr;
    const uint16_t             port = past ? past->port : it->port;
    LoopbackPort               listener;
    const LoopbackPort::Opened opened = listener.Open(port);
    if (past) past->taken = opened == LoopbackPort::Opened::kTaken;
    if (opened == LoopbackPort::Opened::kTaken) {
        Log::Warn("cs2: port %u is another program's (%d)", port, listener.error());
        bool moved = port != it->port;  // at an earlier Listen
        if (!moved) {
            if (const uint16_t next = PickPortLocked()) {
                EndSpan(*it, true);  // `past` is no longer valid
                it->port = next;
                moved    = WriteLocked(*it, dir);
            }
        }
        error = moved ? "another program uses the port Counter-Strike 2 was given; restart Counter-Strike 2 to use a new one"
                      : "another program uses the port Counter-Strike 2 was given";
        return false;
    }
    if (opened != LoopbackPort::Opened::kYes) {
        error = "couldn't listen for Counter-Strike 2 (error " + std::to_string(listener.error()) + ")";
        return false;
    }
    if (!listener.HandOver(pid, out.socket, error)) return false;
    out.token = it->token;
    return true;
}

std::vector<std::wstring> Cs2SteamRoots() {
    if (!Instance().isolated) return DefaultLauncherRoots().steam_roots;
    const std::wstring root = EnvVar("OMBRA_TEST_STEAM_ROOT");
    if (root.empty()) return {};
    return {root};
}

std::wstring Cs2RecordFile() {
    const std::wstring root = AddonsRoot();
    return root.empty() ? std::wstring() : JoinPath(root, L"cs2-data.json");
}

}  // namespace ombra
