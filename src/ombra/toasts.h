// The engine's toasts: a short-lived `ombra-ui --toast <event>` process each (ui_process.h), spawned
// fresh per event rather than a resident one, so a disabled setting costs nothing. Also what a Problem
// leaves in the Notifications panel's Earlier list. Any thread.
//
// One popup at a time, the newest wins: a rapid run of hotkey presses would otherwise stack toast
// processes, each with its own drawing device, and an old one could linger with stale state.
#pragma once

#include "ombra/config.h"
#include "ombra/displays_down.h"
#include "ombra/last_resort.h"
#include "ombra/notice_log.h"
#include "ombra/save.h"
#include "ombra/save_toast.h"
#include "ombra/toast_events.h"

#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace ombra {

class ToastChannel;

// A new popup that isn't worth ending the one on screen for, which still runs: `save_pending` is a
// save's, waiting for its result or showing it. `args` starts with the new one's event.
bool ToastYields(std::wstring_view args, bool save_pending);

// Recording is back: the toast saying it's down goes. Drawn on the GPU that hung, it may only get
// its first frame out once that GPU answers again.
void CloseOutageToast();

// A Problems-row event goes into the Notifications panel's Earlier list (notice_log.h) before any
// toast setting decides whether it shows: with Problems toasts off it is still there. Every site
// that ends in a Problems event calls this, whatever toast it spawns or doesn't. A few ms of file
// I/O: never on the pacer.
void NoteIfProblem(const wchar_t* event, const NoticeParams& params = {});

// kSoundOnly: a windowless toast process that plays the event's sound and exits.
void SpawnToast(const wchar_t* event, ToastShow show = ToastShow::kPopup);

// The last-resort folder an action's files went to, over its monitors; an empty one: none needed it.
template <typename Results>
LastResort LastResortOf(const Results& monitors) {
    for (const auto& m : monitors)
        if (!m.last_resort.folder.empty()) return m.last_resort;
    return {};
}

// A save toast spawned at the press, not after the save: it waits for the result, so it appears
// within its own startup time and resolves in place when the save ends. An engine that crashes
// mid-save still resolves it.
class SaveToast {
public:
    explicit SaveToast(std::unique_ptr<ToastChannel> channel);
    ~SaveToast();
    // The clip's footage now runs to `until_qpc` (never earlier than before), asked for by `app`
    // too: the toast counts down to it and names every app that asked.
    void Extend(int64_t until_qpc, const std::wstring& app);
    // The clip is held now, for minutes maybe: this toast leaves, and one with the result comes.
    void Withdraw();
    // `held`: the clip was held open (SaveToastInfo::held).
    void Resolve(const ReplaySaveResults& r, bool held = false);

private:
    friend std::shared_ptr<SaveToast> SpawnSaveToast(const std::vector<std::wstring>& apps, int64_t end_qpc);

    const std::unique_ptr<ToastChannel> channel_;
    uint64_t                  popup_ = 0;  // SpawnPopup's number; 0 when none started
    std::mutex                mutex_;      // the rest: an app's clip is extended from pipe threads
    int64_t                   end_qpc_ = 0;
    std::vector<std::wstring> apps_;       // every app that asked for this clip, first first
};

// `app` names the app whose action this is (empty for the user's own): the toast shows it from the
// start, pending included. `end_qpc`: an app's clip still taking footage runs to it (0: none).
// Null when the system refused what it needs.
std::shared_ptr<SaveToast> SpawnSaveToast(const std::vector<std::wstring>& apps, int64_t end_qpc = 0);

// A one-shot toast whose words come from `what`.
void SpawnInfoToast(const wchar_t* event, const SaveToastInfo& what);

// A one-shot toast for an API app's action (`event` as ombra-ui's LookupToastInfo knows it), naming
// the app through SaveToastInfo: the name is untrusted text, kept off the command line. `seconds`: the
// length the title names, if it names one.
// `reason`: an add-on's failure in its own words, shown under its name. `last_resort`: the folder
// the file went to when its usual ones refused it. `displays_down`: the displays a "recording is down"
// toast names. `icon`: an add-on's picture. `partly`: what a save that failed did write. `title`: a
// held or recovered clip's.
void SpawnAppToast(const wchar_t* event, const std::wstring& app, double seconds = 0, uint32_t count = 0,
                   const std::wstring& reason = {}, const LastResort& last_resort = {},
                   const DisplaysDown& displays_down = {}, const std::wstring& icon = {},
                   const PartlySaved& partly = {}, const std::wstring& title = {});

// A save that failed, went elsewhere or found recording down, into the Earlier list (NoteIfProblem).
void NoteSaveResult(const ReplaySaveResults& r, const std::wstring& app);

// Both entry points use the same ring claims, timestamp, grouping and completion result.
// `app`: the API app asking (its hello name), empty for the user's own save. Read as each save
// starts: Clip saved's popup on spawns the pending toast at the press (it then says how the save
// ended, a failure too, since it is already on screen, and plays the result's sound if its row
// has it on); off, a problem pops up if Problems is on, and otherwise the result's row may still
// want its sound alone. A problem reaches the Earlier list whatever both rows say. `cfg` outlives it.
StartSaveFeedback ReplayFeedback(const Config& cfg, std::wstring app = {});

}  // namespace ombra
