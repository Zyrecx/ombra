// PipelineSupervisor.
//
// Owns capture + encoder + pacer for one monitor and is the only thing allowed to construct or
// destroy them. On a recoverable fault (DXGI device removed/reset, WGC item closed, NVENC session
// lost — see capture.h's IsHealthy()/HealthIssue() and encoder.h's Faulted()/FaultReason(), the
// two places that made the die()-on-a-worker-thread failure mode non-fatal), it tears the
// generation down, drops a Ring::Barrier() on both rings at one shared QPC instant (one
// timeline), backs off (1/2/4/8/16/30s, capped), and rebuilds a fresh generation. It never
// die()s itself — a background recorder that can't record is still better than one that took the
// whole process down.
//
// Save-path failures (unwritable path, disk full, mux error) are NOT this class's problem — they
// belong in a separate bucket (log, clear save_in_flight, leave the ring intact) and
// main.cpp's DoSave handles that directly, without going through here. Routing a failed save
// through this class would drop a barrier on every failed save, cutting the user's buffer
// continuity for a problem that has nothing to do with the capture/encode pipeline being
// unhealthy — exactly the wrong trade.
//
// The second reason a generation ends: the monitor changed resolution.
// That is not a fault — the pipeline is healthy, it is just producing frames at a size this
// generation's encoder cannot accept — so it gets ReopenForResolution(): Capture::Recreate() plus
// a fresh Encoder, with no backoff and without closing the capture device, so the ring keeps every
// access unit it already holds (losing the user's buffer on every alt-tab is the
// wrong trade). Both paths converge on StartSegment(), the single place a barrier is dropped —
// carrying the new segment's SPS/PPS and dimensions (Ring::SegmentParams), which is what makes a
// save that follows a resolution change mux the right avcC. CurrentParams() below is no longer how
// a save picks its parameters (RingPin::Params() is); it stays for diagnostics and for
// callers with no ring of their own.
#pragma once

#include "ombra/capture_source.h"
#include "ombra/conditions.h"
#include "ombra/config.h"
#include "ombra/encoder.h"
#include "ombra/encoder_health.h"
#include "ombra/flight_recorder.h"
#include "ombra/pacer.h"
#include "ombra/ring.h"
#include "ombra/save_context.h"
#include "ombra/wake_event.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace ombra {

class PipelineSupervisor : public PipelineStatus {
public:
    using AuCallback = Pacer::AuCallback;

    // `ring` is not owned — it must outlive the supervisor and every rebuild, since a barrier only
    // means anything if the data on both sides of it is still in the same ring. Audio needs no
    // barrier: a save's audio starts at its first video frame (AudioTrackHub::Collect).
    //
    // `target` (default: primary monitor) is passed to Capture::Open() fresh on
    // every generation build — see BuildGeneration() — which is what makes the "re-
    // resolved on every pipeline rebuild" property true without this class doing anything extra for it.
    PipelineSupervisor(uint32_t fps, uint32_t bitrate_kbps, uint32_t keyframe_sec, Ring* ring,
                        const EncoderOptions& encoder_opts = {},
                        bool capture_cursor = true, const CaptureTarget& target = {});
    ~PipelineSupervisor();

    // Builds the first generation (capture, encoder, Pacer::Start) and starts the watchdog thread.
    // The build runs even when `initial_armed` is false, so (once capture opens) an encoder that
    // can't open at all (the x264 fallback's Open() dies) stops the engine at launch; the
    // generation is then torn back down (nothing was appended) and the watchdog builds the real one
    // on the first SetArmed(true). Capture never stops the engine: a target window not running, no
    // display lit yet (sign-in) or a capture fault fails the build, and the watchdog retries it.
    void Start(AuCallback cb, bool initial_armed = true);

    // Installs a Pacer::PreEncodeCallback that survives every rebuild —
    // StartSegment() (the single place a Pacer is constructed) passes whatever is set here into
    // every generation's Pacer::Start(), not just the first one. Call before Start(); changing it
    // afterward only takes effect from the next rebuild/reopen, which is fine for its one caller
    // (the screenshot hotkey, serviced inline on the tick path the same way capturebench's own
    // pre-encode hook is — see pacer.h's comment on why that's acceptable for a rare, user-
    // triggered one-shot and not for anything continuous).
    void SetPreEncodeCallback(Pacer::PreEncodeCallback cb) { pre_encode_cb_ = std::move(cb); }

    // Where each generation's frames come from. Called on every BuildGeneration (startup, fault
    // rebuild, reconfigure, arm), so a synthetic source in a test is torn down and rebuilt exactly
    // like WGC. Unset: Capture. Call before Start().
    using CaptureFactory = std::function<std::unique_ptr<ICaptureSource>()>;
    void SetCaptureFactory(CaptureFactory factory) { capture_factory_ = std::move(factory); }

    // While a build waits for a display: whether one shows the monitor to record now. Unset:
    // DisplayShowsMonitor (capture.h). Tests stand in for a display lighting up. Call before Start().
    using DisplayProbe = std::function<bool()>;
    void SetDisplayProbe(DisplayProbe probe) { display_probe_ = std::move(probe); }

