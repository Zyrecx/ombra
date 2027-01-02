// BufferController: the one owner of "should the pipelines be recording right now?".
//
// Inputs, all funnelled here so no other caller races it with a direct SetArmed():
//   - the Instant Replay switch (set_armed pipe command, hotkeys.toggle_buffer): SetUserEnabled.
//   - capture.mode ("When"): "desktop" = Always, "game" = Only in games.
//   - capture.target ("What"): "monitor" | "game" | "window", plus capture.target_window.
//   - what's on screen: a 1 s poll of the top-level windows (SnapshotTargetWindows).
//   - the display state: SetDisplayOff, from the engine window's power notification.
//
// The rule (WantArmed): nothing records on a PC with every display off (Modern Standby would
// otherwise encode duplicates all night). A recording (HoldRecording) records whatever the switch and
// When say, and switched off records nothing else. One window records while its program has a
// window, whatever When says. Otherwise Always records all the time and Only in games while a
// window the Games list calls a game exists -- foreground or not, so alt-tabbing never stops it
// (replacing foreground arming and its 30 s grace period). Losing the
// target disarms only after kDisarmSettleMs, because every disarm->arm cycle drops a ring barrier
// and a save can't reach past one: a game recreating its window must not cost the buffer.
// Recording "The game" or One window pauses while that program is in exclusive fullscreen, a running
// recording included: capture would get the desktop. Recording displays goes on.
//
// The foreground hook stays for one job: scoring a program the list doesn't know (GPU 3D load +
// fullscreen coverage). A hit counts as a game for the rest of the run (GameLibrary::
// NoteHeuristicArm) and lands in the Games page's "Looked like a game".
//
// THREADING: SetWinEventHook's callback (WINEVENT_OUTOFCONTEXT) runs on the thread that installed
// it, inside its message pump -- wmain's pump thread, the one that latches WM_HOTKEY's t_end. So
// the hook is installed once in Start() (on that thread), never from a reconfig thread, and the
// callback only latches the window. Everything slow (PDH, window enumeration, version resources)
// runs on the worker thread.
#pragma once

#include "ombra/fullscreen.h"
#include "ombra/game_library.h"
#include "ombra/gpu_types.h"
#include "ombra/gpuwatch.h"
#include "ombra/supervisor.h"
#include "ombra/window_target.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace ombra {

// FileDescription first, ProductName as a fallback -- the name Windows' own Volume Mixer shows for
// a process. Returns empty if the file has no version resource; callers fall back to the exe name.
// Hits disk (GetFileVersionInfoW); never call it from the WinEventHook callback.
std::wstring ReadVersionResourceName(const std::wstring& exe_path);

// The heuristic for a foreground program: the Games list decides whenever it knows the program;
// only an unknown one falls back to the confidence score (0..100, ComputeGameConfidence), and an
// arm made that way is `heuristic`.
struct GameArmDecision {
    bool arm       = false;
    bool heuristic = false;
};
constexpr double kGameArmThreshold = 55.0;
GameArmDecision DecideGameArm(GameVerdict verdict, double confidence);
// Whether to score the focused window again, an unknown program that hasn't armed yet.
bool ForegroundRescoreDue(int64_t ms_since_focus, int64_t ms_since_score);
// A game's name as one safe path component: no illegal characters, at most 64 of them, never a
// reserved device name (with or without an extension).
std::wstring SanitizeFolderName(const std::wstring& raw);

struct ArmInputs {
    bool user_enabled   = true;   // the Instant Replay switch
    bool only_in_games  = false;  // capture.mode == "game"
    bool window_target  = false;  // capture.target == "window"
    bool target_present = false;  // One window: its program has a window. Otherwise: a game window exists.
    bool display_off    = false;  // Windows reports every display off
    bool recording      = false;  // a recording is running (BufferController::HoldRecording)
    bool exclusive      = false;  // "The game"/One window: it runs in exclusive fullscreen, where there's no picture of it
};
bool WantArmed(const ArmInputs& in);
// Whether these settings need the screen polled: for the arm decision, or to follow the game "The
// game" records. Always + displays doesn't: it looks only when the foreground changes.
bool NeedsWindowPoll(const std::string& mode, const std::string& capture_target);

// Arming is immediate. A disarm because the target went away waits until it has been missing for
// `settle_ms` (its return cancels it). Immediate: the user switched recording off with no recording
// running, or the target went into exclusive fullscreen, where every further second would record the
// desktop. Returns the armed state to apply.
struct ArmState {
    bool    armed         = false;
    bool    leaving       = false;
    int64_t leaving_since = 0;
};
bool StepArm(ArmState& state, const ArmInputs& in, int64_t now_ms, int64_t settle_ms);
// Not measured: display recordings do not show how long a game's
// window is gone while it recreates it. 10 s of extra recording after a game closes costs nothing;
// a barrier mid-match costs the footage before it.
constexpr int64_t kDisarmSettleMs = 10'000;

