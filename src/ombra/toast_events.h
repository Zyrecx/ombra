// Which Settings row (Appearance > Notifications) a toast event belongs to, which sound it makes,
// and whether that row's popup and sound are on. One table for the engine (every spawn site asks
// it) and ombra-ui (the toast's sound, Settings' table). Header-only: ombra_core and ombra_ui_core
// both use it.
#pragma once

#include "ombra/config.h"

#include <string_view>

namespace ombra {

enum class ToastRow { kClipSaved, kRecording, kScreenshots, kBookmarks, kBuffer, kProblems };

// The three sounds (src/ombra-ui/sounds, scripts/toast-sounds.py). kNone: the pending "save" and a
// clip that starts being held, whose result makes the sound.
enum class ToastSound { kNone, kSuccess, kProblem, kNeutral };

// Every event ombra-ui's LookupToastInfo knows (a ui test checks both ways). The rule: a failure,
// or a result that isn't what was asked (a fallback folder, an original kept, a disk running out),
// is a Problem; "nothing new" / "nothing to record" answer the press itself, so stay on their row
// with the neutral sound, as the buffer's on and off do.
struct ToastEventRow { std::wstring_view event; ToastRow row; ToastSound sound; };
inline constexpr ToastEventRow kToastEventRows[] = {
    {L"save", ToastRow::kClipSaved, ToastSound::kNone},
    {L"clip_held", ToastRow::kClipSaved, ToastSound::kNone},
    {L"save_ok", ToastRow::kClipSaved, ToastSound::kSuccess},
    {L"clip_recovered", ToastRow::kClipSaved, ToastSound::kSuccess},
    {L"save_nothing_new", ToastRow::kClipSaved, ToastSound::kNeutral},
    {L"trim_saved", ToastRow::kClipSaved, ToastSound::kSuccess},
    {L"trim_replaced", ToastRow::kClipSaved, ToastSound::kSuccess},
    // An add-on's clip action ended (engine.cpp, AddonHost's on_end), named after the add-on.
    {L"addon_saved", ToastRow::kClipSaved, ToastSound::kSuccess},
    {L"addon_done", ToastRow::kClipSaved, ToastSound::kSuccess},
    {L"record_started", ToastRow::kRecording, ToastSound::kSuccess},
    {L"record_waiting", ToastRow::kRecording, ToastSound::kNeutral},  // answers the press; the outage has its own
    {L"record_saved", ToastRow::kRecording, ToastSound::kSuccess},
    // The user changed the displays to record, which restarts the engine: their own doing, no problem.
    {L"record_ended_displays", ToastRow::kRecording, ToastSound::kNeutral},
    {L"record_nothing", ToastRow::kRecording, ToastSound::kNeutral},
    {L"record_recovered", ToastRow::kRecording, ToastSound::kSuccess},
    // The bookmark hotkey (save.h PlaceBookmark): its own row, so quieting clips keeps its answer.
    {L"bookmark_added", ToastRow::kBookmarks, ToastSound::kSuccess},
    {L"bookmark_nothing", ToastRow::kBookmarks, ToastSound::kNeutral},
    {L"shot_saved", ToastRow::kScreenshots, ToastSound::kSuccess},
    {L"buffer_on", ToastRow::kBuffer, ToastSound::kNeutral},
    {L"buffer_off", ToastRow::kBuffer, ToastSound::kNeutral},
    {L"buffer_ready", ToastRow::kBuffer, ToastSound::kNeutral},  // a game opened and the buffer started for it
    {L"save_failed", ToastRow::kProblems, ToastSound::kProblem},
    {L"save_partly", ToastRow::kProblems, ToastSound::kProblem},
    {L"save_elsewhere", ToastRow::kProblems, ToastSound::kProblem},
    {L"trim_kept", ToastRow::kProblems, ToastSound::kProblem},
    {L"trim_failed", ToastRow::kProblems, ToastSound::kProblem},
    {L"addon_failed", ToastRow::kProblems, ToastSound::kProblem},
    {L"shot_failed", ToastRow::kProblems, ToastSound::kProblem},
    {L"shot_elsewhere", ToastRow::kProblems, ToastSound::kProblem},
    {L"record_disk_low", ToastRow::kProblems, ToastSound::kProblem},
    {L"record_write_failed", ToastRow::kProblems, ToastSound::kProblem},
    {L"record_ended_driver", ToastRow::kProblems, ToastSound::kProblem},
    {L"record_ended_gpu", ToastRow::kProblems, ToastSound::kProblem},
    {L"record_failed", ToastRow::kProblems, ToastSound::kProblem},
    {L"buffer_storage_lost", ToastRow::kProblems, ToastSound::kProblem},
    {L"cpu_encoder", ToastRow::kProblems, ToastSound::kProblem},
    {L"cpu_encoder_old_driver", ToastRow::kProblems, ToastSound::kProblem},
    {L"cpu_encoder_no_encoder", ToastRow::kProblems, ToastSound::kProblem},
    {L"engine_restart_gpu_hang", ToastRow::kProblems, ToastSound::kProblem},
    // Recording is down (conditions.h OutageNotices), and a save that found nothing because of it.
    {L"recording_down_gpu", ToastRow::kProblems, ToastSound::kProblem},
    {L"recording_down", ToastRow::kProblems, ToastSound::kProblem},
    {L"recording_down_some_gpu", ToastRow::kProblems, ToastSound::kProblem},  // others still record
    {L"recording_down_some", ToastRow::kProblems, ToastSound::kProblem},
    {L"save_recording_down", ToastRow::kProblems, ToastSound::kProblem},
    {L"bookmark_full", ToastRow::kProblems, ToastSound::kProblem},
};

// An event missing from the table is a Problem: it shows rather than going silently ungated.
inline const ToastEventRow* FindToastEvent(std::wstring_view event) {
    for (const ToastEventRow& e : kToastEventRows)
        if (e.event == event) return &e;
    return nullptr;
}
inline ToastRow ToastRowFor(std::wstring_view event) {
    const ToastEventRow* e = FindToastEvent(event);
    return e ? e->row : ToastRow::kProblems;
}
inline ToastSound ToastSoundFor(std::wstring_view event) {
    const ToastEventRow* e = FindToastEvent(event);
    return e ? e->sound : ToastSound::kProblem;
}

inline bool ToastPopupOn(const Config& c, ToastRow row) {
    if (!c.ui_toast_enabled) return false;
    switch (row) {
    case ToastRow::kClipSaved:   return c.ui_toast_on_save;
    case ToastRow::kRecording:   return c.ui_toast_on_record;
    case ToastRow::kScreenshots: return c.ui_toast_on_screenshot;
    case ToastRow::kBookmarks:   return c.ui_toast_on_bookmark;
    case ToastRow::kBuffer:      return c.ui_toast_on_buffer_toggle;
    case ToastRow::kProblems:    return c.ui_toast_on_problem;
    }
    return true;
}
// A recording that ended with a problem is still that recording's end: its toast shows with either
// row on, Recording or Problems, and so does its sound.
inline bool IsRecordingProblem(std::wstring_view event) {
    return event.starts_with(L"record_") && ToastRowFor(event) == ToastRow::kProblems;
}
inline bool ToastPopupOn(const Config& c, std::wstring_view event) {
    return ToastPopupOn(c, ToastRowFor(event)) || (IsRecordingProblem(event) && ToastPopupOn(c, ToastRow::kRecording));
}

// A row's Sound, separate from its Popup; the master switch off silences it too. An app's toast
// always pops up, but its sound still follows the row.
inline bool ToastSoundOn(const Config& c, ToastRow row) {
    if (!c.ui_toast_enabled) return false;
    switch (row) {
    case ToastRow::kClipSaved:   return c.ui_toast_sound_on_save;
    case ToastRow::kRecording:   return c.ui_toast_sound_on_record;
    case ToastRow::kScreenshots: return c.ui_toast_sound_on_screenshot;
    case ToastRow::kBookmarks:   return c.ui_toast_sound_on_bookmark;
    case ToastRow::kBuffer:      return c.ui_toast_sound_on_buffer_toggle;
    case ToastRow::kProblems:    return c.ui_toast_sound_on_problem;
    }
    return true;
}
inline bool ToastSoundOn(const Config& c, std::wstring_view event) {
    return ToastSoundFor(event) != ToastSound::kNone &&
           (ToastSoundOn(c, ToastRowFor(event)) || (IsRecordingProblem(event) && ToastSoundOn(c, ToastRow::kRecording)));
}

// What a spawn site starts: the popup (which plays its own sound when the row has it on), a
// windowless toast process that only plays the sound, or nothing.
enum class ToastShow { kNothing, kSoundOnly, kPopup };
inline ToastShow ToastShowFor(const Config& c, ToastRow row) {
    if (ToastPopupOn(c, row)) return ToastShow::kPopup;
    return ToastSoundOn(c, row) ? ToastShow::kSoundOnly : ToastShow::kNothing;
}
inline ToastShow ToastShowFor(const Config& c, std::wstring_view event) {
    if (ToastPopupOn(c, event)) return ToastShow::kPopup;
    return ToastSoundOn(c, event) ? ToastShow::kSoundOnly : ToastShow::kNothing;
}

}  // namespace ombra