    // Which adapter encode.adapter means right now, leaving out `exclude` when set (the next choice
    // after its encoder wouldn't open): unset is ResolveEncodeAdapter. Tests use it to make a GPU
    // leave and come back, and shorten how often a healthy pipeline checks. Call before Start().
    using AdapterResolver = std::function<std::optional<EncodeAdapter>(const AdapterId* exclude, const AdapterId* game_gpu)>;

    // The adapter the recorded game renders on (nullopt: no game, or not known yet). Auto records
    // on an NVIDIA one (PickEncodeAdapter), switching as soon as it's set; once cleared it keeps it
    // for the ring's max age, so the game's footage isn't cut off from a save right after it closes.
    // Any thread; the watchdog acts on it.
    void SetGameGpu(std::optional<AdapterId> luid);
    void SetAdapterResolver(AdapterResolver resolver, std::chrono::milliseconds recheck) {
        adapter_resolver_ = std::move(resolver);
        adapter_recheck_  = recheck;
    }

    // The GPUs in the system: unset is EnumerateAdapters. Tests make a hung one leave or come back
    // under a new LUID. Call before Start().
    using AdapterLister = std::function<std::vector<AdapterFacts>()>;
    void SetAdapterLister(AdapterLister lister) { adapter_lister_ = std::move(lister); }

    // The same for encoders: unset is CreateVideoEncoder. Tests use it to make a hardware encoder
    // fail to open. Call before Start().
    using EncoderFactory = std::function<std::unique_ptr<IVideoEncoder>(EncoderBackend)>;
    void SetEncoderFactory(EncoderFactory factory) { encoder_factory_ = std::move(factory); }

    // Called on the watchdog thread when a build falls back to the CPU encoder because the hardware
    // one wouldn't open (OpenEncodeStage), with the hardware encoder's FaultCode(). Set before
    // Start(). The engine shows a toast.
    using EncoderFallbackCallback = std::function<void(const std::string& fault_code)>;
    void SetEncoderFallbackCallback(EncoderFallbackCallback cb) { encoder_fallback_cb_ = std::move(cb); }

    // Called on the watchdog thread when the ring's file became unusable and the buffer moved to RAM
    // (Ring::TakeStorageLost). Set before Start(). The engine shows a toast.
    using RingStorageLostCallback = std::function<void()>;
    void SetRingStorageLostCallback(RingStorageLostCallback cb) { ring_storage_lost_cb_ = std::move(cb); }

    // Called on the watchdog thread when RunningPreset(), PresetAuto() or PresetOverloaded() changed
    // (preset 0 and not overloaded while no encoder runs). Set before Start(). The engine raises the
    // "encoder" event.
    using EncoderStateCallback = std::function<void(int running_preset, bool is_auto, bool overloaded)>;
    void SetEncoderStateCallback(EncoderStateCallback cb) { encoder_state_cb_ = std::move(cb); }

    // A hardware encoder that fails to open this many builds in a row is replaced by the CPU one for
    // the build that fails next; at startup, the first failure falls back. Every later full build
    // tries the hardware encoder again first (a fault, an arm, a settings change). Exposed for tests.
    static constexpr int kHwOpenFailuresBeforeCpu = 3;

    // An encoder Close() that leaked (EncodersLeaked(), encoder.h: the GPU hung or was removed)
    // closes the hang gate on that GPU and backend: no encoder opens there in this process until
    // the health probe (encoder_health.h) encoded frames in a child. Once EncodersLeaked() reaches
    // kLeakedEncodersBeforeRestart (each holds ~50 MB RAM and ~30 MB VRAM, AMF 1080p, until exit),
    // the next passing probe calls this instead of rebuilding, on the watchdog thread, with the
    // gate's HangGate::Strikes and Auto's preset and encoder ("3 AMF", empty when not on Auto) for the
    // successor. It returns whether the engine is restarting; false rebuilds here. Set before Start().
    static constexpr uint32_t kLeakedEncodersBeforeRestart = 3;
    using EncoderLeakCallback = std::function<bool(uint32_t leaked, int strikes, const std::string& auto_preset)>;
    void SetEncoderLeakCallback(EncoderLeakCallback cb) { encoder_leak_cb_ = std::move(cb); }
    // AMF is about to open, but the AMD driver was replaced since this process loaded its runtime
    // (AmfRuntimeReplaced, encode_target.h): called instead of opening it, on the watchdog thread,
    // with the hang gate's strikes for the successor. Returns whether the engine is restarting;
    // false opens the encoder anyway. Set before Start().
    using RuntimeReplacedCallback = std::function<bool(int strikes)>;
    void SetRuntimeReplacedCallback(RuntimeReplacedCallback cb) { runtime_replaced_cb_ = std::move(cb); }
    // Unset is AmfRuntimeReplaced; tests stand in for a replaced driver.
    void SetRuntimeReplacedCheck(std::function<bool()> check) { runtime_replaced_check_ = std::move(check); }
    // The health probe: unset is CheckEncoderHealth. Tests stand in for a GPU that stays hung or
    // comes back. Called on the watchdog thread with an event set on Stop, disarm and reconfigure.
    using HealthProbe = std::function<EncoderHealthResult(const EncoderHealthRequest&, WakeEvent* stop)>;
    void SetHealthProbe(HealthProbe probe) { health_probe_ = std::move(probe); }
    // A leak restart's successor: continue the predecessor's probe schedule. Call before Start().
    void InheritHangStrikes(int strikes) {
        if (strikes > 0) hang_gate_.Inherit(strikes, std::chrono::steady_clock::now());
    }
    // And its Auto preset ("3 AMF"), used if encode.preset is still auto and the first encoder is that
    // one: another monitor's GPU may keep up fine, and Auto never steps back. Call before Start().
    void InheritAutoPreset(std::string preset) { inherited_preset_ = std::move(preset); }
    // Recording is down though armed: from a fault (counted before the old generation closes, which
    // can block for a minute on a hung GPU) or a build that keeps failing, until one succeeds. None
    // while disarmed, and waiting for a target starts none; one from before its display went dark stays,
    // paused, while WaitingForTarget(). Any thread, and never blocks behind a rebuild.
    std::optional<RecordingOutage> CurrentOutage() const override;
    // The same once it has lasted kOutageShownAfter. What the user is told covers every display:
    // RecordingDownNow (save.h).
    std::optional<RecordingOutage> ShownOutage() const;
    // Rebuilding only waits for its target to appear (a dark or unplugged display, a closed window):
    // not down, but nothing records either. Any thread.
    bool WaitingForTarget() const override { return waiting_for_target_.load(std::memory_order_acquire); }
    void TestSetWaitingForTarget(bool waiting) { waiting_for_target_.store(waiting, std::memory_order_release); }
    // Called when an outage begins, ends, pauses or resumes, on the thread that rebuilds: only post from it. Set
    // before Start().
    void SetOutageCallback(std::function<void()> cb) { outage_cb_ = std::move(cb); }
    void TestSetOutage(std::optional<RecordingOutage> outage);
    // Whether the gate holds builds back now. Any thread.
    bool HangGated() const { return hang_gated_.load(std::memory_order_acquire); }

