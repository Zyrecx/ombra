// A tool's clip: the footage from `before` seconds ahead of an event to `after` seconds past it. It
// pins at event - before and tails live footage into a fragmented file, releasing the ring behind
// itself (a crash keeps what was written: open_recording.h), so `after` is bounded by policy (the Extend cap), not by the buffer, and a writer that falls behind fails its own file, never grows memory.
//
// Apart from the user's hotkey save: a clip never takes save_in_flight and never drops the truncate
// cut, so neither one costs the other footage or a busy refusal.
#pragma once

#include "ombra/audio_tracks.h"
#include "ombra/marker.h"
#include "ombra/mux.h"
#include "ombra/open_recording.h"
#include "ombra/ring.h"
#include "ombra/save.h"
#include "ombra/save_context.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace ombra {

// How far past its first event a clip may run, however often it's extended.
inline constexpr double kClipMaxAfterSeconds = 120.0;
// The same for a clip that was ever held (ClipRequest::hold), and how long a hold may last.
inline constexpr double kClipMaxHoldSeconds = 300.0;
// No new footage for this long ends an open clip with what it took: capture paused, Instant Replay
// switched off, the game closed. Live, the pacer appends a tick every frame while armed.
inline constexpr double kClipStallSeconds = 3.0;
// How often an open clip takes the audio encoded so far (AudioTrackHub::DrainClip), well within the
// audio rings' reach.
inline constexpr double kClipDrainSeconds = 1.0;

struct ClipRequest {
    int64_t      event_qpc      = 0;
    double       before_seconds = 0;  // capped at buffer.seconds: the ring holds no more
    bool         before_given   = true;  // false: a default, which never moves an open clip's start
    double       after_seconds  = 0;  // capped at kClipMaxAfterSeconds
    std::wstring title;               // optional; sanitized into the file (or group folder) name
    std::string  app;                 // who asked, as its toast names it: the "clip saved" marker's label
    std::string  marker_app;          // its app's marker key (MarkerTimeline::ForFile); empty: the user's
    uint64_t     id = 0;              // AppClips' id for it, told in the clip_saved event; 0: none
    bool         from_saved_run = false;  // an add-on run a saved clip started asked (PublishClipSaved)
    // More may follow: the clip keeps taking footage past its end until Release (or
    // kClipMaxHoldSeconds past the event), and what no later request asked for is cut again.
    bool         hold   = false;
    uint64_t     holder = 0;  // which connection holds it (AppClips::Release)
};

// Why a clip stopped taking footage.
enum class ClipEnd {
    kReached,       // footage reached the clip's end
    kSegmentEnded,  // a resolution change or rebuild cut the stream: the file ends there
    kClosing,       // the buffer is being rebuilt
    kStalled,       // no new footage for kClipStallSeconds
    kStopped,       // Stop(): the engine is exiting
    kBroken,        // the footage was overwritten before it was written (disk too slow)
};
const char* ClipEndName(ClipEnd end);

// One monitor's open clip. Open on any thread; Run on the clip's own; Extend and Stop from any.
class ClipSession {
public:
    // Pins from the keyframe at or before event - before (TruncateFloor::kIgnore), picks the file
    // and checks the disk for the clip's estimated size. Null on refusal, with `why`: kNothingNew
    // (no footage in reach), kBusy (a buffer reallocation holds the ring), kFailed (no room).
    static std::shared_ptr<ClipSession> Open(SaveContext* ctx, const ClipRequest& request,
                                             const std::wstring* group_folder_name, SaveOutcome* why);
    ~ClipSession();
    ClipSession(const ClipSession&) = delete;
    ClipSession& operator=(const ClipSession&) = delete;

    // Moves the end to `until_qpc` when later. False, and the end unchanged, once the clip stopped
    // taking footage, past the first event + kClipMaxAfterSeconds, or when the disk can't take the
    // longer clip: the caller opens a new clip instead. `from_saved_run`: who asks (ClipRequest).
    // `hold` holds the clip from now on, and moves that limit to kClipMaxHoldSeconds.
    bool Extend(int64_t until_qpc, bool from_saved_run = false, bool hold = false);
    // Ends a hold: the clip ends where its requests asked, at once when it's already past that.
    void Release();
    // Ends the clip with the footage taken so far (a held one: up to its end); Run still writes the file.
    void Stop();
    // Everything its requests asked for is written: only a hold, if anything, keeps it open.
    // `release` ends that hold with it, before another request can join.
    bool PastEnd(bool release = false);
    // The first frame's time.
    int64_t FirstQpc() const { return first_qpc_; }

