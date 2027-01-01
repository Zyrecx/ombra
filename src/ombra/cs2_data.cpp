#include <winsock2.h>
#include <ws2tcpip.h>

#include "ombra/cs2_data.h"

#include "ombra/addon_manifest.h"
#include "ombra/game_library.h"
#include "ombra/json.h"
#include "ombra/log.h"
#include "ombra/paths.h"
#include "ombra/util.h"

#include <bcrypt.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <sstream>

namespace ombra {

namespace {

namespace fs = std::filesystem;

// Below the ports Windows hands out by itself (49152 and up), so one is rarely taken.
constexpr uint16_t  kFirstPort      = 39730;
constexpr uint16_t  kPortsTried     = 100;
constexpr uintmax_t kRecordMaxBytes = 256 * 1024;
// A file written this soon after CS2's process began was there when CS2 read its folder (100 ms;
// also the two clocks' steps).
constexpr uint64_t  kReadAfterStart = 100 * 10'000;

std::string Hex(const void* data, size_t size) {
    static constexpr char kDigits[] = "0123456789abcdef";
    const uint8_t*        bytes     = static_cast<const uint8_t*>(data);
    std::string           out;
    out.reserve(size * 2);
    for (size_t i = 0; i < size; ++i) {
        out += kDigits[bytes[i] >> 4];
        out += kDigits[bytes[i] & 15];
    }
    return out;
}

// Empty when the system's generator failed.
std::string NewToken() {
    uint8_t bytes[16];
    if (!BCRYPT_SUCCESS(BCryptGenRandom(nullptr, bytes, sizeof(bytes), BCRYPT_USE_SYSTEM_PREFERRED_RNG))) return {};
    return Hex(bytes, sizeof(bytes));
}

bool IsHex(const std::string& s) {
    return !s.empty() && s.find_first_not_of("0123456789abcdef") == std::string::npos;
}

std::string ReadAll(const std::wstring& path) {
    std::ifstream in(fs::path(path), std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

uint64_t Ticks(const FILETIME& t) { return (static_cast<uint64_t>(t.dwHighDateTime) << 32) | t.dwLowDateTime; }

uint64_t Now() {
    FILETIME now{};
    GetSystemTimeAsFileTime(&now);
    return Ticks(now);
}

// When `path` was last written; 0 when it isn't there.
uint64_t WrittenAt(const std::wstring& path) {
    WIN32_FILE_ATTRIBUTE_DATA data{};
    return GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data) ? Ticks(data.ftLastWriteTime) : 0;
}

// Through a temporary file, so CS2 never reads half of one.
bool WriteWhole(const std::wstring& path, const std::string& text) {
    const std::wstring tmp = path + L".tmp";
    {
        std::ofstream out(fs::path(tmp), std::ios::binary | std::ios::trunc);
        out << text;
        out.close();
        if (!out) {
            DeleteFileW(tmp.c_str());
            return false;
        }
    }
    if (MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) return true;
    const DWORD why = GetLastError();
    DeleteFileW(tmp.c_str());
    SetLastError(why);
    return false;
}

// True once `path` isn't there.
bool RemoveConfig(const std::wstring& path) {
    if (path.empty() || DeleteFileW(path.c_str())) return true;
    const DWORD why = GetLastError();
    if (why == ERROR_FILE_NOT_FOUND || why == ERROR_PATH_NOT_FOUND) return true;
    Log::Warn("cs2: couldn't remove %ls (%lu)", path.c_str(), why);
    return false;
}

// Winsock for as long as it lives: nothing else in the engine uses it.
struct Winsock {
    WSADATA data{};
    bool    ok = WSAStartup(MAKEWORD(2, 2), &data) == 0;
    ~Winsock() {
        if (ok) WSACleanup();
    }
};

struct Socket {
    SOCKET s = INVALID_SOCKET;
    ~Socket() {
        if (s != INVALID_SOCKET) closesocket(s);
    }
};

// Binds a new socket to 127.0.0.1:`port` (0: one the system picks), for this program alone. 0 or
// the Winsock error.
int Bind(Socket& out, uint16_t port) {
    out.s = WSASocketW(AF_INET, SOCK_STREAM, IPPROTO_TCP, nullptr, 0, WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
    if (out.s == INVALID_SOCKET) return WSAGetLastError();
    const BOOL on = TRUE;
    if (setsockopt(out.s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&on), sizeof(on)) != 0)
        return WSAGetLastError();
    sockaddr_in at{};
    at.sin_family      = AF_INET;
    at.sin_port        = htons(port);
    at.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    return bind(out.s, reinterpret_cast<const sockaddr*>(&at), sizeof(at)) == 0 ? 0 : WSAGetLastError();
}

// CS2's config folder under any of `steam_roots`; empty when it isn't installed.
std::wstring ConfigDir(const std::vector<std::wstring>& steam_roots) {
    for (const std::wstring& root : steam_roots) {
        const std::wstring folder = SteamAppFolder(root, kCs2SteamAppId);
        if (folder.empty()) continue;
        const std::wstring dir = folder + L"\\game\\csgo\\cfg";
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
        const bool ours = fs::path(r.file).filename().wstring() == Cs2ConfigName(r.id);
        if (!ValidAddonId(r.id) || !r.port || !IsHex(r.token) || !ours) continue;
        r.since = WrittenAt(r.file);
        records_.push_back(std::move(r));
    }
    UpdateHasRecordsLocked();
}

bool Cs2Data::SaveLocked() const {
    if (record_file_.empty()) return false;
    if (std::all_of(records_.begin(), records_.end(), [](const Record& r) { return r.file.empty(); })) {
        DeleteFileW(record_file_.c_str());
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
    if (EnsureParentDir(record_file_) && WriteWhole(record_file_, text.str())) return true;
    Log::Warn("cs2: couldn't save %ls (%lu)", record_file_.c_str(), GetLastError());
    return false;
}

uint16_t Cs2Data::PickPortLocked() const {
    const Winsock ws;
    if (!ws.ok) return 0;
    if (any_port_) {
        Socket      probe;
        sockaddr_in at{};
        int         size = sizeof(at);
        if (Bind(probe, 0) != 0 || getsockname(probe.s, reinterpret_cast<sockaddr*>(&at), &size) != 0) return 0;
        return ntohs(at.sin_port);
    }
    for (uint16_t port = kFirstPort; port < kFirstPort + kPortsTried; ++port) {
        const auto used = [&](const Record& r) {
            return r.port == port || std::any_of(r.past.begin(), r.past.end(), [&](const Past& p) { return p.port == port; });
        };
        if (std::any_of(records_.begin(), records_.end(), used)) continue;
        Socket probe;
        if (Bind(probe, port) == 0) return port;
    }
    return 0;
}

// Recorded before it is written, so a file never outlives what is known of it.
bool Cs2Data::WriteLocked(Record& r, const std::wstring& dir) {
    const std::wstring file = dir + L"\\" + Cs2ConfigName(r.id);
    const std::string  text = Cs2ConfigText(r.id, r.port, r.token);
    if (r.file == file && ReadAll(file) == text) {
        r.since = WrittenAt(file);
        return true;
    }
    if (r.file != file && !RemoveConfig(r.file)) return false;
    EndSpan(r, false);
    r.file = file;
    if (!SaveLocked()) return false;
    if (!WriteWhole(file, text)) {
        Log::Warn("cs2: couldn't write %ls (%lu)", file.c_str(), GetLastError());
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
            r.token = NewToken();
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
    if (it == records_.end() || dir.empty() || it->file != dir + L"\\" + Cs2ConfigName(id) ||
        ReadAll(it->file) != Cs2ConfigText(id, it->port, it->token)) {
        error = "Counter-Strike 2 isn't installed, or its folder can't be written to";
        return false;
    }
    const Winsock ws;
    Socket        listener;
    const auto    taken = [](int e) { return e == WSAEADDRINUSE || e == WSAEACCES; };
    // The port this CS2 read when it started, if that was an earlier file.
    Past* const    past = cs2_started && !HasFileFor(*it, cs2_started) ? PastFor(*it, cs2_started) : nullptr;
    const uint16_t port = past ? past->port : it->port;
    int            why  = ws.ok ? Bind(listener, port) : WSASYSNOTREADY;
    if (past) past->taken = taken(why);
    if (taken(why)) {
        Log::Warn("cs2: port %u is another program's (%d)", port, why);
        bool moved = port != it->port;  // at an earlier Listen
        if (!moved) {
            if (const uint16_t next = PickPortLocked()) {
                EndSpan(*it, true);  // `past` is no longer valid
                it->port = next;
                moved    = WriteLocked(*it, fs::path(it->file).parent_path().wstring());
            }
        }
        error = moved ? "another program uses the port Counter-Strike 2 was given; restart Counter-Strike 2 to use a new one"
                      : "another program uses the port Counter-Strike 2 was given";
        return false;
    }
    WSAPROTOCOL_INFOW info{};
    if (why == 0 && (listen(listener.s, 8) != 0 || WSADuplicateSocketW(listener.s, pid, &info) != 0))
        why = WSAGetLastError();
    if (why != 0) {
        error = "couldn't listen for Counter-Strike 2 (error " + std::to_string(why) + ")";
        return false;
    }
    out.socket = Hex(&info, sizeof(info));
    out.token  = it->token;
    return true;  // the add-on's process has its own handle to the socket now; this one closes
}

std::vector<std::wstring> Cs2SteamRoots() {
    if (!Instance().isolated) return DefaultLauncherRoots().steam_roots;
    wchar_t     buf[1024];
    const DWORD n = GetEnvironmentVariableW(L"OMBRA_TEST_STEAM_ROOT", buf, ARRAYSIZE(buf));
    if (n == 0 || n >= ARRAYSIZE(buf)) return {};
    return {std::wstring(buf, n)};
}

std::wstring Cs2RecordFile() {
    const std::wstring root = AddonsRoot();
    return root.empty() ? std::wstring() : root + L"\\cs2-data.json";
}

}  // namespace ombra