    // The Games list "The game" target (capture.target "game") records from; shared by every
    // pipeline. The source is asked for the filter on every window resolve, so a list change needs no
    // rebuild. Unset: "The game" matches nothing and records the display. Call before Start().
    using GameFilterSource = std::function<std::function<bool(const std::wstring& image_path)>()>;
    void SetGameFilter(GameFilterSource source) { game_filter_ = std::move(source); }
    // capture.resolution ("native"|"1440p"|...): each build encodes at ResolveOutputSize of the
    // captured size, through a FrameScaler when that differs. Call before Start(); afterwards it
    // changes through RequestReconfigure.
    void SetCaptureResolution(const std::string& resolution) { capture_resolution_ = resolution; }
    // "The game" with When = Always records the display while no game is open; with Only in games
    // it records only a game window, never the desktop (the controller disarms when none is open).
    // Read on every build and window resolve, so flipping it needs no rebuild. Default: fall back.
    void SetGameFallbackToDisplay(bool fallback) { game_fallback_.store(fallback, std::memory_order_release); }
    // The window the current generation records (HWND value); 0 for a display, or with nothing
    // built. Any thread. BufferController names the game from it so the {game} name, game_only
    // audio and the picture all follow the same window.
    uint64_t RecordedWindowId() const;

    // Final shutdown: stops the watchdog thread first (so it can't start a rebuild mid-Stop),
    // then tears the current generation down in the safe order. Not the same ordering concern as
    // a fault-rebuild — see TeardownGeneration()'s comment in the .cpp.
    void Stop();

    // Everything the *current* pipeline generation is encoding with, snapshotted by value.
    // Mutex-protected and safe to call from any thread at any time, including mid-rebuild — this
    // replaces the pre-step-8 pattern of a raw pointer/reference into a live Encoder, which a
    // rebuild would dangle or silently repoint at the wrong segment's SPS/PPS (advisor review).
    // The save path moved off this: RingPin::Params() gives a save the parameters
    // of the segment it actually pinned, which is the right answer when a rebuild or a resolution
    // change happened between the buffer filling and the hotkey. This remains the answer to "what
    // is the pipeline doing right now," which is a different question.
    PipelineParams CurrentParams() const override;

    // The adapter and backend the most recent generation was built on (encode_target.h). Before the
    // first build: a default (NVENC, zero LUID). Safe from any thread.
    EncodeAdapter CurrentEncodeAdapter() const;
    // The hardware encoder's FaultCode() while recording on the CPU after it would not open, or
    // kFaultTestsLoseGpu; empty otherwise.
    std::string CpuFallbackCode() const;

    // A barrier caller, with resolution change and fault-rebuild (ring.h). Disarming tears the current generation down and leaves it down — the watchdog
    // thread stops touching it entirely until this flips back to true — rather than the watchdog
    // immediately rebuilding what was just torn down, which is what happens if a caller reaches
    // into Stop()/Start() instead of this. Arming when nothing is built (first arm, or after a
    // disarm) makes the watchdog build a fresh generation, on the same capped backoff a fault
    // rebuild uses if the first attempt fails, dropping a barrier over the gap either way
    // so the buffer on both sides of an arm/disarm cycle stays separately save-able.
    // Idempotent: calling with the state already in effect is a no-op. Safe from any thread; the
    // actual teardown/build work always happens on the watchdog thread, which is the only thread
    // allowed to touch capture_/encoder_ once Start() has returned.
    void SetArmed(bool armed);
    bool Armed() const override { return armed_.load(std::memory_order_acquire); }

