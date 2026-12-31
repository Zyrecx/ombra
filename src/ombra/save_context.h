// What a save, an open clip and a recording work from: one pipeline's ring, the shared audio and
// markers, and the settings that name a file.
#pragma once

#include "ombra/conditions.h"
#include "ombra/config.h"
#include "ombra/video_codec.h"

#include <atomic>
#include <cstdint>
#include <ctime>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace ombra {

class AudioTrackHub;
class ClipSession;
class EventHub;
class MarkerTimeline;
class RecordingSession;
class Ring;

// What a save needs from a live BufferController, as its own interface so a test can hand
// SaveContext::controller a canned folder name.
class GameFolderSource {
public:
    virtual ~GameFolderSource() = default;
    virtual std::wstring CurrentGameFolder() const = 0;
};

// width/height are the encoded size (what the SPS says); source_width/height what is captured,
// which is what the quality preset's bitrate derivation scales by capture.resolution.
struct PipelineParams {
    std::vector<uint8_t> codec_header;
    VideoCodec           codec          = VideoCodec::H264;
    uint32_t             width          = 0;
    uint32_t             height         = 0;
    uint32_t             source_width   = 0;
    uint32_t             source_height  = 0;
    uint32_t             picture_width  = 0;  // the image inside the coded size
    uint32_t             picture_height = 0;
    uint32_t             fps            = 0;
};

// What a save needs from the PipelineSupervisor that fills its ring. Any thread; none of them waits
// for a rebuild.
class PipelineStatus {
public:
    virtual ~PipelineStatus() = default;
    virtual PipelineParams                 CurrentParams() const    = 0;
    virtual std::optional<RecordingOutage> CurrentOutage() const    = 0;
    virtual bool                           WaitingForTarget() const = 0;
    virtual bool                           Armed() const            = 0;
};

// Everything a save triggered from the hotkey or tray needs, one per pipeline.
struct SaveContext {
    Ring*                ring = nullptr;
    // Every pipeline shares the one hub (there is one set of audio devices whatever the monitor
    // count); it serializes concurrent saves itself. Null: a video-only save.
    AudioTrackHub*       audio = nullptr;
    double               buffer_seconds = 60.0;
    std::wstring         out_path;
    std::atomic<uint32_t> fps{60};  // a settings Save writes it while a save may read it
    PipelineStatus*      supervisor = nullptr;
    GameFolderSource*    controller = nullptr;
    bool                 per_game_folders = false;
    std::string          output_root = OMBRA_DEFAULT_OUTPUT_ROOT;
    // Where a clip goes when output_root can't take it (FallbackClipsDir); empty: none.
    std::wstring         fallback_root;
    // Where it goes when that can't either (LastResortClipsDirs), in order, given the bytes it
    // needs; null: the save fails.
    std::function<std::vector<std::wstring>(uint64_t)> last_resorts;
    std::string          output_filename = "{game} {date} {time}{monitor_suffix}";
    std::string          save_overlap_policy = "truncate";
    // {monitor_suffix} for this pipeline's saved filenames — "" for the sole
    // pipeline or the first of several (matches every single-monitor build to date byte-for-byte),
    // " - <name>" for every other monitor (MonitorSpec::suffix, config.h).
    std::wstring         monitor_suffix;
    // MonitorSpec::label (config.h), always non-empty — the per-monitor filename used inside a
    // save's group folder when N>1 pipelines exist (see DoSave's group-folder branch, save.cpp).
    std::wstring         monitor_label;
    // MonitorSpec::device: whose refresh rate capture.framerate 0 ("match display") resolves to.
    std::string          monitor_device = "primary";
    // encode.bitrate_kbps: the floor of an open clip's disk estimate (clip.cpp).
    std::atomic<uint32_t> bitrate_kbps{0};
    // The user's hotkey save. A tool's clip never takes it (open_clips below), so neither costs the
    // other footage or a busy refusal.
    std::atomic<bool>    save_in_flight{false};
    // SaveReplay actions whose last worker may still read this context. It outlasts save_in_flight,
    // which lets the next save in as soon as the file is written; exit waits for both.
    std::atomic<int>     saves_finishing{0};
    std::atomic<int>     save_count{0};
    // The engine's one marker timeline, shared by every pipeline; null: no markers.
    MarkerTimeline*      markers = nullptr;
    // The engine's pipe events (events.h), shared likewise; null: none raised.
    EventHub*            events = nullptr;
    // Given the files of each saved clip (PublishClipSaved), for the add-ons that run on them. Called
    // on the save's own thread, so it only queues; null: nobody is told.
    std::function<void(const std::vector<std::wstring>&)> on_clip_saved;
    // Where an open clip or a recording keeps its crash record (open_recording.h); empty: none kept.
    std::wstring         open_records_dir;

    // Tools' clips open on this pipeline (clip.h), under clip_mutex. A buffer reallocation refuses
    // while any is open and sets clips_blocked meanwhile, so none opens between its check and the
    // rebuild (the audio hub's Resize would drop what a clip hasn't drained).
    std::mutex                clip_mutex;
    std::vector<ClipSession*> open_clips;
    // Recordings (recording.h) likewise: they block a reallocation for as long as they run.
    std::vector<RecordingSession*> open_recordings;
    bool                      clips_blocked = false;

    // Instant Replay's reach (ApplyReplayReach, recording.h). A recording keeps capture armed with
    // the switch off, and that footage is the recording's alone: saves and clips take nothing
    // before replay_floor_qpc, and while the switch is off (replay_off_qpc, else 0) nothing after it.
    std::atomic<int64_t>      replay_floor_qpc{0};
    std::atomic<int64_t>      replay_off_qpc{0};

    std::mutex           last_save_mutex;
    std::wstring         last_save_path;
    int64_t              last_save_qpc = -1;
};

// Guards the moment a live change replaces the Config and SaveContext's strings. Readers off the
// pipe's own lock (a hotkey on the pump thread, a screenshot request, a save's thread) take it: without
// it, reading output_root while it's replaced can read freed memory. It's separate from the pipe
// handler's lock because that one is held through a whole rebuild, which must not stall the message pump.
std::mutex& LiveConfigMutex();

// {date}/{time} come from `at` (local time) when given, else from the current time.
std::wstring FormatFilename(const std::string& template_str, const std::wstring& game_name,
                            const std::wstring& monitor_suffix, const std::tm* at = nullptr);
// Local wall-clock time of `qpc` (a hotkey press, a tool's event), so a clip is named for when it was
// asked for, not for when the save reached naming it. Outside the last ten minutes (a synthetic test
// timeline) it falls back to now.
std::tm LocalTimeAtQpc(int64_t qpc);

// Ring::SetMaxAge for a save length: saves pin [t_end - buffer_seconds, t_end], plus 2 s for the
// hotkey-to-Pin gap. Anything that changes how far back a save reaches must go through this.
int64_t RingMaxAgeQpc(double buffer_seconds);
// The audio rings' max age: a video save starts at the keyframe at or before its floor
// (Ring::PinCovering), up to one keyframe interval earlier, and its audio starts there too. Covers
// encode.keyframe_sec's maximum, so the setting needs no live resize; at most ~10 s of AAC a track.
int64_t AudioRingMaxAgeQpc(double buffer_seconds);

}  // namespace ombra
