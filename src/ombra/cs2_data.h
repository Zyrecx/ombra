// Counter-Strike 2's live data (Valve's Game State Integration) for add-ons with scope "cs2_data".
//
// CS2 reads every game\csgo\cfg\gamestate_integration_*.cfg when it starts and posts its state as
// JSON to the address each one names. So each such add-on has one small file there while it is
// installed, on and not switched off for CS2 in its own settings, naming a port on this PC and a
// token CS2 repeats in every post. Ombra writes it: what goes in is fixed here, and an add-on never
// gets a say in, or a way into, a game's folder.
// Sync writes and removes the files; what was written is recorded, so a file is removed even once
// its add-on or CS2 is gone.
//
// A confined add-on can't use the network. Listen opens the port on 127.0.0.1 and gives the add-on
// the listening socket itself (WSADuplicateSocket), so CS2 talks to the add-on directly and nothing
// passes through the engine. The add-on checks the token: any local program can reach the port.
//
// Whether a running CS2 posts to an add-on follows from when it started and which file was there
// then: a port replaced since, or an add-on switched on since, needs CS2 to restart.
#pragma once

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace ombra {

inline constexpr char kCs2SteamAppId[] = "730";
inline constexpr char kCs2Exe[]        = "cs2.exe";

// The config file's name for add-on `id`, and its text.
std::wstring Cs2ConfigName(const std::string& id);
std::string  Cs2ConfigText(const std::string& id, uint16_t port, const std::string& token);

class Cs2Data {
public:
    // The Steam installs to look for CS2 in, asked at each Sync.
    using SteamRoots = std::function<std::vector<std::wstring>()>;
    // `record_file` keeps what was written where. `any_port`: ports the system picks, so an
    // isolated instance never takes the one the user's own Ombra listens on.
    Cs2Data(std::wstring record_file, SteamRoots steam_roots, bool any_port);
    Cs2Data(const Cs2Data&)            = delete;
    Cs2Data& operator=(const Cs2Data&) = delete;

    // Whether some add-on's file may still be in CS2's folder. Reads nothing, never waits.
    bool HasRecords() const { return has_records_.load(); }
    // Makes CS2's folder hold a file for each add-on in `ids` and for no other. False when one
    // couldn't be written (CS2 isn't installed, or its folder refuses) or removed: try again later.
    bool Sync(const std::vector<std::string>& ids);

    struct Handover {
        std::string socket;  // a WSAPROTOCOL_INFOW for the add-on's process, as hex
        std::string token;   // what "auth" holds in each of CS2's posts
    };
    // The listening socket for `id`'s port, for process `pid`: the port the CS2 that started at
    // `cs2_started` (a FILETIME; 0: none known) posts to, else the one its next start will. False
    // with `error` (one sentence) when there is none; a port another program took is replaced for
    // CS2's next start.
    bool Listen(const std::string& id, DWORD pid, uint64_t cs2_started, Handover& out, std::string& error);
    // Whether the CS2 that started at `cs2_started` posts nothing `id` could get until it restarts:
    // the file wasn't there yet, or another program had its port at the last Listen. False when the
    // last Sync couldn't write its file: a restart wouldn't help.
    bool NeedsRestart(const std::string& id, uint64_t cs2_started);

private:
    // A port the file named from `from` until `until` (FILETIMEs).
    struct Past {
        uint16_t port  = 0;
        uint64_t from  = 0;
        uint64_t until = 0;
        bool     taken = false;  // another program had it at the last Listen
    };
    // Kept in memory once its file is removed: a running CS2 still posts to that port with that
    // token, so an add-on turned off and on again hears it.
    struct Record {
        std::string       id;
        uint16_t          port = 0;
        std::string       token;
        std::wstring      file;       // empty: none in CS2's folder
        uint64_t          since = 0;  // when `file` was written as it is; 0: it isn't
        std::vector<Past> past;       // oldest first, at most kPastMax
    };
    static constexpr size_t kPastMax = 16;
    static bool  HasFileFor(const Record& r, uint64_t cs2_started);
    static Past* PastFor(Record& r, uint64_t cs2_started);
    static void  EndSpan(Record& r, bool taken);  // the file is no longer what it was

    void     Load();
    void     UpdateHasRecordsLocked();
    bool     SaveLocked() const;
    uint16_t PickPortLocked() const;
    bool     WriteLocked(Record& r, const std::wstring& dir);

    const std::wstring  record_file_;
    const SteamRoots    steam_roots_;
    const bool          any_port_;
    std::mutex          mutex_;  // held over disk work
    std::vector<Record> records_;
    std::vector<std::string> unwritten_;  // the ids whose file the last Sync couldn't write
    std::atomic<bool>   has_records_ = false;
};

// This instance's: the Steam install the registry names. An isolated instance (OMBRA_HOME) never
// touches the user's: it looks only in OMBRA_TEST_STEAM_ROOT, for tests.
std::vector<std::wstring> Cs2SteamRoots();
std::wstring              Cs2RecordFile();

}  // namespace ombra