    // Memory while disarmed: once nothing has been appended for the ring's max age
    // (buffer.seconds + 2 s, RingMaxAgeQpc), no save can reach anything the ring holds, so the
    // watchdog releases it (Ring::ReleaseIfIdle) and calls `on_released`. `on_arm` runs inside
    // SetArmed(true), after the armed flag is set, on the caller's thread: it must be cheap. main
    // uses the pair to suspend the shared audio hub once every pipeline has released and to resume
    // it on the first arm. Call before Start().
    void SetRingReleaseCallbacks(std::function<void()> on_released, std::function<void()> on_arm) {
        on_ring_released_ = std::move(on_released);
        on_arm_           = std::move(on_arm);
    }
    bool RingReleased() const { return ring_ && ring_->Released(); }
    Ring* GetRing() const { return ring_; }

    // Diagnostics for tests and startup logging.
    uint64_t RebuildCount() const { return rebuild_count_.load(std::memory_order_acquire); }
    // Pipeline faults (encoder or capture failing, not a closed capture item), recovered or not.
    uint64_t FaultCount() const { return fault_count_.load(std::memory_order_relaxed); }
    // Resolution reopens are counted separately from rebuilds: they are not faults, and a
    // test needs to tell "reopened at the new size" from "the fault path caught it."
    uint64_t ResolutionChangeCount() const {
        return resolution_change_count_.load(std::memory_order_acquire);
    }
    bool     Rebuilding() const { return rebuilding_.load(std::memory_order_acquire); }

    struct SupervisorReconfigParams {
        ApplyTier tier = ApplyTier::Free;
        uint32_t fps = 60;
        uint32_t bitrate_kbps = 15000;
        uint32_t keyframe_sec = 2;
        EncoderOptions encoder_opts;
        bool capture_cursor = true;
        size_t ring_capacity = 0;
        size_t ring_overshoot = 0;
        // When set, a Realloc-tier reconfigure re-Inits the ring file-backed
        // at this path instead of the 2-arg RAM overload — the fix for a bug advisor
        // review found (RequestReconfigure always calling the RAM overload silently dropped a
        // file-backed ring back to RAM on any unrelated Realloc-tier change). false/empty here
        // means RAM, matching every earlier caller of this struct exactly.
        bool          ring_file_backed = false;
        std::wstring  ring_file_path;
        // capture.target/capture.target_window, applied to `target_` in place —
        // monitor_device is deliberately NOT part of this (see RequestReconfigure's .cpp comment):
        // which monitor a pipeline captures is fixed at construction, not something a live config
        // patch changes.
        std::string   capture_target_mode = "monitor";  // capture.target: "monitor"|"game"|"window"
        std::string   capture_target_window;
        std::string   capture_resolution = "native";
    };
    // False when nothing records with it yet: a pinned ring refused it and nothing changed (`refused`), or the
    // new pipeline didn't build and the watchdog tries again, as after a fault.
    bool RequestReconfigure(const SupervisorReconfigParams& req, bool* refused = nullptr);

    // The *current* generation's live tick count (0 between a teardown and the next rebuild
    // completing) — tests use this to confirm the pipeline is actually ticking again after
    // a rebuild, not just that RebuildCount() incremented.
    uint64_t CurrentTicksSubmitted() const;
    // True while the encoder can't keep up at the preset in use and nothing faster is left to try
    // automatically: an explicit preset, or Auto at p1.
    bool PresetOverloaded() const { return preset_overloaded_.load(std::memory_order_relaxed); }
    // The preset the running encoder uses (PresetIndex), 0 with no pipeline. Under Auto, what it picked.
    int RunningPreset() const { return running_preset_.load(std::memory_order_relaxed); }
    // encode.preset "auto" as the supervisor last applied it (it may trail the config by a reconfigure).
    bool PresetAuto() const { return preset_auto_.load(std::memory_order_relaxed); }
    // The current generation's last live preset change (Pacer::LastPresetChange); seq 0 for none.
    Pacer::PresetReport CurrentPresetChange() const;

    // The most recently torn-down generation's Pacer counters/latency stats, captured at teardown
    // time (either the final Stop() or a fault-triggered rebuild) since the Pacer object itself is
    // destroyed immediately after. Per-generation, not cumulative across rebuilds — a rebuild
    // starts a fresh Pacer with its own counters from zero, same as a fresh process would, and
    // nothing adds cross-generation accumulation on top of that.
    struct RunStats {
        uint64_t          ticks_submitted = 0;
        uint64_t          duplicate_ticks = 0;
        uint64_t          late_ticks      = 0;
        uint64_t          resync_count    = 0;
        PacerTimerBackend timer_backend   = PacerTimerBackend::kTimeBeginPeriod;
        PacerLatencyStats latency;
    };
    RunStats LastStats() const;

    // Pacer counters and latency histograms summed over every generation this supervisor has run:
    // retired generations are folded in at teardown, plus the live one. Safe from any thread; a
    // periodic reader diffs two calls with TickCounters::Since/KeepMax (see latency.h for why the
    // diff saturates).
    TickCounters LifetimeCounters() const;

