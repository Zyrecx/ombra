// Counter-Strike 2's live data (Valve's Game State Integration) for add-ons with scope "cs2_data".
//
// CS2 reads every game\csgo\cfg\gamestate_integration_*.cfg when it starts and posts its state as
// JSON to the address each one names. So each such add-on has one small file there while it is
// installed and on, naming a port on this PC and a token CS2 repeats in every post. Ombra writes
// it: what goes in is fixed here, and an add-on never gets a say in, or a way into, a game's folder.
// Sync writes and removes the files; what was written is recorded, so a file is removed even once
// its add-on or CS2 is gone.
//
// A confined add-on can't use the network. Listen opens the port on 127.0.0.1 and gives the add-on
// the listening socket itself (WSADuplicateSocket), so CS2 talks to the add-on directly and nothing
// passes through the engine. The add-on checks the token: any local program can reach the port.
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
    // The listening socket for `id`'s port, for process `pid`. False with `error` (one sentence)
    // when there is none; a port another program took is replaced for CS2's next start.
    bool Listen(const std::string& id, DWORD pid, Handover& out, std::string& error);

private:
    // Kept in memory once its file is removed: a running CS2 still posts to that port with that
    // token, so an add-on turned off and on again hears it.
    struct Record {
        std::string  id;
        uint16_t     port = 0;
        std::string  token;
        std::wstring file;  // empty: none in CS2's folder
    };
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
    std::atomic<bool>   has_records_ = false;
};

// This instance's: the Steam install the registry names. An isolated instance (OMBRA_HOME) never
// touches the user's: it looks only in OMBRA_TEST_STEAM_ROOT, for tests.
std::vector<std::wstring> Cs2SteamRoots();
std::wstring              Cs2RecordFile();

}  // namespace ombra
