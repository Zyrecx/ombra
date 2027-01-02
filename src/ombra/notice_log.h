// The Notifications panel's Earlier list: every Problems-row event (toast_events.h), kept whatever
// the toast settings say, in data_dir\notices.json across restarts. At most kMaxNotices entries,
// none older than kNoticeMaxAgeDays. Nothing resident: each call reads and rewrites the small file
// under a named mutex, so the export process (its own ombra.exe) records into the same list.
// An entry keeps the event's name and its parameters, not text: the UI words it with the toast's
// own table, in the language it shows.
#pragma once

#include "ombra/conditions.h"
#include "ombra/json.h"
#include "ombra/last_resort.h"

#include <cstdint>
#include <string>
#include <vector>

namespace ombra {

inline constexpr size_t  kMaxNotices       = 20;
inline constexpr int64_t kNoticeMaxAgeDays = 7;

// What a toast for the event would show beside its fixed text (save_toast.h SaveToastInfo).
struct NoticeParams {
    std::wstring app;     // the API app or add-on whose action it was; empty for the user's own
    std::wstring game;    // the game a clip was of; empty off a game
    std::wstring reason;  // an add-on's failure in its own words
    LastResort   last_resort;
    double       seconds = 0;
    uint32_t     count   = 0;
    DisplaysDown displays_down;  // the displays a "recording is down" entry is about, when not all
    PartlySaved  partly;         // the files a save that failed did write
    std::wstring title;          // a held clip's title; never in the list, which holds only problems
    std::wstring hotkey;         // the save hotkey a game's start names; never in the list either
};

struct Notice {
    uint64_t     id = 0;         // unique within the file, never reused while it lives
    int64_t      unix_time = 0;  // seconds
    std::wstring event;          // a kToastEventRows name
    NoticeParams params;
};

// data_dir\notices.json; empty if unresolvable. The panel watches its time and size for changes.
std::wstring NoticesPath();

// Appends one entry, drops the oldest past kMaxNotices or kNoticeMaxAgeDays, and writes the file.
// Returns false (logged) when the file can't be written; the event is then lost, nothing else.
bool RecordNotice(const std::wstring& event, const NoticeParams& params, int64_t now_unix);
// Newest first, aged ones left out.
std::vector<Notice> ListNotices(int64_t now_unix);
// Removes one entry; false when it wasn't there or the file couldn't be written.
bool DismissNotice(uint64_t id);
bool ClearNotices();

// The pure parts, for tests.
JsonValue           NoticesToJson(const std::vector<Notice>& notices);
std::vector<Notice> NoticesFromJson(const JsonValue& root);  // skips malformed entries
// Oldest first in, oldest first out: drops entries past the age limit, then the oldest past the cap.
void PruneNotices(std::vector<Notice>& notices, int64_t now_unix);

}  // namespace ombra