    // Test-only (pipeline_gpu_tests.cpp) — passthroughs to the *current*
    // generation's Capture so a test can inject a fault without reaching into supervisor
    // internals structurally. See capture.h's TestInject* comment for what these do and do not
    // prove (item-closed is a real, roughly-honest simulation; device-removed is synthetic and
    // exercises only the rebuild path, not real TDR detection).
    void TestInjectItemClosed();
    void TestInjectDeviceRemoved();
    // Test-only: makes the capture report this size in place of the
    // frame's real ContentSize(), without touching the user's display mode. See capture.h's own
    // comment for what this does and does not prove.
    void TestForceContentSize(uint32_t w, uint32_t h);

private:
    void WatchdogLoop();
    // Retries BuildGeneration() on the capped backoff. False means shutdown was requested
    // mid-backoff, not that the rebuild is impossible.
    bool RebuildWithBackoff(int attempt, int& backoff_index);
    std::optional<EncodeAdapter> ResolveAdapter(const CaptureTarget& target, const AdapterId* exclude = nullptr);
    std::vector<AdapterFacts>    ListAdapters() const;
    // Listed as a new adapter. DXGI's facts can't tell two GPUs of one vendor apart: when both got new
    // LUIDs, the other one counts too, and the CPU records sooner than it had to.
    bool                         HungGpuIsBack() const;
    // True when the GPU encode.adapter picks now has differed from this pipeline's for two checks:
    // a driver update made one vanish for a moment and a rebuild landed on the next, or (auto) the
    // recorded window moved to a monitor another GPU drives. Watchdog thread only. An explicit
    // nvidia enumerates only while off NVENC; an explicit amd or cpu, or a CPU fallback, never.
    bool ShouldReturnToPickedAdapter();
    // Moves there with one try: a GPU that's listed but can't encode yet sends this back to the adapter
    // that was working, not through the backoff to x264. False means shutdown or a reconfigure took over.
    bool ReturnToPickedAdapter(int& backoff_index);
    // Publishes the new generation's params, drops the pending barrier carrying them, then starts
    // the pacer — in that order, from both build paths. See the .cpp comment.
    void StartSegment(ICaptureSource& capture, IVideoEncoder& encoder, FrameScaler* scaler);
    // Opens an encoder at the size capture.resolution gives for `capture`'s current size, with the
    // FrameScaler that feeds it when that isn't the captured size (`scaler` stays null at native),
    // and registers its input textures. Shared by BuildGeneration and ReopenForResolution. False
    // (logged, prefixed with `context`) on any failure; Open() failures still die() if `fatal_open`.
    // A hardware encoder that wouldn't open goes to x264, unless `other_gpu` is given and auto has
    // another GPU with a hardware encoder: then it's set to that and this returns false.
    bool OpenEncodeStage(ICaptureSource& capture, bool fatal_open, const char* context,
                         std::unique_ptr<IVideoEncoder>& encoder, std::unique_ptr<FrameScaler>& scaler,
                         std::optional<EncodeAdapter>* other_gpu = nullptr);
    // The fallback report's context (crash_upload::ErrorContext).
    std::vector<std::pair<std::string, std::string>> EncodeReportContext(const ICaptureSource& capture,
                                                                         const char* context, VideoSize out,
                                                                         VideoCodec planned) const;
    // Reopen at a new resolution without tearing down the capture device or the ring.
    bool ReopenForResolution(uint32_t w, uint32_t h);
    // Reopens the encoder (and its scaler) on the same capture, size unchanged; Recreate()s the
    // capture first when `w` and `h` are given. Cuts a ring barrier.
    bool ReopenEncodeStage(const char* context, uint32_t w = 0, uint32_t h = 0);
    // A wanted preset the running encoder refused live (PresetChange other than kApplied): only a
    // reopen applies it. Under reconfig_mutex_.
    bool PresetWaitsForReopen(const Pacer& pacer) const;
    // Moves the current Pacer out, joins it, and records its per-generation counters.
    std::unique_ptr<Pacer> DetachAndStopPacer();
    // BuildGeneration, with what a capture call throws instead of returning logged (prefixed with
    // `context`) and counted as a failed build. Everything but BuildGeneration itself calls this one.
    bool TryBuild(const char* context, bool fatal_open = false);
    // Capture::TryOpen + the encoder + RegisterSlot*kSlots + StartSegment. Some capture calls throw
    // instead of returning an error (WGC's winrt::hresult_error): call TryBuild. `fatal_open` is true only for the very first generation (Start()): the x264
    // fallback opens with Open() there, which dies if even the CPU encoder can't start. Returns
    // false if the generation could not be built.
    bool BuildGeneration(bool fatal_open);
    // target_ with the Games list's live filter filled in for "The game".
    CaptureTarget EffectiveTarget() const;
    // Window-mode re-resolve, run from the watchdog's healthy branch. True when it tore the
    // generation down to switch windows (the caller restarts its loop).
    bool MaybeSwitchWindow(ICaptureSource& capture, int& backoff_index);
    // Logs the current pacer's latest live preset change, once each. Under reconfig_mutex_, or from
    // Stop() once the watchdog has gone.
    void LogPresetChange(const Pacer& pacer);
    // Judges the pacer's encode times over each window (auto_preset.h): Auto steps preset_ faster,
    // an explicit preset (or Auto at p1) raises preset_overloaded_. Watchdog thread, reconfig_mutex_ held.
    void JudgePreset(const Pacer& pacer);
    // Tells encoder_state_cb_ when the running preset or the verdict changed. Watchdog thread.
    void TellEncoderState();
    // Pacer::Stop (joined) -> Encoder::Close -> Capture::Close. `out_fault`, if non-null, is
    // filled with why the generation was unhealthy — read here (after Pacer::Stop()'s join, before
    // the generation's objects are destroyed) because encoder.h's FaultReason() contract requires
    // it not be read while the pacer thread could still be writing it. `on_fault` runs with it
    // before anything is closed: a Close that crashes on a dead device must not take the reason
    // down with it.
    // Why the torn-down generation stopped: `code` is a stable token for error reports (encoder.h
    // FaultCode), `capture` says the capture side failed rather than the encoder. `backend` is the
    // encoder it ran on: a rebuild may already be trying another by the time it's reported.
    struct FaultInfo {
        std::string    reason;
        std::string    code;
        bool           capture = false;
        EncoderBackend backend = EncoderBackend::Nvenc;
    };
    void TeardownGeneration(FaultInfo* out_fault = nullptr,
                            const std::function<void(const FaultInfo&)>& on_fault = {});