class BufferController : public GameFolderSource {
public:
    // `supervisors` and `games` are not owned and must outlive the controller. `games` null: no
    // program is a game (tests).
    BufferController(std::string mode, std::string capture_target, std::string target_window,
                     std::vector<PipelineSupervisor*> supervisors, GameLibrary* games = nullptr);
    // Single pipeline, Always, displays: the test modes and tests.
    explicit BufferController(PipelineSupervisor* supervisor);
    ~BufferController();

    // Whether the pipelines should start armed: only Always + a display target is known without
    // looking at the screen. Everything else boots disarmed and the worker's first pass arms it.
    static bool InitialArmed(const std::string& mode, const std::string& capture_target);

    // Installs the foreground hook and starts the worker. Call on the thread that pumps messages.
    void Start();
    void Stop();

    // Live config (reconfig.cpp): record the value and wake the worker.
    void SetMode(const std::string& mode);
    void SetTarget(const std::string& capture_target, const std::string& target_window);

    // The Instant Replay switch. Off disarms at once, unless a recording runs; on lets the rule decide.
    void SetUserEnabled(bool enabled);

    // Keeps capture armed for a recording until the returned hold is dropped, whatever the switch
    // and When say (only every display off still disarms). While one is held "The game" records the
    // display when no game is open, as Always does; One window still waits for its window. The
    // controller must outlive the hold.
    std::shared_ptr<void> HoldRecording();

    // Every display off: disarms after kDisarmSettleMs, so a brief blank costs no barrier. Arming
    // again on the way back is immediate. Called on the pump thread: only latches and wakes.
    void SetDisplayOff(bool off);

    // Test seam: the windows Evaluate sees, in place of SnapshotTargetWindows. Set before Start.
    void SetWindowSnapshotForTest(std::function<std::vector<WindowCandidate>()> snapshot) {
        window_snapshot_ = std::move(snapshot);
    }
    // Called on the worker thread when the game being recorded changes: its exe's full path, or empty
    // when recording stops being for a game (it closed, the buffer disarmed, Stop). Same exe in a new
    // window is the same game; the settle after a game leaves still counts as its time. Also its name
    // (empty with the exe) and the qpc it changed at: when the game was last seen, not the settle's end.
    // Set before Start.
    using GameSessionSink = std::function<void(const std::wstring& exe_path, const std::wstring& name, int64_t qpc)>;
    void SetGameSessionSink(GameSessionSink sink) { game_sink_ = std::move(sink); }
    // Called on the worker thread when a game opens and the replay buffer starts for it (Only in games):
    // its name. Once while it stays open, whatever happens to the display or the focus; never for one
    // that was already open when the engine, the switch or the mode began to count. Set before Start.
    using GameReadySink = std::function<void(const std::wstring& name)>;
    void SetGameReadySink(GameReadySink sink) { game_ready_sink_ = std::move(sink); }
    // Called on the worker thread, in every mode, when the focused window's program starts or stops
    // being a game (GameLibrary::GameFilter): its name, or empty. The hotkeys poll while one is
    // focused (hotkeys_win.h). Set before Start.
    using ForegroundGameSink = std::function<void(const std::wstring& name)>;
    void SetForegroundGameSink(ForegroundGameSink sink) { foreground_game_sink_ = std::move(sink); }
    // Called on the worker thread, in every mode, armed or not, when the focus moves: the focused
    // game's exe (full path), shown name and process, or empties when it isn't a game. The add-ons'
    // "game" trigger (AddonHost::SetGame). Set before Start.
    using GameProcessSink = std::function<void(const std::wstring& exe_path, const std::wstring& name, uint32_t pid)>;
    void SetGameProcessSink(GameProcessSink sink) { game_process_sink_ = std::move(sink); }
    // Called on the pump thread (the one Start and the window procedure run on) at every change of the
    // window in front, before anything is known of it. It must only wake something. Set on that thread.
    void SetFrontChangedSink(std::function<void()> sink) { front_changed_sink_ = std::move(sink); }
    // Called once per change, on whichever thread made it: the Instant Replay switch (UserEnabled),
    // and whether footage is being kept (the supervisors' armed state). Set before Start.
    using ChangeSink = std::function<void(bool on)>;
    void SetReplaySink(ChangeSink sink) { replay_sink_ = std::move(sink); }
    void SetBufferingSink(ChangeSink sink) { buffering_sink_ = std::move(sink); }
    // Called with the switch and whether a recording runs whenever either changes, before the switch
    // reads the new value (so no save sees it on with the old reach): ApplyReplayReach. Set before Start.
    using ReachSink = std::function<void(bool replay_on, bool recording)>;
    void SetReachSink(ReachSink sink) { reach_sink_ = std::move(sink); }
    // Test seam: a settle a test can wait out. Set before Start.
    void SetDisarmSettleForTest(int64_t ms) { settle_ms_ = ms; }
    bool ToggleUserEnabled();  // returns the new value
    bool UserEnabled() const { return user_enabled_.load(std::memory_order_acquire); }

    // The sanitized name of the game being recorded, for {game} and per-game folders. Kept after a
    // disarm until another game is picked, so a save made just after quitting still lands in that
    // game's folder: the ring holds only its footage. Empty when no game was involved.
    std::wstring CurrentGameFolder() const override;
    // The game's PID while armed for it, else 0 (audio "game_only" captures this process).
    uint32_t CurrentGamePid() const;