    struct Result {
        SaveOutcome  outcome = SaveOutcome::kFailed;
        std::wstring path;
        bool         fell_back = false;
        LastResort   last_resort;
        double       seconds   = 0;
        ClipEnd      end       = ClipEnd::kStopped;
        bool         from_saved_run = false;  // every request it took was one (ClipRequest)
        bool         named     = false;  // by the filename template, so a later title may rename it
        bool         replaced  = false;  // a clip that starts earlier took its place: no file, no result
    };
    // Writes the file on the calling thread. `now` reads the clock; `wait` is called when the clip
    // has written everything there is and waits for more (live: a short sleep; tests: feed the ring
    // and move a synthetic clock). Never dies.
    Result Run(const std::function<int64_t()>& now, const std::function<void()>& wait);
    // Leaves ctx->open_clips, after which the engine may tear the context down: called once
    // nothing reads it any more (also by the destructor). StopClipsAndWait waits for it.
    void Close();

private:
    ClipSession() = default;
    enum class Pull { kSample, kWait, kEnd, kFail };
    Pull Step(int64_t now, MuxVideoSample& sample, std::vector<uint8_t>& bytes);
    Pull EndLocked(ClipEnd why);
    // Extend for several monitors' clips at once: all of them or none.
    static bool ExtendAll(ClipSession* const* sessions, size_t count, int64_t until_qpc, bool from_saved_run,
                          bool hold);
    int64_t CapQpc(bool hold) const;  // how far the clip may run, were it (ever) held
    bool    DiskNearlyFull() const;
    // Run's: the file and its crash record, made with the first frame.
    bool OpenFile();
    void TakeAudio();       // what the last drain took, into the file
    void KeepRecordMarkers();
    bool FinishFile(Pull pull);  // false: no plain file
    friend class ClipGroup;

    SaveContext*                         ctx_ = nullptr;
    RingPin                              pin_;
    std::shared_ptr<const SegmentParams> segment_;
    uint32_t                             fps_      = 60;
    int64_t                              qpc_freq_ = 1;
    int64_t                              event_qpc_ = 0;  // its first event's
    double                               bytes_per_second_ = 0;
    ClipDestination                      dest_;
    std::wstring                         takes_name_;  // the file it replaces: its name, once that is gone
    std::optional<AudioTrackHub::ClipAudio> audio_;
    // Markers from the first frame on: the timeline keeps them though the ring lets that footage go.
    MarkerTimeline::Hold                 marker_hold_;
    std::optional<FileClock>             clock_;  // Run's thread, once open
    int64_t                              first_qpc_ = 0;
    std::string                          marker_app_;  // ClipRequest's, as the next three
    std::string                          app_;
    std::wstring                         title_;
    uint64_t                             id_ = 0;

    // until_, hold_, was_held_, from_saved_run_, ended_, stop_, end_, end_qpc_, end_tick_; held across
    // Follow and the end decision.
    std::mutex mutex_;
    int64_t    until_   = 0;      // where the clip ends; held, it takes footage past it
    bool       hold_    = false;
    bool       was_held_ = false;
    bool       from_saved_run_ = false;
    bool       ended_   = false;
    bool       stop_    = false;
    bool       replaced_ = false;  // give up the file: another clip covers it (ClipGroup::Extend)
    ClipEnd    end_     = ClipEnd::kStopped;
    int64_t    end_qpc_ = 0;
    uint64_t   end_tick_ = UINT64_MAX;  // the first tick to cut from the file again (Mp4FragmentedWriter::Cut)
    std::atomic<int64_t> written_qpc_{0};  // the newest AU written, for Extend's disk estimate

    // Run's thread only.
    Mp4FragmentedWriter       writer_;
    OpenRecording             record_;
    bool                      open_          = false;  // the file is there
    uint64_t                  durable_ticks_ = 0;      // of the writer's, at the last look
    std::vector<AuDescriptor> queue_;  // handed out by the pin, not yet written
    size_t                    next_ = 0;
    std::optional<AuDescriptor> written_;  // the newest AU written
    // The AUs a hold wrote past until_ as it was then, oldest first: the cut is the first still past it.
    struct Past { int64_t qpc; uint64_t tick; };
    std::vector<Past>         past_;
    int64_t                   newest_qpc_ = 0;  // the newest AU the tail has seen
    uint64_t                  first_index_ = 0;
    int64_t                   last_drain_  = 0;
    bool                      broken_ = false;
    bool                      listed_ = false;  // in ctx_->open_clips
};