    uint32_t        fps_;
    uint32_t        bitrate_kbps_;
    uint32_t        keyframe_sec_;
    Ring*           ring_;
    EncoderOptions  encoder_opts_;  // its preset is unused: preset_ is the one the encoder opens with
    // encode.preset as PresetIndex. A Free-tier reconfigure stores it without reconfig_mutex_; the
    // running pacer applies it live (Pacer::SetPresetSource) and every Open reads it.
    std::atomic<int> preset_{4};
    std::string       inherited_preset_;          // InheritAutoPreset, until the first encoder opens
    std::atomic<bool> preset_auto_{false};        // encode.preset "auto": the watchdog may step preset_
    std::atomic<bool> preset_overloaded_{false};  // PresetOverloadedAfter's verdict (auto_preset.h)
    std::atomic<int>  running_preset_{0};         // RunningPreset(); JudgePreset publishes it
    const Pacer*     judged_pacer_ = nullptr;     // JudgePreset's: the pacer its window belongs to
    TickCounters     judged_base_;
    int              judged_preset_ = 0;          // the preset_ the streaks below judged
    int              judged_over_ = 0;            // consecutive over-budget windows
    int              judged_clean_ = 0;           // consecutive windows within budget
    int              told_preset_ = 0;            // what encoder_state_cb_ last heard
    bool             told_overloaded_ = false;
    bool             told_auto_ = false;
    std::chrono::steady_clock::time_point judged_since_;
    int              opened_preset_ = 0;         // watchdog thread / under reconfig_mutex_: the last Open's
    uint32_t         preset_logged_seq_ = 0;      // under reconfig_mutex_: the current pacer's last PresetReport::seq logged
    std::atomic<bool> capture_cursor_{true};  // a Free-tier reconfigure writes it without reconfig_mutex_
    CaptureTarget   target_;
    std::string     capture_resolution_ = "native";  // watchdog thread / under reconfig_mutex_, like fps_
    // What a wait last logged (a strict Mode::Window target not running or minimized, or no display
    // showing the monitor), so the retry loop logs each transition once rather than every attempt.
    // Reset the moment a generation builds.
    enum class TargetWait { None, Missing, Minimized, NoDisplay };
    TargetWait      target_wait_logged_ = TargetWait::None;
    // Why the last BuildGeneration failed, when it was only a wait. RebuildWithBackoff polls every
    // second instead of backing off, looking first (a window snapshot, or DXGI's outputs) so a wait
    // costs no adapter enumeration: nothing is broken, and a game launched late or a display that
    // lights after sign-in would otherwise go unrecorded for up to the 30 s backoff cap.
    TargetWait      last_build_wait_ = TargetWait::None;
    GameFilterSource   game_filter_;  // see SetGameFilter()
    std::atomic<bool>  game_fallback_{true};
    std::function<void()> on_ring_released_;
    std::function<void()> on_arm_;
    bool                  logged_commit_cap_ = false;  // watchdog thread only
    const IVideoEncoder*  late_encoder_      = nullptr;  // watchdog thread only: LateFrames() last
    uint64_t              late_logged_       = 0;        //   logged, for this encoder
    // Window re-resolve (WatchdogLoop): when the next check is due, and a switch waiting out
    // kWindowSwitchSettle. Watchdog thread only.
    std::chrono::steady_clock::time_point next_window_check_{};
    WindowSwitchState                     window_switch_;

