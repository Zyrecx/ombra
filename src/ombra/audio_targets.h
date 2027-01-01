// What each sound source should record as apps and games come and go, when every capture may close, and
// the states the Audio settings show. Pure code: what captures is audio.h's.
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace ombra {

// Per-app source targeting, re-evaluated continuously by the engine's audio target watcher
// (main.cpp) so a target that starts, exits or relaunches after Ombra is picked up. Pure functions,
// covered by schematest.
struct RunningProcess {
    uint32_t     pid        = 0;
    uint32_t     parent_pid = 0;
    std::wstring exe;
};

// The root of the running process tree named `exe` (case-insensitive): a match whose parent isn't
// also a match. Discord, browsers and the Riot client run several same-named processes and play
// audio from a child, so the tree modes need the root. 0 if nothing named `exe` is running.
uint32_t FindTargetRootPid(const std::vector<RunningProcess>& processes, const std::wstring& exe);

enum class AudioTargetCapture { kNothing, kTargetOnly, kAllExceptTarget, kAllDesktop };

// What a mode "only"/"all_except"/"game_only" source should capture, given its target's PID
// (0 = not running, or no game detected). A missing target records silence for only/game_only:
// falling back to the whole desktop mix put duplicate copies of it on every app track.
AudioTargetCapture WantedTargetCapture(const std::string& mode, uint32_t target_pid);

// What any source should capture: nothing while switched off, otherwise WantedTargetCapture for a
// loopback source. kAllDesktop means the source's own endpoint -- its render device's loopback, or
// the microphone for kind "input" (which has no mode).
AudioTargetCapture WantedSourceCapture(bool enabled, const std::string& kind, const std::string& mode,
                                       uint32_t target_pid);
// Whether a source's capture depends on a running process (mode only/all_except/game_only).
bool AudioSourceHasTarget(const std::string& kind, const std::string& mode);
const char* AudioTargetCaptureName(AudioTargetCapture capture);

// The audio target watcher's (main.cpp) per-source poll state: what is actually running right now,
// as opposed to what WantedTargetCapture says is wanted this poll. Pulled out as its own pure state
// machine (DecideTargetWatcherAction/NextTargetWatcherState below) so the watcher's start/relaunch/
// retry logic is testable without a live WASAPI process-loopback client.
struct TargetWatcherState {
    bool               started    = false;
    AudioTargetCapture capture    = AudioTargetCapture::kNothing;
    uint32_t           pid        = 0;
    uint32_t           failed_pid = 0;  // last pid whose process-loopback activation failed
};

// Whether this poll should (re)activate the target, and whether doing so is a retry of a
// previously-failed activation (the caller only warn-logs a fresh failure, not a repeat one).
// False with retrying=false means "already running what's wanted, nothing to do." False with
// retrying=true means "still failing, not yet due for its next 3-poll retry attempt."
struct TargetWatcherDecision {
    bool act      = false;
    bool retrying = false;
};
TargetWatcherDecision DecideTargetWatcherAction(const TargetWatcherState& cur, AudioTargetCapture want,
                                                 uint32_t want_pid, int poll, int snapshot_every_polls);

// The state to record after attempting `want`/`want_pid` this poll. `activation_failed` is
// StartProcessLoopback's return value negated — meaningful only when `want` is kTargetOnly or
// kAllExceptTarget; ignored otherwise (kAllDesktop/kNothing don't call StartProcessLoopback at all,
// so they can't fail). The caller still owns the actual Stop()/Start()/StartProcessLoopback() I/O
// and any logging; this only computes what state that I/O left the source in.
TargetWatcherState NextTargetWatcherState(AudioTargetCapture want, uint32_t want_pid, bool activation_failed);

// Whether the audio target watcher should hold every capture closed so the machine can sleep.
// An open WASAPI stream (mic or loopback) counts as an audio stream to Windows: it keeps the USB
// audio endpoint powered, exempts the process from Desktop Activity Moderation and stops Modern
// Standby reaching low-power idle (powercfg /sleepstudy: "Audio Streams: ombra.exe", 99% of a night).
// Closing on display-off alone would lose audio still wanted (a Discord call with the
// screen locked, then Alt+F10), so captures close only once the display has been off AND every
// output device silent for `kHoldPolls` consecutive polls (1 s each), and reopen on the first poll
// that sees the display on or any output audible. Nothing is lost by the hold itself: what it
// skips was silence, except a mic heard while every output is silent. Dimmed counts as on.
class AudioStandbyGate {
public:
    static constexpr int kHoldPolls = 300;
    bool Update(bool display_off, bool output_audible) {
        if (!display_off || output_audible) { idle_polls_ = 0; return false; }
        if (idle_polls_ < kHoldPolls) ++idle_polls_;
        return idle_polls_ >= kHoldPolls;
    }
private:
    int idle_polls_ = 0;
};

// What the Audio settings page shows on each source's card (audio_status pipe request). A coarse
// state, never a level: levels don't go over the pipe.
enum class AudioSourceState {
    kLive,     // capturing, and something audible arrived in the last kAudibleHoldSeconds
    kQuiet,    // capturing, nothing audible (speakers stream zeros; idle USB outputs send nothing)
    kWaiting,  // only: the target app isn't running
    kNoGame,   // game_only: no game detected
    kFailed,   // the app is running but process-loopback activation failed (retried every 3 s)
    kOff,      // switched off (audio.sources[].enabled = false): nothing captured
    kPaused,   // on, but closed for now: nothing is recording, so nothing would keep it
};
const char* AudioSourceStateName(AudioSourceState state);

// Twice-plus the overlay's 1 s poll, so a tag doesn't flicker between words of speech.
constexpr double kAudibleHoldSeconds = 2.5;

// `watch` is null for a source without a target (mode "all", microphones): those always capture
// while enabled. `last_audible_qpc` is AudioTrackHub::LastAudibleQpc (0 = never).
AudioSourceState ClassifyAudioSource(bool enabled, const std::string& mode, const TargetWatcherState* watch,
                                     int64_t last_audible_qpc, int64_t now_qpc, int64_t qpc_freq);

// What the audio target watcher is running, per source, for audio_status on a pipe thread. Only
// the watcher writes it: Init when its source list changes, SetWatch as it starts and stops
// captures. Off every capture and encode path.
class AudioSourceBoard {
public:
    struct Entry {
        std::string id;
        std::string mode;
        bool        watched = false;  // has a target; starts not-yet-started (kWaiting/kNoGame)
        bool        enabled = true;
        size_t      slot    = 0;      // the source's AudioTrackHub slot
    };
    // `watch`: per entry, what is running now (empty: nothing yet). One lock, so audio_status never
    // reads a new list without its watch states.
    void Init(std::vector<Entry> entries, std::vector<TargetWatcherState> watch = {});
    void SetWatch(size_t source, const TargetWatcherState& state);
    void SetPaused(bool paused);  // every capture closed because every ring is released

    struct Status {
        std::string      id;
        AudioSourceState state = AudioSourceState::kQuiet;
    };
    // `last_audible_qpc` takes an Entry::slot.
    std::vector<Status> Snapshot(const std::function<int64_t(size_t)>& last_audible_qpc, int64_t now_qpc,
                                 int64_t qpc_freq) const;

private:
    mutable std::mutex              mutex_;
    std::vector<Entry>              entries_;
    std::vector<TargetWatcherState> watch_;
    bool paused_ = false;
};

}  // namespace ombra
