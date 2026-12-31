// The save path: pin the video ring and every audio ring over [t_end - buffer_seconds, t_end),
// build the audio tracks (grouping/mixing by group_id, gain, optional full-mix track), and mux.
#pragma once

#include "ombra/conditions.h"
#include "ombra/last_resort.h"
#include "ombra/save_context.h"
#include "ombra/util.h"

#include <cstdint>
#include <functional>
#include <future>
#include <memory>
#include <string>
#include <vector>

namespace ombra {

enum class SaveOutcome {
    kSaved,
    // Under kMinClipSeconds of footage in the window: right after a truncate save (a double press)
    // or right after the engine starts. Nothing is written and no barrier is dropped, so the next
    // real save keeps that footage.
    kNothingNew,
    kFailed,  // output folder or file write failed; see the log
    kBusy,
};

inline constexpr double kMinClipSeconds = 1.0;

const char* SaveOutcomeName(SaveOutcome outcome);

// `path` ending in `ext` (".mp4"). Only a trailing .mp4 on the file name itself is
// replaced: a template without an extension, a dotted game name or a dotted folder name
// (C:\Users\john.doe) must never lose text.
std::wstring WithContainerExtension(const std::wstring& path, const std::wstring& ext);

// One file-name component with every character Windows rejects (<>:"/\|?* and controls) replaced
// by '_'. output.filename is user-typed and {game} comes from a process name.
std::wstring SanitizeFileName(std::wstring name);

// Room a clip of `video_bytes` asks the disk for: the margin covers the audio and the MP4's index.
inline uint64_t ClipRoomNeeded(uint64_t video_bytes) { return video_bytes + video_bytes / 8 + (16u << 20); }

// A tool's clip title as it goes into a file or folder name: sanitized, at most 64 characters
// (SanitizeFolderName's cap), so a long one can't push the name past NTFS's limit.
std::wstring ClipTitleForName(const std::wstring& title);

// "name - title" for a file or folder, `name` alone without a title. A name too long for the disk is cut
// before the title, which RetitleClips must find again.
std::wstring TitledName(std::wstring name, const std::wstring& title);

// Where a clip asked for at `t_end` is written: the output.filename template under output.root (or
// ctx->out_path when a test set one), never over an existing file or a name another save or clip
// holds (`reservation`, until the destination is destroyed). `group_folder_name` as for DoSave;
// `title`, when non-empty, ends a single file's name. When output.root can't take `room_needed`
// bytes, ctx->fallback_root, then ctx->last_resorts (`fell_back` for both). Empty path: none can
// (logged under `log_tag`).
struct ClipDestination {
    std::wstring          path;
    bool                  fell_back = false;
    LastResort            last_resort;
    std::shared_ptr<void> reservation;
    // When output.root and the fallback both refused: why each did (`fallback` keeps an empty
    // refusal when there was none to try, `fallback_is_main` when that is because it is the folder
    // that just refused) and what the clip needed.
    FolderCheck main, fallback;
    bool        fallback_is_main = false;
    uint64_t    needed_bytes = 0;
};
// The error report for a clip, save or recording that output.root and the fallback both refused,
// with `dest`'s reasons as context.
void ReportNoRoom(const ClipDestination& dest, const char* code, const char* detail);
// Moves `full` (ending in `ext`) to the first name neither on disk nor held by another save, clip
// or recording (`_001` on), and holds it until the returned token is destroyed.
std::shared_ptr<void> ReserveClipName(std::wstring& full, const std::wstring& ext);
// Gives finished clips the title their app settled on: `paths` were named with `from` (PickClipPath's
// title), and come back with their names now. `folder`: the title is in the folder they share, one per
// monitor. A file or folder that can't be renamed (open in a player, say) keeps its name.
void RetitleClips(std::vector<std::wstring>& paths, bool folder, const std::wstring& from, const std::wstring& to);
ClipDestination PickClipPath(SaveContext* ctx, int64_t t_end, const std::wstring* group_folder_name,
                             const std::wstring& title, uint64_t room_needed, const char* log_tag);

// One monitor's save.
struct ReplaySaveResult {
    SaveOutcome outcome = SaveOutcome::kBusy;
    std::wstring path;       // the first of `paths`
    bool fell_back = false;  // written to ctx->fallback_root or a last-resort folder: output_root couldn't take it
    double seconds = 0;      // the files' length together: shorter than the buffer after a recent save
    LastResort last_resort;
    // Every file written, oldest first: "... part 1.mp4", "... part 2.mp4" when the
    // video format changed on the way (another GPU, codec or size). kFailed can still have some, if only one of them failed.
    std::vector<std::wstring> paths;
    uint32_t parts = 0;         // how many files the footage makes; 0 if it never got that far
    bool retry_helps = true;    // false: a file failed for a reason a second press finds again
};

// `group_folder_name`, when non-null, names the subfolder a multi-monitor SaveReplay action
// writes each monitor's files into. Clears ctx->save_in_flight on every
// return path and records a telemetry event. Never dies on I/O.
ReplaySaveResult DoSave(SaveContext* ctx, int64_t t_end, const std::wstring* group_folder_name = nullptr);

struct ReplaySaveResults {
    SaveOutcome outcome;
    std::vector<ReplaySaveResult> monitors;  // input order, including busy monitors
    std::wstring game;  // the game's folder name when the save started, as its files are named; empty off one
    double down_seconds = 0;  // kNothingNew with recording down on every display: for how long; else 0
    // Only some displays were down at a save's press or a clip's end: which; else none.
    DisplaysDown displays_down;
    bool can_repeat = false;  // SaveReplay's: pressed again it reaches the same footage, which a clip's request doesn't
};

// What a save that failed did write (kFailed with some files); Any() is false for every other result.
PartlySaved PartlySavedOf(const ReplaySaveResults& r);
// The event a save ended in, as its toast shows it (toast_events.h rows); null for a busy one, which
// no popup was showing.
const wchar_t* SaveResultToast(const ReplaySaveResults& r);
// What to tell the user about recording on the displays `contexts` record.
RecordingDown RecordingDownNow(const std::vector<SaveContext*>& contexts);
// Its displays when only some are down, else none: what a clip's toast adds.
DisplaysDown SomeDisplaysDown(const std::vector<SaveContext*>& contexts);
// Fills down_seconds, once `outcome` is known.
void NoteOutage(ReplaySaveResults& results, const std::vector<SaveContext*>& contexts);
// The whole action's result, once: `outcome` folds the monitors (any failed or busy one makes it
// kFailed); a monitor's `fell_back` means its clip went to another folder than output.root.
using SaveFeedback = std::function<void(const ReplaySaveResults&)>;
using StartSaveFeedback = std::function<SaveFeedback()>;

// What an app's clip (clip.h AppClips) tells its toast: `done` with the result, as a save's;
// `extended` each time a request joins it, with the clip's new end and that request (clip.h; one that
// holds the clip may move the end on for minutes).
struct ClipRequest;
struct ClipFeedback {
    SaveFeedback                                                         done;
    std::function<void(int64_t until_qpc, const ClipRequest& request)> extended;
};
// Made once per new clip, with the end its footage runs to (event + after) and its request.
using StartClipFeedback = std::function<ClipFeedback(int64_t until_qpc, const ClipRequest& request)>;

// Claims all available rings before returning, then saves them concurrently at one timestamp.
// The caller may wait for the result (pipe) or discard the future (hotkey). Feedback resolves
// once for the whole action. Any failure/busy monitor prevents an unqualified success toast.
std::future<ReplaySaveResults> SaveReplay(const std::vector<SaveContext*>& contexts,
                                        const StartSaveFeedback& feedback = {});

// Where a marker at `qpc` stands against the footage the rings hold. `oldest_qpc`: the oldest held
// frame, MarkerTimeline::Add's reach (INT64_MAX when nothing is held). `covered`: held frames reach
// `qpc`, give or take a frame; a recording ring also kMarkerTrailSeconds past its newest frame (it
// trails "now" by the encode, and the frames after it are on their way); a stalled or disarmed one
// doesn't. An app's marker needs `covered`.
struct MarkerReach {
    int64_t oldest_qpc;
    bool    covered;
};
MarkerReach MarkerReachAt(const std::vector<SaveContext*>& contexts, int64_t qpc);

// Ombra's "clip saved" marker at `qpc` (the moment saved), labelled with the app that asked for the
// clip (empty: the user). Called once per action, after its files collected their markers: a clip
// doesn't carry its own.
void PlaceClipSavedMarker(const std::vector<SaveContext*>& contexts, int64_t qpc, const std::string& app);

// The user's bookmark (hotkeys.bookmark) at `qpc`: a "Bookmark" marker under kUserMarkerKey, so
// every file covering the moment gets it as a chapter: the next clip, an open recording, any app's
// file. kNoFootage when nothing covers the moment (Instant Replay off or in standby, the buffer not
// holding it yet, and nothing recording): no file could ever show it.
enum class BookmarkResult { kAdded, kNoFootage, kFull };
inline constexpr const char* kBookmarkLabel = "Bookmark";
BookmarkResult PlaceBookmark(const std::vector<SaveContext*>& contexts, int64_t qpc);

// The clip_saved event (protocol.h) for an action that saved at least one file: `app` asked for it
// (empty: the user), `clip_id` is its AppClips id (0: none). Its files also go to
// SaveContext::on_clip_saved, unless a run a saved clip started asked for them
// (`from_saved_run`): that would start such runs without end.
void PublishClipSaved(const std::vector<SaveContext*>& contexts, const ReplaySaveResults& results,
                      const std::string& app, uint64_t clip_id, bool from_saved_run = false);

}  // namespace ombra