    AuCallback              cb_;
    Pacer::PreEncodeCallback pre_encode_cb_;  // see SetPreEncodeCallback(); nullptr by default
    CaptureFactory           capture_factory_;  // see SetCaptureFactory(); unset = Capture
    DisplayProbe             display_probe_;    // see SetDisplayProbe(); unset = DisplayShowsMonitor
    EncoderFactory           encoder_factory_;   // see SetEncoderFactory(); unset = CreateVideoEncoder
    AdapterResolver          adapter_resolver_;  // see SetAdapterResolver(); unset = ResolveEncodeAdapter
    AdapterLister            adapter_lister_;    // see SetAdapterLister(); unset = EnumerateAdapters
    std::chrono::milliseconds adapter_recheck_{15000};
    std::chrono::steady_clock::time_point next_adapter_check_{};
    bool                     adapter_differed_ = false;  // at the last check
    int                      adapter_return_failures_ = 0;
    std::optional<EncodeAdapter> next_build_adapter_;  // the next build's adapter, once, instead of resolving
    bool                     trying_other_gpu_ = false;  // BuildGeneration's one retry on another GPU
    // Auto's pick whose encoder wouldn't open, so it went to the other GPU: later builds skip it, and
    // only the return check (ReturnToPickedAdapter, with its backoff) tries it again.
    std::optional<AdapterId> refused_gpu_;
    // A GPU whose driver is below every NVENC API this build carries: auto skips it for good (an
    // update needs an engine restart anyway). Watchdog thread only.
    std::optional<AdapterId> unusable_gpu_;
    // SetGameGpu: the latest value, and when it was cleared (QPC; 0 while set).
    mutable std::mutex       game_gpu_mutex_;
    std::optional<AdapterId> game_gpu_;
    std::optional<AdapterId> game_gpu_held_;  // the cleared value, kept for the hold
    int64_t                  game_gpu_cleared_qpc_ = 0;
    std::optional<AdapterId> game_gpu_applied_;  // watchdog only: EffectiveGameGpu at the last check
    bool                     return_for_game_ = false;  // watchdog only: the next return is the game's
    std::optional<AdapterId> EffectiveGameGpu() const;
    EncoderFallbackCallback  encoder_fallback_cb_;
    RingStorageLostCallback  ring_storage_lost_cb_;
    EncoderStateCallback     encoder_state_cb_;
    EncoderLeakCallback      encoder_leak_cb_;
    RuntimeReplacedCallback  runtime_replaced_cb_;
    std::function<bool()>    runtime_replaced_check_;
    bool                     RuntimeReplaced() const;  // and there is a restart to ask for
    HealthProbe              health_probe_;  // see SetHealthProbe(); unset = CheckEncoderHealth
    // Watchdog thread only (and Start/Stop before and after it): see SetEncoderLeakCallback.
    HangGate                 hang_gate_;
    std::atomic<bool>        hang_gated_{false};  // hang_gate_.IsClosed(), for other threads
    bool                     restarting_ = false;  // an engine restart began (a leak, a replaced AMD runtime): build nothing more
    bool                     reported_lingering_ = false;
    // What the last encoder opened with: the probe's request when it leaks. Watchdog thread only.
    EncoderHealthRequest     last_open_;
    std::vector<AdapterId> adapters_at_open_;  // the GPUs in the system then
    std::vector<AdapterId> adapters_at_hang_;  // the same for the encoder that closed the gate
    bool                     hung_gpu_back_ = false;  // HungGpuIsBack at the last build held at the gate
    bool                     leaked_while_gated_ = false;  // another GPU's encoder hung too: don't stay on it
    // Set by Stop, SetArmed(false) and RequestReconfigure so a running probe ends. Only one probe runs
    // at a time, and it stops at the first wait that sees this. Before probe_task_, which uses it.
    WakeEvent                probe_interrupt_;
    // Why the last BuildGeneration failed when the hang gate held it: RebuildWithBackoff polls each
    // second (the gate's schedule decides when a probe runs) instead of backing off.
    bool                     last_build_gated_ = false;
    // This pipeline's encoder leaked in a teardown: closes the gate (and asks for the restart at
    // the threshold).
    void NoteLeak();
    // The CPU records because the gate gave up on the GPU (HangGate::GaveUp): says so, once.
    static constexpr const char* kFaultTestsLoseGpu = "tests_lose_gpu";
    void NoteCpuAfterLostGpu(EncoderBackend from);
    // Another GPU to record on instead of `hung`, which the gate gave up on: only on Auto, and none once
    // another GPU's encoder hung too.
    std::optional<EncodeAdapter> InsteadOfGivenUp(const CaptureTarget& target, const EncodeAdapter& hung);
    // The gate check for `adapter`: true when it may open an encoder there. Runs the probe when one
    // is due: here when nothing records, on its own thread while something does, or a fault there
    // would wait for it. False also when the leak restart began, and while a hung GPU that left the
    // system may still come back (instead of dropping to the CPU at once).
    bool PassHangGate(const EncodeAdapter& adapter, bool recording = false);
    // Is `adapter` the hung GPU, under its old LUID or a new one (which the gate then follows)?
    bool IsHungGpu(const EncodeAdapter& adapter);
    // Takes a probe's outcome: true when the gate is open and no restart began.
    bool SettleProbe(const EncoderHealthRequest& req, const EncoderHealthResult& r);
    // The probe running beside a recording, and what it asks. Under reconfig_mutex_.
    std::future<EncoderHealthResult> probe_task_;
    EncoderHealthRequest             probe_request_;
    int                      hw_open_failures_ = 0;  // watchdog thread only; see kHwOpenFailuresBeforeCpu
    bool                     on_cpu_fallback_  = false;  // watchdog thread only