// The folder a multi-monitor clip or recording asked for at `at_qpc` writes each monitor's file into,
// named as a single monitor's file is ("{game} {date} {time}", then " - title"); empty for one monitor.
std::wstring GroupFolderName(const std::vector<SaveContext*>& contexts, int64_t at_qpc, const std::wstring& title);

// One request on every monitor, a thread each, like SaveReplay. `feedback` runs once, on the last
// clip thread, with every monitor's result.
class ClipGroup {
public:
    // Takes `request` into every monitor's clip, or into none (ClipSession::Extend's false): the end
    // moves out to its `after`, a title it brings becomes the clip's, and when it reaches back past
    // the first frame while the ring still holds that footage, clips from there take over.
    bool Extend(const ClipRequest& request);
    void Release();
    std::shared_future<ReplaySaveResults> Done() const { return done_; }

private:
    struct Operation;
    static void RunClip(std::shared_ptr<Operation> op, std::shared_ptr<ClipSession> session, size_t monitor);
    // Clips from `request`'s start for every monitor whose clip starts later; empty when none would
    // start earlier or one can't be opened.
    std::vector<std::shared_ptr<ClipSession>> OpenEarlier(const ClipRequest& request);
    friend std::shared_ptr<ClipGroup> StartClip(const std::vector<SaveContext*>&, const ClipRequest&,
                                                SaveFeedback);
    std::shared_ptr<Operation>                op_;
    std::vector<std::shared_ptr<ClipSession>> sessions_;
    std::vector<size_t>                       monitors_;  // each session's place in the contexts
    std::shared_future<ReplaySaveResults>     done_;
};
std::shared_ptr<ClipGroup> StartClip(const std::vector<SaveContext*>& contexts, const ClipRequest& request,
                                     SaveFeedback feedback = {});

// The clips apps asked for, one open clip per app: a request from an app whose own clip is still
// taking footage joins it (one file per combo, ClipGroup::Extend) instead of opening a second; past
// the cap, or once the clip ended, it opens a new one. The user's hotkey saves never come through here.
// Thread-safe: one per engine, shared by every pipe client.
class AppClips {
public:
    struct Started {
        uint64_t                              id       = 0;  // the clip's id for this engine run
        bool                                  extended = false;  // joined the app's open clip
        std::shared_future<ReplaySaveResults> done;
    };
    // nullopt once Close() ran. `feedback` is made only for a new clip; an extension calls its
    // `extended`.
    std::optional<Started> Request(const std::string& app, const std::vector<SaveContext*>& contexts,
                                   const ClipRequest& request, const StartClipFeedback& feedback = {});
    // Ends `holder`'s holds (ClipRequest::holder): its app said so, or its connection closed. False
    // when it held nothing.
    bool Release(uint64_t holder);
    bool Holds(uint64_t holder);
    // Engine exit, before StopClipsAndWait: refuses every request from now on.
    void Close();

private:
    struct Open {
        uint64_t                   id = 0;
        std::shared_ptr<ClipGroup> group;
        std::function<void(int64_t, const ClipRequest&)> extended;  // its ClipFeedback's
        std::vector<uint64_t>      holders = {};  // held until the last lets go
    };
    std::mutex                       mutex_;  // held across StartClip: one app can't open two at once
    std::vector<std::pair<std::string, Open>> open_;  // by app; a finished clip is dropped lazily
    uint64_t                         next_id_ = 1;
    bool                             closed_  = false;
};

// Before a buffer reallocation, which an open clip refuses: when holds are all that keeps clips open
// on `contexts`, ends them and waits (kHoldEndWaitMs at most) for the files. Otherwise nothing changes.
void EndHoldsPastEnd(const std::vector<SaveContext*>& contexts);
inline constexpr uint32_t kHoldEndWaitMs = 3000;

// Engine exit: ends every clip and recording open on `ctx` with what it took and waits until their
// files are written.
void StopClipsAndWait(SaveContext* ctx);

// True while a clip or recording is open on `ctx` (the update's idle gate).
bool ClipsOpen(SaveContext* ctx);

}  // namespace ombra
