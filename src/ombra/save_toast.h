// What a save tells its toast (toasts.cpp's SpawnSaveToast -> ombra-ui --toast save): the engine
// writes this into a small inheritable file mapping before it signals the result's event, and the
// toast reads it once that event fires. Header-only: ombra_core and ombra_ui_core both use it.
#pragma once

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "ombra/displays_down.h"
#include "ombra/i18n.h"
#include "ombra/last_resort.h"

namespace ombra {

// An API app name is 1-64 bytes of UTF-8 (app_name.h ValidAppName): at most 64 UTF-16 units.
inline constexpr size_t kToastAppUnits = 64;
// An add-on's `fail` sentence is at most 120 bytes of UTF-8 (addon_host.h kAddonFailTextMaxBytes).
inline constexpr size_t kToastReasonUnits = 120;
// An add-on's picture file; a longer path goes without.
inline constexpr size_t kToastIconUnits = 520;
// SaveToastInfo::end_qpc of a toast that is to leave without a result.
inline constexpr int64_t kToastWithdrawn = -1;

struct SaveToastInfo {
    uint32_t clips = 0;     // clips written (one per monitor saved, or its parts)
    float    seconds = 0;   // the longest monitor's footage, its parts together; 0 = unknown
    // An app's clip still taking footage (its `after`): the QPC its footage ends at, 0 when it's
    // all in already. QPC is one clock across processes. An extension moves it on.
    // kToastWithdrawn: the toast goes away without a result.
    int64_t  end_qpc = 0;
    // Odd while the engine rewrites end_qpc and app with the toast already running (an extension):
    // write through SetToastLive, read through ReadToastLive.
    uint32_t version = 0;
    // The API app whose action this is, written before the toast starts so every state names it;
    // empty for the user's own save. NUL-terminated; read it through ReadToastLive or ToastApp.
    wchar_t  app[kToastAppUnits + 1] = {};
    // The game the clip is of (its folder name, SanitizeFolderName: at most 64), written with the
    // result before its event is signalled, or the game that opened, written before the toast starts;
    // empty off a game. Read it through ToastGame.
    wchar_t  game[kToastAppUnits + 1] = {};
    // An add-on's failure in its own words (its `fail`), written before the toast starts; empty
    // for anything else. Read it through ToastReason.
    wchar_t  reason[kToastReasonUnits + 1] = {};
    // An add-on's picture (AddonIconPath), written before the toast starts; empty for none or
    // anything else. Read it through ToastIcon.
    wchar_t  icon[kToastIconUnits + 1] = {};
    // The last-resort folder the file went to (last_resort.h), written with the result; empty
    // when a usual folder took it. Read it through ToastLastResort.
    wchar_t  folder[kToastAppUnits + 1] = {};
    FolderRefusal folder_reason = FolderRefusal::kBlocked;
    // Nothing was saved because recording is down: for how long, written with the result; else 0.
    float    down_seconds = 0;
    // The clip was held open (clip.h ClipRequest::hold): it may have ended long before its result.
    bool     held = false;
    // The title of a clip that starts being held, written before the toast starts; empty for none
    // or anything else. Read it through ToastTitle.
    wchar_t  title[kToastAppUnits + 1] = {};
    // The displays that don't record while others do: at the save (written with the result), or what
    // a "recording is down" toast is about.
    DisplaysDown displays_down;
    // Set when a failed save wrote some of its files; written with the result.
    PartlySaved partly;
    // The save hotkey ("Alt+F10") the toast for a game that opened names, written before the toast
    // starts; empty when none is bound. Read it through ToastHotkey.
    wchar_t  hotkey[kToastAppUnits + 1] = {};
};

// Engine side, before the result's signal or the spawn. A folder at a drive's root always fits.
inline void SetToastLastResort(SaveToastInfo& info, const LastResort& last_resort) {
    const size_t n = (std::min)(last_resort.folder.size(), kToastAppUnits);
    std::copy_n(last_resort.folder.data(), n, info.folder);
    info.folder[n]      = L'\0';
    info.folder_reason  = last_resort.reason;
}

// From a mapping another process wrote: bounded even if it isn't terminated.
inline LastResort ToastLastResort(const SaveToastInfo& info) {
    size_t n = 0;
    while (n < kToastAppUnits && info.folder[n]) ++n;
    return {std::wstring(info.folder, n), info.folder_reason};
}

// Copies an add-on's sentence in, cut to the buffer on a code-point boundary. Engine side, before the spawn.
inline void SetToastReason(SaveToastInfo& info, std::wstring_view text) {
    size_t n = (std::min)(text.size(), kToastReasonUnits);
    if (n < text.size() && n > 0 && text[n - 1] >= 0xD800 && text[n - 1] <= 0xDBFF) --n;  // a split pair
    std::copy_n(text.data(), n, info.reason);
    info.reason[n] = L'\0';
}

// The sentence from a mapping another process wrote: bounded even if it isn't terminated.
inline std::wstring ToastReason(const SaveToastInfo& info) {
    size_t n = 0;
    while (n < kToastReasonUnits && info.reason[n]) ++n;
    return std::wstring(info.reason, n);
}

// A path is no use cut short: one that doesn't fit leaves none. Engine side, before the spawn.
inline void SetToastIcon(SaveToastInfo& info, std::wstring_view path) {
    const size_t n = path.size() <= kToastIconUnits ? path.size() : 0;
    std::copy_n(path.data(), n, info.icon);
    info.icon[n] = L'\0';
}

// From a mapping another process wrote: bounded even if it isn't terminated.
inline std::wstring ToastIcon(const SaveToastInfo& info) {
    size_t n = 0;
    while (n < kToastIconUnits && info.icon[n]) ++n;
    return std::wstring(info.icon, n);
}

// Copies a game name in, cut to the buffer on a code-point boundary. Engine side, before the signal.
inline void SetToastGame(SaveToastInfo& info, std::wstring_view name) {
    size_t n = (std::min)(name.size(), kToastAppUnits);
    if (n < name.size() && n > 0 && name[n - 1] >= 0xD800 && name[n - 1] <= 0xDBFF) --n;  // a split pair
    std::copy_n(name.data(), n, info.game);
    info.game[n] = L'\0';
}

// The game from a mapping another process wrote: bounded even if it isn't terminated.
inline std::wstring ToastGame(const SaveToastInfo& info) {
    size_t n = 0;
    while (n < kToastAppUnits && info.game[n]) ++n;
    return std::wstring(info.game, n);
}

// A hotkey is no use cut short: one that doesn't fit leaves none. Engine side, before the spawn.
inline void SetToastHotkey(SaveToastInfo& info, std::wstring_view spec) {
    const size_t n = spec.size() <= kToastAppUnits ? spec.size() : 0;
    std::copy_n(spec.data(), n, info.hotkey);
    info.hotkey[n] = L'\0';
}

// From a mapping another process wrote: bounded even if it isn't terminated.
inline std::wstring ToastHotkey(const SaveToastInfo& info) {
    size_t n = 0;
    while (n < kToastAppUnits && info.hotkey[n]) ++n;
    return std::wstring(info.hotkey, n);
}

// Copies a clip's title in without control characters, cut to the buffer on a code-point boundary.
// Engine side, before the spawn.
inline void SetToastTitle(SaveToastInfo& info, std::wstring_view title) {
    size_t n = 0;
    for (const wchar_t c : title) {
        if (c < 0x20 || c == 0x7F) continue;
        if (n == kToastAppUnits) {
            if (info.title[n - 1] >= 0xD800 && info.title[n - 1] <= 0xDBFF) --n;  // a split pair
            break;
        }
        info.title[n++] = c;
    }
    info.title[n] = L'\0';
}

// The title from a mapping another process wrote: bounded even if it isn't terminated.
inline std::wstring ToastTitle(const SaveToastInfo& info) {
    size_t n = 0;
    while (n < kToastAppUnits && info.title[n]) ++n;
    return std::wstring(info.title, n);
}

// A field another process may be writing (atomic_ref<const T> is C++26): loads never write, so a
// read-only view is fine.
template <typename T>
T LoadRelaxed(const T& field) {
    return std::atomic_ref<T>(const_cast<T&>(field)).load(std::memory_order_relaxed);
}

// Copies `name` in, cut to the buffer on a code-point boundary.
inline void SetToastApp(SaveToastInfo& info, std::wstring_view name) {
    size_t n = (std::min)(name.size(), kToastAppUnits);
    if (n < name.size() && n > 0 && name[n - 1] >= 0xD800 && name[n - 1] <= 0xDBFF) --n;  // a split pair
    for (size_t i = 0; i < n; ++i) std::atomic_ref<wchar_t>(info.app[i]).store(name[i], std::memory_order_relaxed);
    std::atomic_ref<wchar_t>(info.app[n]).store(L'\0', std::memory_order_relaxed);
}

// The name from a mapping another process wrote: bounded even if it isn't terminated.
inline std::wstring ToastApp(const SaveToastInfo& info) {
    std::wstring out;
    for (size_t n = 0; n < kToastAppUnits; ++n) {
        const wchar_t c = LoadRelaxed(info.app[n]);
        if (!c) break;
        out += c;
    }
    return out;
}

// The names of every app that asked for one clip, as its toast shows them: "A", "A, B"; past the
// buffer, "A and 2 more" (cut to it if even that doesn't fit).
inline std::wstring ToastAppNames(const std::vector<std::wstring>& apps) {
    if (apps.empty()) return {};
    std::wstring all = apps.front();
    for (size_t i = 1; i < apps.size(); ++i) all += L", " + apps[i];
    if (all.size() <= kToastAppUnits) return all;
    const size_t others = apps.size() - 1;
    const auto join = [&](const std::wstring& first) {
        return TrNF(others, L"{0} and {1} more", L"{0} and {1} more", {first, std::to_wstring(others)});
    };
    std::wstring first = apps.front();
    const size_t frame = join(L"").size();  // the translation's text around the name
    if (first.size() + frame > kToastAppUnits) {
        size_t n = kToastAppUnits > frame ? kToastAppUnits - frame : 0;
        if (n > 0 && first[n - 1] >= 0xD800 && first[n - 1] <= 0xDBFF) --n;  // a split pair
        first.resize(n);
    }
    return join(first);
}

// The engine's one writer per mapping: the end and the name together, as a seqlock.
inline void SetToastLive(SaveToastInfo& info, int64_t end_qpc, std::wstring_view app) {
    std::atomic_ref<uint32_t> version(info.version);
    version.fetch_add(1, std::memory_order_relaxed);  // odd: a write is on
    std::atomic_thread_fence(std::memory_order_release);  // the odd version before any data
    std::atomic_ref<int64_t>(info.end_qpc).store(end_qpc, std::memory_order_relaxed);
    SetToastApp(info, app);
    version.fetch_add(1, std::memory_order_release);
}

struct ToastLive {
    int64_t      end_qpc = 0;
    std::wstring app;
};
// A consistent end and name, though the engine may be rewriting them; nothing when the engine stayed
// mid-write through every try (preempted, or died: the toast also waits on its process). The caller
// keeps what it had.
inline std::optional<ToastLive> ReadToastLive(const SaveToastInfo& info) {
    // Loads only: the toast maps the info read-only.
    std::atomic_ref<uint32_t> version(const_cast<uint32_t&>(info.version));
    for (int tries = 0; tries < 1000; ++tries) {
        const uint32_t before = version.load(std::memory_order_acquire);
        if (before & 1) continue;
        ToastLive live;
        live.end_qpc = LoadRelaxed(info.end_qpc);
        live.app     = ToastApp(info);
        std::atomic_thread_fence(std::memory_order_acquire);
        if (version.load(std::memory_order_relaxed) == before) return live;
    }
    return std::nullopt;
}

// How long a pending save's toast waits past the later of its start and its clip's end before it
// takes the save for lost (an engine hung mid-save; one that exits resolves it at once).
inline constexpr double kPendingSaveMaxSeconds = 120.0;

// Whole seconds left of a clip still taking footage, rounded up; 0 once its end is reached.
inline int64_t ClipSecondsLeft(int64_t end_qpc, int64_t now_qpc, int64_t freq) {
    if (end_qpc <= now_qpc || freq <= 0) return 0;
    return (end_qpc - now_qpc + freq - 1) / freq;
}

// What a toast says: a headline, the detail line under it ("Last 30 s · VALORANT"), and the one
// number a compact pill keeps on its chip ("30 s"). Either of the last two may be empty.
struct ToastText {
    std::wstring title, detail, stat;
};

// Parts of a detail line, joined with a middle dot; empty parts drop out.
inline std::wstring JoinToastDetail(std::initializer_list<std::wstring_view> parts) {
    std::wstring out;
    for (std::wstring_view p : parts) {
        if (p.empty()) continue;
        if (!out.empty()) out += L" · ";
        out += p;
    }
    return out;
}

// A pending save: an app's clip still taking footage counts down ("Recording clip", "25 s left"),
// then "Saving clip…" while the file is finished.
inline ToastText PendingSaveText(int64_t end_qpc, int64_t now_qpc, int64_t freq) {
    const int64_t left = ClipSecondsLeft(end_qpc, now_qpc, freq);
    if (left <= 0) return {Tr(L"Saving clip…"), {}, {}};
    const std::wstring n = TrF(L"{0} s", {std::to_wstring(left)});
    return {Tr(L"Recording clip"), TrF(L"{0} left", {n}), n};
}

// A clip that starts being held (a 3K that may become a 4K): what it is of, and that nobody needs to
// press save for it. Never "saved": its file is finished when the hold ends.
inline ToastText HeldClipText(std::wstring_view title) {
    if (title.empty()) return {Tr(L"Clip saves by itself"), Tr(L"No need to press anything"), {}};
    return {TrF(L"Clipping {0}", {std::wstring(title)}), Tr(L"Saves by itself"), {}};
}

// When that text next changes: the next whole second of the countdown, or the end; 0 for none.
inline int64_t PendingTitleChangeQpc(int64_t end_qpc, int64_t now_qpc, int64_t freq) {
    const int64_t left = ClipSecondsLeft(end_qpc, now_qpc, freq);
    return left <= 0 ? 0 : end_qpc - (left - 1) * freq;
}

// When the toast gives up on a pending save (kPendingSaveMaxSeconds past the later of the two).
inline int64_t PendingGiveUpQpc(int64_t start_qpc, int64_t end_qpc, int64_t freq) {
    return (std::max)(start_qpc, end_qpc) + static_cast<int64_t>(kPendingSaveMaxSeconds * static_cast<double>(freq));
}

// "30 s", "2 min", "1 min 30 s": rounded to the second.
inline std::wstring FormatClipLength(double seconds) {
    const long long total = (std::max)(1LL, std::llround(seconds));
    if (total < 60) return TrF(L"{0} s", {std::to_wstring(total)});
    const long long m = total / 60, s = total % 60;
    return s ? TrF(L"{0} min {1} s", {std::to_wstring(m), std::to_wstring(s)}) : TrF(L"{0} min", {std::to_wstring(m)});
}

// A recording's length: as a clip's under an hour, then "1 h 20 min".
inline std::wstring FormatRecordingLength(double seconds) {
    const long long total = std::llround(seconds);
    if (total < 3600) return FormatClipLength(seconds);
    const long long h = total / 3600, m = total % 3600 / 60;
    return m ? TrF(L"{0} h {1} min", {std::to_wstring(h), std::to_wstring(m)}) : TrF(L"{0} h", {std::to_wstring(h)});
}

// A save with nothing left in the buffer because recording is down: "Nothing to save", "Recording
// has been down for 3 min" (whole minutes past the first).
inline ToastText SaveRecordingDownText(double seconds) {
    ToastText t{Tr(L"Nothing to save"), {}, {}};
    if (seconds > 0)
        t.detail = TrF(L"Recording has been down for {0}",
                       {FormatRecordingLength(seconds < 60 ? std::floor(seconds) : std::floor(seconds / 60) * 60)});
    return t;
}

// A saved recording: "Recording saved", "12 min 5 s"; no detail without a length.
inline ToastText RecordingSavedText(double seconds) {
    if (seconds <= 0) return {Tr(L"Recording saved"), {}, {}};
    const std::wstring len = FormatRecordingLength(seconds);
    return {Tr(L"Recording saved"), len, len};
}

// Recordings a crash left fragmented, made plain at engine start: "Recording recovered" with its
// length, or "3 recordings recovered".
inline ToastText RecordingRecoveredText(double seconds, uint32_t count) {
    if (count > 1)
        return {TrNF(count, L"{0} recording recovered", L"{0} recordings recovered", {std::to_wstring(count)}), {}, {}};
    ToastText t = RecordingSavedText(seconds);
    t.title = Tr(L"Recording recovered");
    return t;
}

// Clips a crash left fragmented, made plain at engine start: "Clip recovered", "3K · 1 min 24 s", or
// "2 clips recovered".
inline ToastText ClipRecoveredText(std::wstring_view title, double seconds, uint32_t count) {
    if (count > 1)
        return {TrNF(count, L"{0} clip recovered", L"{0} clips recovered", {std::to_wstring(count)}), {}, {}};
    const std::wstring len = seconds > 0 ? FormatClipLength(seconds) : std::wstring{};
    return {Tr(L"Clip recovered"), JoinToastDetail({title, len}), len};
}

// A saved clip: "Clip saved" (or "2 clips saved"), "Last 30 s · VALORANT"; a held clip's footage may
// have ended minutes ago, so its length stands alone: "1 min 24 s · Counter-Strike 2". A display that wasn't
// recording takes the line's place: "Your main display wasn't recording" leaves no room beside it.
inline ToastText SavedToastText(const SaveToastInfo& info) {
    ToastText t;
    t.title = info.clips > 1 ? TrNF(info.clips, L"{0} clip saved", L"{0} clips saved", {std::to_wstring(info.clips)})
                             : std::wstring(Tr(L"Clip saved"));
    if (info.seconds > 0) t.stat = FormatClipLength(info.seconds);
    t.detail = info.displays_down.Partial()
        ? DisplaysWerentRecordingText(info.displays_down)
        : JoinToastDetail({t.stat.empty() || info.held ? t.stat : TrF(L"Last {0}", {t.stat}), ToastGame(info)});
    return t;
}

// A game opened and the buffer started for it: which, and the key that saves a clip.
inline ToastText GameReadyText(std::wstring_view game, std::wstring_view hotkey) {
    return {Tr(L"Ready to clip"), JoinToastDetail({game, hotkey}), {}};
}

// A save that wrote only some of its files: how many, then what to do about the rest.
inline ToastText PartlySavedText(const PartlySaved& p) {
    const std::wstring saved = std::to_wstring(p.saved), of = std::to_wstring(p.of);
    return {p.displays ? TrNF(p.of, L"Saved {0} of {1} clip", L"Saved {0} of {1} clips", {saved, of})
                       : TrNF(p.of, L"Saved {0} of {1} part", L"Saved {0} of {1} parts", {saved, of}),
            p.retry ? Tr(L"Save again to retry the rest") : Tr(L"See the log"), {}};
}

// The card's text for a file that went to a last-resort folder: where it is, then why it
// isn't in the output folder. False when `event` isn't a file saved there.
inline bool LastResortText(std::wstring_view event, const LastResort& last_resort, ToastText* out) {
    if (last_resort.folder.empty()) return false;
    std::wstring title;
    if (event == L"save_elsewhere")      title = TrF(L"Clip saved to {0}", {last_resort.folder});
    else if (event == L"shot_elsewhere") title = TrF(L"Screenshot saved to {0}", {last_resort.folder});
    else if (event == L"record_saved")   title = TrF(L"Recording saved to {0}", {last_resort.folder});
    else if (event.starts_with(L"record_ended_")) {
        // Why it ended stays the detail; the title says where it is.
        out->title = TrF(L"Recording saved to {0}", {last_resort.folder});
        return true;
    }
    else return false;
    const wchar_t* why = Tr(L"Output folder blocked");
    if (last_resort.reason == FolderRefusal::kFull)          why = Tr(L"Output folder full");
    else if (last_resort.reason == FolderRefusal::kMissing)  why = Tr(L"Output folder not found");
    else if (last_resort.reason == FolderRefusal::kReadOnly) why = Tr(L"Output drive is read-only");
    *out = {std::move(title), why, {}};
    return true;
}

// The detail an app's action shows: the app first, so a tool's action is never anonymous, even
// with the detail line turned off (`details` false keeps only the app).
inline std::wstring AppToastDetail(std::wstring_view app, std::wstring_view detail, bool details) {
    return JoinToastDetail({app, details ? detail : std::wstring_view{}});
}

}  // namespace ombra