    mutable std::mutex              reconfig_mutex_;
    mutable std::mutex              gen_mutex_;
    std::unique_ptr<ICaptureSource> capture_;
    // Null at native. Declared before encoder_ so it is destroyed after it: the encoder holds its
    // output registered.
    std::unique_ptr<FrameScaler>    scaler_;
    std::unique_ptr<IVideoEncoder>  encoder_;
    std::unique_ptr<Pacer>    pacer_;
    // Every generation's ticks, kept across rebuilds so a fault's summary covers the ticks before it.
    FlightRecorder            flight_;

    mutable std::mutex   params_mutex_;
    PipelineParams        params_;
    EncodeAdapter         encode_adapter_;  // guarded by params_mutex_
    std::string           cpu_fallback_code_;  // guarded by params_mutex_

    mutable std::mutex   stats_mutex_;
    RunStats              last_stats_;
    TickCounters          retired_counters_;  // guarded by stats_mutex_

    // The QPC instant of the cut between two segments, latched when a generation is torn down and
    // consumed by StartSegment() when the next one's parameters exist to attach to it. 0 = none
    // pending. Touched only by the watchdog thread after Start() returns (and by Start() itself
    // before that thread exists), so it needs no lock — do not read it from a save.
    int64_t               pending_barrier_qpc_ = 0;
    BarrierKind           pending_barrier_kind_ = BarrierKind::kHard;
    uint64_t              segment_window_ = 0;  // the window the newest segment records; 0: a display
    // Latches a cut now. One still pending keeps a hard kind: both fall in the same gap.
    void CutSegment(BarrierKind kind);

    // Debounce for the resolution-reopen reaction in WatchdogLoop. A
    // window drag-resize delivers a new ContentSize many times a second; reopening on every one of
    // those cuts a ring segment barrier (Ring::Pin() can't cross one), which was collapsing the
    // replayable buffer to "since the last barrier" -- effectively "since the last mouse movement"
    // -- for the whole duration of a resize. Only reopen once the pending size has looked the same
    // for kResizeSettleDelay (see supervisor.cpp). Touched only by the watchdog thread, same as
    // pending_barrier_qpc_ above -- no lock needed.
    uint32_t                              resize_debounce_w_ = 0;
    uint32_t                              resize_debounce_h_ = 0;
    uint32_t                              resize_debounce_revision_ = 0;
    std::chrono::steady_clock::time_point resize_debounce_since_{};

    std::thread           watchdog_;
    std::atomic<bool>     running_{false};
    std::atomic<uint64_t> rebuild_count_{0};
    std::atomic<uint64_t> fault_count_{0};
    // Under reconfig_mutex_, but outage_, which outage_mutex_ (held for a copy only) guards.
    FaultInfo                            outage_fault_;             // what began the outage, for its report
    bool                                 outage_reported_ = false;  // its ERROR line went out
    mutable std::mutex                   outage_mutex_;
    std::optional<RecordingOutage>       outage_;
    std::function<void()>                outage_cb_;
    void BeginOutage(bool gpu);  // a running one keeps its start; `gpu` once true stays so
    void EndOutage();
    std::optional<std::chrono::steady_clock::time_point> outage_paused_at_;  // under reconfig_mutex_
    // Sets waiting_for_target_. Waiting for a display pauses a running outage, whose start then moves
    // on by the wait: a display off all night is not a night of failing.
    void SetWait(TargetWait wait);
    // Watchdog thread only: each fault code's count this UTC day (yyyymmdd), for the recurring-fault report.
    uint32_t                             fault_day_ = 0;
    std::unordered_map<std::string, int> faults_today_;
    std::atomic<bool>     rebuilding_{false};
    std::atomic<bool>     waiting_for_target_{false};  // RebuildWithBackoff's, while it runs
    // Set by RequestReconfigure() while it is waiting for (or holding) reconfig_mutex_, cleared
    // when that call returns. RebuildWithBackoff's retry loop polls this so a stale rebuild -- e.g.
    // capture.target=window retrying forever against a window that closed, backoff capped at 30s,
    // holding reconfig_mutex_ for the whole sleep -- abandons the attempt promptly instead of
    // making a fresh set_config (like switching capture.target back to monitor) block behind it
    // past the UI's pipe request timeout. See RequestReconfigure/RebuildWithBackoff in supervisor.cpp.
    std::atomic<bool>     reconfig_requested_{false};
    // Coalesces back-to-back Realloc-tier RequestReconfigure calls: each Realloc-tier call bumps this and captures its own value before
    // waiting on reconfig_mutex_; if a fresher call has bumped it further by the time this one
    // actually acquires the lock, this one is stale (its ring reinit would just be immediately
    // discarded by the fresher call anyway) and skips the real work rather than reallocating twice.
    std::atomic<uint64_t> realloc_seq_{0};
    std::atomic<uint64_t> resolution_change_count_{0};
    // Polled by the watchdog thread, written by SetArmed() from any thread — the watchdog is the
    // only thing that acts on a transition (see SetArmed's comment above and WatchdogLoop's body).
    std::atomic<bool>     armed_{true};
};

}  // namespace ombra