    // The game (or One window's program) running in exclusive fullscreen, where capture gets the
    // desktop or nothing. Kept while it is minimized, so the overlay can tell the user.
    struct ExclusiveGame {
        uint32_t       pid = 0;
        std::wstring   name;
        std::wstring   exe_path;
        FullscreenFlag flag = FullscreenFlag::None;  // when it was first seen; unticking it later doesn't change it
    };
    std::optional<ExclusiveGame> CurrentExclusiveGame() const;
    // Test seam: stands in for OwnsDisplayExclusively. Set before Start.
    void SetExclusiveProbeForTest(std::function<bool(uint64_t window)> probe) { exclusive_probe_ = std::move(probe); }

private:
    struct Settings {
        std::string mode;
        std::string target;
        std::string target_window;
    };

    void Wake(uint64_t foreground);
    void WorkerLoop();
    bool ScoreForeground(uint64_t window, bool rescore);
    void PublishForegroundGame(uint64_t window);
    void Evaluate(const Settings& s);
    void NoteGameReady(const ArmInputs& in, const WindowCandidate* game, std::set<std::wstring> open);
    std::function<std::vector<WindowCandidate>()> window_snapshot_;  // SetWindowSnapshotForTest
    void ApplyArmed(bool armed);
    void ApplyGameFallback();  // under replay_mutex_ (but in the constructor), so no stale value lands last
    void ChangeRecordings(int delta);
    std::wstring ResolveGameName(const std::wstring& exe_path);
    void UpdateGameGpu(const WindowCandidate* game);
    void UpdateExclusive(const WindowCandidate* subject);
    double ComputeGameConfidence(uint32_t pid, bool covers_monitor) const;

    std::vector<PipelineSupervisor*> supervisors_;
    GameLibrary*      games_ = nullptr;  // thread-safe itself
    std::atomic<bool> user_enabled_{true};
    std::atomic<bool> display_off_{false};
    std::atomic<int>  recordings_{0};  // HoldRecording's holds; changed under replay_mutex_
    int64_t           settle_ms_ = kDisarmSettleMs;

    mutable std::mutex settings_mutex_;
    Settings           settings_;

    std::shared_ptr<void> foreground_watch_;  // controller_system::WatchForeground's

    std::thread             worker_;
    std::mutex              queue_mutex_;
    std::condition_variable queue_cv_;
    uint64_t                pending_foreground_ = 0;
    bool                    dirty_ = true;
    std::atomic<bool>       running_{false};

    // Worker-thread-only.
    std::unique_ptr<GpuLoadWatcher> gpu_watcher_;  // only while Only in games
    ArmState               arm_;
    uint64_t               game_window_ = 0;  // the game window last named
    GameSessionSink        game_sink_;
    GameProcessSink        game_process_sink_;
    GameReadySink          game_ready_sink_;
    std::set<std::wstring> games_seen_;  // open games game_ready_sink_ was told of or never will be
    bool                   games_looked_ = false;  // a game on the first pass was open before the engine
    ForegroundGameSink     foreground_game_sink_;
    std::wstring           foreground_game_;  // what foreground_game_sink_ was last told
    bool                   foreground_seen_ = false;  // the first pass looks without an event
    uint64_t               foreground_game_window_ = 0;  // the focused game's window, while one is
    ChangeSink             replay_sink_;
    ChangeSink             buffering_sink_;
    std::function<void()>  front_changed_sink_;  // pump thread only
    ReachSink              reach_sink_;
    // The pipe's thread and the worker both switch: a change and what its sink is told happen
    // together, so the last event told is the state now.
    std::mutex             replay_mutex_;  // user_enabled_'s and recordings_' changes with their sinks
    std::mutex             armed_mutex_;   // SetArmed, applied_armed_ and buffering_sink_
    int                    applied_armed_ = -1;  // what buffering_sink_ was last told; -1: nothing yet
    std::wstring           session_exe_;  // what game_sink_ was last told
    uint64_t               scored_window_ = 0;  // focused, unknown, not armed: scored again for a while
    int64_t                scored_at_ms_ = 0;
    int64_t                last_score_ms_ = 0;
    // The adapter the named game renders on, passed to every supervisor (SetGameGpu). A game can
    // open its device a while after its window, so an unknown one is asked again on the poll.
    uint64_t               game_gpu_window_ = 0;
    int                    game_gpu_tries_  = 0;
    std::optional<AdapterId> game_gpu_;
    bool                   game_gpu_pending_ = false;
    std::function<bool(uint64_t)> exclusive_probe_;  // SetExclusiveProbeForTest
    ExclusiveState         exclusive_;
    bool                   watch_exclusive_ = false;  // a game is open: look every poll

    mutable std::mutex folder_mutex_;
    std::wstring       folder_snapshot_;
    uint32_t           pid_snapshot_ = 0;
    std::optional<ExclusiveGame> exclusive_game_;
    void Publish(const std::wstring& folder, uint32_t pid);
};

}  // namespace ombra
