#include "ombra/supervisor.h"

#include "ombra/auto_preset.h"
#include "ombra/av1.h"
#include "ombra/crash.h"
#include "ombra/crash_upload.h"
#include "ombra/log.h"
#include "ombra/supervisor_system.h"
#include "ombra/telemetry.h"
#include "ombra/util.h"

#include <chrono>
#include <cstdio>

namespace ombra {

namespace {

// Backoff schedule: 1s, 2s, 4s, 8s, capped at 30s.
constexpr int kBackoffSeconds[] = {1, 2, 4, 8, 16, 30};
constexpr int kBackoffSteps     = static_cast<int>(sizeof(kBackoffSeconds) / sizeof(kBackoffSeconds[0]));

// A fault the rebuild recovers from is a WARN and a counter, not an error report: a removed device
// or an encoder timeout once in a session costs a second of footage. The same fault this many
// times in a UTC day is reported once, so a loop that always recovers is still seen.
constexpr int kRecurringFaultReport = 5;

uint32_t UtcDay() {
    const std::chrono::year_month_day d{std::chrono::floor<std::chrono::days>(std::chrono::system_clock::now())};
    return static_cast<uint32_t>(static_cast<int>(d.year())) * 10000u + static_cast<unsigned>(d.month()) * 100u +
           static_cast<unsigned>(d.day());
}

// Reset the backoff after this long healthy, not on the first good watchdog poll — a fault that
// clears for one 200ms tick and immediately re-triggers shouldn't get a full reset.
constexpr auto kHealthyResetThreshold = std::chrono::seconds(10);

constexpr auto kWatchdogPollInterval = std::chrono::milliseconds(200);

// encode.preset as the PresetIndex an encoder opens with; Auto's start for a hand-edited value.
int WantedPreset(const std::string& preset) {
    if (const int index = PresetIndex(preset)) return index;
    if (!IsAutoPreset(preset))
        Log::Warn("encode.preset \"%s\" isn't auto or p1-p7 -- encoding at p%d", preset.c_str(), kAutoStartPreset);
    return kAutoStartPreset;
}

// A resolution reopen must not fire until the pending size has held
// steady across at least this long -- see supervisor.h's resize_debounce_* comment. Two poll
// intervals: long enough that a mid-drag-resize (which reports a new ContentSize on nearly every
// WGC frame) never sees the same size twice in a row until the user actually stops moving the
// mouse, short enough that a single deliberate resize (maximize, snap) still reopens promptly.
constexpr auto kResizeSettleDelay = std::chrono::milliseconds(400);
// Window-mode targets: how often the watchdog re-resolves which window to record, and how long a
// different pick must hold before switching to it. Each switch is a rebuild and a barrier, so a
// focus flicker (a launcher popping up for a moment) must not cause one.
constexpr auto kWindowResolveInterval = std::chrono::seconds(1);
constexpr auto kWindowSwitchSettle    = std::chrono::seconds(2);
}  // namespace

PipelineSupervisor::PipelineSupervisor(uint32_t fps, uint32_t bitrate_kbps, uint32_t keyframe_sec,
                                        Ring* ring, const EncoderOptions& encoder_opts,
                                        bool capture_cursor, const CaptureTarget& target)
    : fps_(fps), bitrate_kbps_(bitrate_kbps), keyframe_sec_(keyframe_sec), ring_(ring),
      encoder_opts_(encoder_opts), preset_(WantedPreset(encoder_opts.preset)),
      preset_auto_(encoder_opts.preset_auto), capture_cursor_(capture_cursor),
      target_(target),
      // "DISPLAY1" from "\\.\DISPLAY1", or "primary".
      flight_(target.monitor_device.rfind("\\\\.\\", 0) == 0 ? target.monitor_device.c_str() + 4
                                                              : target.monitor_device.c_str()) {}

PipelineSupervisor::~PipelineSupervisor() {
    if (running_.load(std::memory_order_acquire)) Stop();
}

void PipelineSupervisor::Start(AuCallback cb, bool initial_armed) {
    cb_ = std::move(cb);
    // The first build runs armed or not, so when capture opens, an encoder that can't open at all
    // (not even x264) stops the engine at launch instead of when the first game arms. A capture that can't open yet
    // doesn't: the engine starts at sign-in, often before any display is lit, so the watchdog
    // retries it like any rebuild.
    TryBuild("pipeline startup", /*fatal_open=*/true);
    if (!initial_armed) {
        // Nothing has been appended to this generation yet, so there is nothing to preserve —
        // tear it straight back down and leave the watchdog to build the real one on SetArmed(true).
        TeardownGeneration();
        pending_barrier_qpc_ = 0;
        armed_.store(false, std::memory_order_release);
    } else {
        armed_.store(true, std::memory_order_release);
    }
    running_.store(true, std::memory_order_release);
    watchdog_ = std::thread(&PipelineSupervisor::WatchdogLoop, this);
}

void PipelineSupervisor::SetArmed(bool want_armed) {
    bool expected = !want_armed;
    if (!armed_.compare_exchange_strong(expected, want_armed, std::memory_order_acq_rel)) return;
    if (want_armed && on_arm_) on_arm_();
    if (!want_armed) probe_interrupt_.Set();  // a running test encode ends (PassHangGate)
    Log::Info("pipeline %s requested", want_armed ? "arm" : "disarm");
    // The actual teardown/build happens on the watchdog thread's next poll (see WatchdogLoop) —
    // it's the only thread allowed to touch capture_/encoder_ once Start() has returned, same
    // discipline as every other generation-lifecycle transition in this class.
}

void PipelineSupervisor::Stop() {
    // Stop the watchdog first: TeardownGeneration() below must not race a rebuild the watchdog
    // could otherwise start concurrently.
    running_.store(false, std::memory_order_release);
    probe_interrupt_.Set();  // a running test encode ends (PassHangGate)
    if (watchdog_.joinable()) watchdog_.join();
    if (probe_task_.valid()) probe_task_.wait();
    EndOutage();
    TeardownGeneration();
}

std::optional<RecordingOutage> PipelineSupervisor::CurrentOutage() const {
    if (!armed_.load(std::memory_order_acquire)) return std::nullopt;
    std::lock_guard<std::mutex> lock(outage_mutex_);
    return outage_;
}

std::optional<RecordingOutage> PipelineSupervisor::ShownOutage() const {
    std::optional<RecordingOutage> outage = CurrentOutage();
    if (outage && std::chrono::steady_clock::now() - outage->since < kOutageShownAfter) outage.reset();
    return outage;
}

void PipelineSupervisor::TestSetOutage(std::optional<RecordingOutage> outage) {
    std::lock_guard<std::mutex> lock(outage_mutex_);
    outage_ = outage;
}

void PipelineSupervisor::BeginOutage(bool gpu) {
    {
        std::lock_guard<std::mutex> lock(outage_mutex_);
        if (outage_) {
            outage_->gpu |= gpu;
            return;
        }
        outage_ = RecordingOutage{std::chrono::steady_clock::now(), gpu};
    }
    outage_reported_ = false;
    if (outage_cb_) outage_cb_();
}

void PipelineSupervisor::EndOutage() {
    outage_fault_ = {};
    std::optional<RecordingOutage> ended;
    {
        std::lock_guard<std::mutex> lock(outage_mutex_);
        ended = std::exchange(outage_, std::nullopt);
    }
    outage_paused_at_.reset();
    if (ended && outage_cb_) outage_cb_();
}

void PipelineSupervisor::SetWait(TargetWait wait) {
    bool changed = false;
    if (wait == TargetWait::NoDisplay) {
        waiting_for_target_.store(true, std::memory_order_release);
        if (!outage_paused_at_ && CurrentOutage()) {
            outage_paused_at_ = std::chrono::steady_clock::now();
            changed = true;
        }
    } else {
        // The start moves before the wait ends, so nobody sees the outage with the dark time in it.
        if (outage_paused_at_) {
            std::lock_guard<std::mutex> lock(outage_mutex_);
            if (outage_) outage_->since += std::chrono::steady_clock::now() - *outage_paused_at_;
            outage_paused_at_.reset();
            changed = true;
        }
        waiting_for_target_.store(wait != TargetWait::None, std::memory_order_release);
    }
    // Whoever tells the user stopped looking when the wait began.
    if (changed && outage_cb_) outage_cb_();
}

// Capture always opens with TryOpen: a capture that won't open fails the build and the backoff loop
// retries, at startup too. fatal_open only decides the encoder: at startup the hardware encoder is
// still tried (TryOpen) and falls back to x264, whose Open() dies if even it can't start.

void PipelineSupervisor::SetGameGpu(std::optional<AdapterId> luid) {
    std::lock_guard<std::mutex> lock(game_gpu_mutex_);
    const bool same = luid.has_value() == game_gpu_.has_value() && (!luid || SameLuid(*luid, *game_gpu_));
    if (same) return;
    if (!luid && game_gpu_) {
        game_gpu_held_        = game_gpu_;
        game_gpu_cleared_qpc_ = QpcNow();
    }
    game_gpu_ = luid;
}

std::optional<AdapterId> PipelineSupervisor::EffectiveGameGpu() const {
    std::lock_guard<std::mutex> lock(game_gpu_mutex_);
    if (game_gpu_) return game_gpu_;
    // Held for as long as a save can reach back: switching sooner cuts a barrier through the
    // game's last footage, and Ring::Pin() can't cross one. A disarmed ring rebuilds fresh anyway.
    if (game_gpu_held_ && ring_ && armed_.load(std::memory_order_acquire) &&
        QpcNow() - game_gpu_cleared_qpc_ < ring_->MaxAge())
        return game_gpu_held_;
    return std::nullopt;
}

std::vector<AdapterFacts> PipelineSupervisor::ListAdapters() const {
    return adapter_lister_ ? adapter_lister_() : supervisor_system::ListAdapters();
}

std::optional<EncodeAdapter> PipelineSupervisor::ResolveAdapter(const CaptureTarget& target, const AdapterId* exclude) {
    const std::optional<AdapterId> game_gpu = EffectiveGameGpu();
    const AdapterId* game = game_gpu ? &*game_gpu : nullptr;
    if (!exclude && unusable_gpu_ && encoder_opts_.adapter == "auto") exclude = &*unusable_gpu_;
    if (adapter_resolver_) return adapter_resolver_(exclude, game);
    return supervisor_system::ResolveAdapter(encoder_opts_.adapter, target, exclude, game);
}

bool PipelineSupervisor::RuntimeReplaced() const {
    return runtime_replaced_cb_ && (runtime_replaced_check_ ? runtime_replaced_check_() : supervisor_system::RuntimeReplaced());
}

bool PipelineSupervisor::ShouldReturnToPickedAdapter() {
    const auto now = std::chrono::steady_clock::now();
    // A game starting or (after the hold) leaving changes auto's pick: check now and switch on the
    // first answer, or a save a minute into the game would reach back only to a late switch. The
    // twice-in-a-row rule below is for a driver still installing, which this isn't.
    const std::optional<AdapterId> game_gpu = encoder_opts_.adapter == "auto" ? EffectiveGameGpu() : std::nullopt;
    const bool game_changed = game_gpu.has_value() != game_gpu_applied_.has_value() ||
                              (game_gpu && !SameLuid(*game_gpu, *game_gpu_applied_));
    game_gpu_applied_ = game_gpu;
    if (game_changed && !game_gpu) {
        std::lock_guard<std::mutex> lock(game_gpu_mutex_);
        if (!game_gpu_) game_gpu_held_.reset();  // the hold is over; a later longer buffer can't revive it
    }
    if (probe_task_.valid() && probe_task_.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
        if (SettleProbe(probe_request_, probe_task_.get())) next_adapter_check_ = now;
    }
    if (!game_changed && now < next_adapter_check_) return false;
    // After a failed return, the backoff still decides when to try again.
    if (game_changed && adapter_return_failures_ > 0 && now < next_adapter_check_) return false;
    next_adapter_check_ = now + adapter_recheck_;

    EncodeAdapter current;
    {
        std::lock_guard<std::mutex> lock(params_mutex_);
        current = encode_adapter_;
    }
    // Auto's pick follows the recorded monitor's GPU, so any adapter can be the wrong one. An explicit
    // nvidia on NVENC is where it should be, as are amd on AMF and intel on Quick Sync; off it, the
    // GPU was missing when the pipeline was built (a driver reset) and may be back. The CPU is always
    // available. After a hardware encoder wouldn't open, retrying here would cut the ring every check.
    const std::string&                  pref  = encoder_opts_.adapter;
    const std::optional<EncoderBackend> named = pref == "nvidia" ? std::optional(EncoderBackend::Nvenc)
                                              : pref == "amd"    ? std::optional(EncoderBackend::Amf)
                                              : pref == "intel"  ? std::optional(EncoderBackend::Qsv)
                                                                 : std::nullopt;
    // The CPU because a GPU was given up on is different: another GPU may have come back since.
    const bool gave_up     = hang_gate_.GaveUp();
    const bool cpu_is_last = on_cpu_fallback_ && !(gave_up && !leaked_while_gated_ && CpuFallbackCode() == kFaultTestsLoseGpu);
    const bool can_improve = !cpu_is_last && (pref == "auto" || (named && current.backend != *named));
    if (!can_improve) {
        return_for_game_ = adapter_differed_ = false;
        return false;
    }
    std::optional<EncodeAdapter> picked = ResolveAdapter(EffectiveTarget());
    if (gave_up && picked && IsHungGpu(*picked)) picked = InsteadOfGivenUp(EffectiveTarget(), *picked);
    // AMF would need an engine restart (BuildGeneration), which costs the buffer: not worth it while
    // another GPU records well. The CPU is.
    const bool restart_only = picked && picked->backend == EncoderBackend::Amf &&
                              current.backend != EncoderBackend::X264 && RuntimeReplaced();
    const bool differs = picked && !restart_only &&
                         (!SameLuid(picked->luid, current.luid) || picked->backend != current.backend);
    // Twice in a row: a driver still installing can list its adapter before it can encode.
    const bool settled = differs && (adapter_differed_ || game_changed);
    return_for_game_ = settled && (game_changed || return_for_game_);  // kept while a gated GPU is tested
    adapter_differed_ = differs;
    // A gated GPU is tested while this one goes on recording: a return that then waits at the gate
    // would cut the ring for nothing.
    return settled && PassHangGate(*picked, /*recording=*/true);
}

void PipelineSupervisor::CutSegment(BarrierKind kind) {
    if (pending_barrier_qpc_ == 0 || kind == BarrierKind::kHard) pending_barrier_kind_ = kind;
    pending_barrier_qpc_ = QpcNow();
}

bool PipelineSupervisor::ReturnToPickedAdapter(int& backoff_index) {
    if (!return_for_game_) {
        Log::Info("encode adapter    the GPU encode.adapter wants is back -- rebuilding on it");
        Telemetry::Event("encode_adapter_return", "");
    } else if (game_gpu_applied_) {
        Log::Info("encode adapter    the game renders on another GPU -- recording there");
        Telemetry::Event("encode_adapter_game", "to=game");
    } else {
        Log::Info("encode adapter    the game's footage aged out -- back to the display's GPU");
        Telemetry::Event("encode_adapter_game", "to=display");
    }
    return_for_game_ = false;
    adapter_differed_ = false;
    EncodeAdapter left;
    {
        std::lock_guard<std::mutex> lock(params_mutex_);
        left = encode_adapter_;
    }
    rebuilding_.store(true, std::memory_order_release);
    TeardownGeneration();
    CutSegment(BarrierKind::kInterruption);  // another codec or GPU can't share a segment

    const auto try_build = [this] { return TryBuild("encode adapter return"); };
    const std::optional<AdapterId> refused = std::exchange(refused_gpu_, std::nullopt);  // this try is for it
    bool built = try_build();
    if (built) {
        adapter_return_failures_ = 0;
    } else if (!restarting_) {
        // Each failed try cuts the ring, so they get rarer: 5 minutes, doubling to an hour at the real
        // 15 s recheck. These failures say nothing about the GPU's own fallback count either.
        const int factor = (std::min)(240, 20 << (std::min)(adapter_return_failures_, 4));
        ++adapter_return_failures_;
        next_adapter_check_ = std::chrono::steady_clock::now() + adapter_recheck_ * factor;
        hw_open_failures_ = 0;
        next_build_adapter_ = left;
        if (!refused_gpu_) refused_gpu_ = refused;
        Log::Info("encode adapter    it can't encode yet -- staying on the previous GPU, trying again later");
        built = try_build();
    }
    if (built) {
        rebuilding_.store(false, std::memory_order_release);
        return true;
    }
    const int attempt = static_cast<int>(rebuild_count_.load(std::memory_order_acquire)) + 1;
    return RebuildWithBackoff(attempt, backoff_index);
}

bool PipelineSupervisor::TryBuild(const char* context, bool fatal_open) {
    return supervisor_system::GuardBuild(context, [&] { return BuildGeneration(fatal_open); });
}

bool PipelineSupervisor::BuildGeneration(bool fatal_open) {
    last_build_wait_  = TargetWait::None;
    last_build_gated_ = false;
    // Re-resolved every build: an adapter that disappeared since the last one (MUX switch, driver
    // reset) falls back to auto here rather than failing forever.
    // Auto and the CPU target follow the monitor being recorded (ResolveAdapter).
    const CaptureTarget target = EffectiveTarget();
    const AdapterId* skip = refused_gpu_ && encoder_opts_.adapter == "auto" ? &*refused_gpu_ : nullptr;
    std::optional<EncodeAdapter> adapter =
        next_build_adapter_ ? next_build_adapter_ : ResolveAdapter(target, skip);
    // The pick is a hung GPU not tested yet, and something else records: the CPU, which took over while
    // that GPU was away, or another GPU, where a game ran. A rebuild for another reason stays there
    // (ShouldReturnToPickedAdapter tests the hung one), unless that GPU has hung as well.
    bool stay = false;
    const bool hung    = adapter && !restarting_ && IsHungGpu(*adapter);
    const bool gave_up = hung && hang_gate_.GaveUp();
    if (const EncodeAdapter current = CurrentEncodeAdapter();
        hung && !hang_gate_.Blocks(current.luid, current.backend) &&
        (current.backend == EncoderBackend::X264 ? !gave_up
                                                 : !leaked_while_gated_ && (!gave_up || encoder_opts_.adapter == "auto"))) {
        for (const AdapterFacts& a : ListAdapters())
            if (SameLuid(a.luid, current.luid)) stay = true;
        if (stay) adapter = current;
    }
    // Test encodes kept losing that GPU, so none runs again: another GPU on Auto, else the CPU, as when
    // an encoder won't open. Capture stays on the hung one, which still draws. Once another GPU's
    // encoder has hung as well, the CPU whichever is picked: the gate can't test a second GPU.
    if (gave_up && !stay) {
        if (const auto other = InsteadOfGivenUp(target, *adapter); other && !trying_other_gpu_)
            adapter = other;
        else
            adapter->backend = EncoderBackend::X264;
    } else if (adapter && !stay && hang_gate_.GaveUp() && leaked_while_gated_) {
        adapter->backend = EncoderBackend::X264;
    }
    // Also when that GPU is out of the system and the CPU is all there is.
    const bool cpu_instead = adapter && !stay && hang_gate_.GaveUp() &&
                             adapter->backend == EncoderBackend::X264 && encoder_opts_.adapter != "cpu";
    if (!adapter) {
        // Not even a software adapter: nothing can capture, so the CPU encoder can't help either.
        // Retried like any failed build.
        Log::Warn("pipeline build: no display adapter to capture on");
        return false;
    }
    // After a leak, nothing opens on that GPU and backend until a test encode passes (PassHangGate).
    // Before capture opens: a gated build holds nothing.
    if (!stay && !PassHangGate(*adapter)) {
        last_build_gated_ = true;
        return false;
    }
    // A new driver is also what may fix a GPU that was given up on, when that left only the CPU.
    const bool wants_amf = adapter->backend == EncoderBackend::Amf ||
                           (gave_up && cpu_instead && hang_gate_.Request().backend == EncoderBackend::Amf);
    if (wants_amf && RuntimeReplaced() && runtime_replaced_cb_(hang_gate_.Strikes())) {
        restarting_       = true;
        last_build_gated_ = true;
        return false;
    }
    next_build_adapter_.reset();  // used, now that this build goes ahead
    {
        std::lock_guard<std::mutex> lock(params_mutex_);
        if (!SameLuid(encode_adapter_.luid, adapter->luid) || encode_adapter_.backend != adapter->backend)
            Log::InfoW(L"encode adapter    %ls  (%hs)", adapter->description.c_str(),
                       BackendName(adapter->backend));
        encode_adapter_ = *adapter;
        // The CPU on purpose is not a fallback.
        if (adapter->backend == EncoderBackend::X264 && !cpu_instead) cpu_fallback_code_.clear();
    }

    std::unique_ptr<ICaptureSource> capture =
        capture_factory_ ? capture_factory_() : supervisor_system::MakeCapture();
    const bool opened_with_cursor = capture_cursor_.load();
    if (!capture->TryOpen(opened_with_cursor, EffectiveTarget(), adapter->luid)) {
        if (capture->WaitingForDisplay()) {
            if (target_wait_logged_ != TargetWait::NoDisplay) {
                Log::Info("pipeline build: no display shows the monitor to record (%s, %d active display paths, "
                          "up %llus) -- checking every second",
                          capture->FaultReason().c_str(), supervisor_system::DisplayPaths(),
                          static_cast<unsigned long long>(QpcNow() / QpcFrequency()));
                target_wait_logged_ = TargetWait::NoDisplay;
            }
            last_build_wait_ = TargetWait::NoDisplay;
            return false;
        }
        if (!capture->FaultReason().empty()) {
            // A real fault: log it the same way the encoder-open-failed branch below does, and let
            // the caller's backoff retry.
            Log::Warn("pipeline build: capture open failed -- %s", capture->FaultReason().c_str());
            return false;
        }
        // A strict Mode::Window with no match, or with only a minimized one, returns false with
        // FaultReason() left empty: a routine condition worth one log line per transition, not a
        // flood on every RebuildWithBackoff attempt.
        const TargetWait wait = capture->DeclinedMinimized() ? TargetWait::Minimized : TargetWait::Missing;
        if (target_wait_logged_ != wait) {
            Log::Info(wait == TargetWait::Minimized
                          ? "pipeline build: capture target minimized -- waiting for it to be restored"
                          : "pipeline build: capture target not running -- checking every second");
            target_wait_logged_ = wait;
        }
        last_build_wait_ = wait;
        return false;
    }
    target_wait_logged_ = TargetWait::None;

    std::unique_ptr<IVideoEncoder> encoder;
    std::unique_ptr<FrameScaler>   scaler;
    std::optional<EncodeAdapter>   other_gpu;
    if (!OpenEncodeStage(*capture, fatal_open, "pipeline build", encoder, scaler,
                         trying_other_gpu_ ? nullptr : &other_gpu)) {
        capture->Close();
        if (!other_gpu) return false;
        // Once per build: the other GPU's own failure goes to x264, not back here.
        next_build_adapter_ = std::move(other_gpu);
        struct Trying {
            bool& flag;
            explicit Trying(bool& f) : flag(f) { flag = true; }
            ~Trying() { flag = false; }  // also when the build throws
        } trying(trying_other_gpu_);
        return BuildGeneration(fatal_open);
    }
    if (cpu_instead) NoteCpuAfterLostGpu(hang_gate_.Request().backend);

    capture->SetOutputFramerate(fps_);
    capture->StartCapture();

    ICaptureSource* cap = capture.get();
    IVideoEncoder* enc = encoder.get();
    FrameScaler*   scl = scaler.get();
    {
        std::lock_guard<std::mutex> lock(gen_mutex_);
        // A cursor change that landed during the open found no capture_ to apply to. Its writer
        // stores before taking this lock, so either it sees capture_ or this sees its value.
        if (const bool cursor = capture_cursor_.load(); cursor != opened_with_cursor)
            capture->SetCursorCaptureEnabled(cursor);
        capture_ = std::move(capture);
        scaler_  = std::move(scaler);
        encoder_ = std::move(encoder);
    }
    // Raw references are fine here: StartSegment starts the Pacer on these exact objects, and
    // TeardownGeneration always stops (joins) that Pacer before the unique_ptrs above are allowed
    // to go -- see the header's gen_mutex_ comment.
    StartSegment(*cap, *enc, scl);
    if (const auto outage = CurrentOutage(); outage && outage_reported_)
        Log::Info("pipeline  recording is back after %.0fs", outage->Seconds());
    EndOutage();
    return true;
}

// What a hardware open was asked to do, for the fallback report: its log line carries the same facts,
// but the log tail is often cut before them, and Sentry can't search an attachment.
crash_upload::ErrorContext PipelineSupervisor::EncodeReportContext(const ICaptureSource& capture, const char* context,
                                                                   VideoSize out, VideoCodec planned) const {
    const auto size = [](uint32_t w, uint32_t h) { return std::to_string(w) + "x" + std::to_string(h); };
    const char* mode = target_.mode == CaptureTarget::Mode::Monitor  ? "monitor"
                     : target_.mode == CaptureTarget::Mode::Window   ? "window"
                                                                     : "game";
    return {
        {"open", context},
        {"capture_size", size(capture.Width(), capture.Height())},
        {"encode_size", size(out.width, out.height)},
        {"capture_resolution", capture_resolution_},
        {"codec", std::string(VideoCodecName(encoder_opts_.codec)) + " -> " + VideoCodecName(planned)},
        {"target", std::string(mode) + (capture.TargetWindowId() ? " (window)" : " (display)") +
                       (capture.IsTargetMinimized() ? ", minimized" : "")},
        {"fps", std::to_string(fps_)},
    };
}

bool PipelineSupervisor::OpenEncodeStage(ICaptureSource& capture, bool fatal_open, const char* context,
                                         std::unique_ptr<IVideoEncoder>& encoder,
                                         std::unique_ptr<FrameScaler>& scaler,
                                         std::optional<EncodeAdapter>* other_gpu) {
    const uint32_t      src_w   = capture.Width(), src_h = capture.Height();
    const EncodeAdapter adapter = CurrentEncodeAdapter();
    const VideoSize     wanted  = ResolveOutputSize(src_w, src_h, capture_resolution_);
    EncoderOptions      opts    = encoder_opts_;
    const EncodePlan    plan    = PlanEncode(wanted, opts.codec, adapter.av1_align_w, adapter.av1_align_h,
                                             opts.av1_unaligned);
    VideoSize           out     = plan.size;
    if (plan.codec != opts.codec || !(out == wanted))
        Log::Info("%s: AV1 codes %ux%u only padded (aligns to %ux%u); encode.amf_av1_unaligned=%s -> %s %ux%u",
                  context, wanted.width, wanted.height, adapter.av1_align_w, adapter.av1_align_h,
                  opts.av1_unaligned.c_str(), VideoCodecName(plan.codec), out.width, out.height);
    opts.codec = plan.codec;
    if (const std::string inherited = std::exchange(inherited_preset_, {}); preset_auto_ && !inherited.empty()) {
        const int preset = inherited[0] - '0';
        if (preset >= 1 && preset < kAutoStartPreset && inherited.substr(1) == std::string(" ") + BackendName(encode_adapter_.backend)) {
            Log::Info("pipeline  auto: p%d, as before the restart", preset);
            preset_.store(preset, std::memory_order_relaxed);
        }
    }
    opened_preset_ = preset_.load(std::memory_order_relaxed);
    opts.preset    = PresetName(opened_preset_);
    // Null at the source size; else a scaler from the capture's slots to `size`.
    const auto open_scaler = [&](VideoSize size) {
        scaler.reset();
        if (size.width == src_w && size.height == src_h) return true;
        std::vector<GpuTexture*> slots;
        for (uint32_t slot = 0; slot < ICaptureSource::kSlots; ++slot) slots.push_back(capture.SlotTexture(slot));
        scaler = std::make_unique<FrameScaler>();
        std::string error;
        if (!scaler->Open(capture.Device(), slots, src_w, src_h, size.width, size.height, error)) {
            Log::Warn("%s: %s", context, error.c_str());
            scaler.reset();
            return false;
        }
        Log::Info("scaler  %ux%u -> %ux%u  (capture.resolution %s)", src_w, src_h, size.width, size.height,
                  capture_resolution_.c_str());
        return true;
    };
    if (!open_scaler(out)) return false;

    // A hardware encoder always opens non-fatally: when it won't open, the CPU encoder takes over on
    // the same capture device (at startup at once, on a rebuild after kHwOpenFailuresBeforeCpu
    // failed builds, so a driver reset that clears in a few seconds gets the GPU back). Only the CPU
    // encoder opens fatally at startup: with that failing, nothing can record.
    const bool hardware = adapter.backend != EncoderBackend::X264;
    auto make_encoder = [this](EncoderBackend b) {
        return encoder_factory_ ? encoder_factory_(b) : supervisor_system::MakeEncoder(b);
    };
    // The bitrate fits the codec the encoder will open (CodecFor: x264 and NVENC API 11.1 are H.264
    // only). A GPU that lacks AV1 outright opens H.264 inside Open and keeps AV1's bitrate.
    encoder = make_encoder(adapter.backend);
    const uint32_t kbps = BitrateForOpenedCodec(bitrate_kbps_, opts.preset_bitrate_codec, encoder->CodecFor(plan.codec));
    if (kbps != bitrate_kbps_) Log::Info("%s: %u kbps for the codec it opened (preset gave %u)", context, kbps, bitrate_kbps_);
    bool opened =
        (fatal_open && !hardware)
            ? encoder->Open(capture.Device(), out.width, out.height, fps_, kbps, keyframe_sec_, opts)
            : encoder->TryOpen(capture.Device(), out.width, out.height, fps_, kbps, keyframe_sec_, opts);
    // A size the GPU won't take (H.264 past 4096 wide, a tiny window) is scaled into its range once,
    // rather than leaving the GPU for the CPU, which would struggle at exactly the large sizes.
    std::optional<IVideoEncoder::SizeRange> limits;
    if (hardware && !opened && encoder->FaultCode() == IVideoEncoder::kFaultSizeOutOfRange) limits = encoder->SizeLimits();
    if (limits) {
        const VideoSize fit = FitIntoLimits(out, limits->min_width, limits->min_height, limits->max_width,
                                            limits->max_height);
        const EncodePlan refit = PlanEncode(fit, opts.codec, adapter.av1_align_w, adapter.av1_align_h, opts.av1_unaligned);
        Log::Info("%s: %ux%u is outside %s's %ux%u to %ux%u -- scaling to %ux%u", context, out.width, out.height,
                  BackendName(adapter.backend), limits->min_width, limits->min_height, limits->max_width,
                  limits->max_height, refit.size.width, refit.size.height);
        if (open_scaler(refit.size)) {
            out        = refit.size;
            opts.codec = refit.codec;
            encoder    = make_encoder(adapter.backend);
            opened = encoder->TryOpen(capture.Device(), out.width, out.height, fps_, kbps, keyframe_sec_, opts);
        } else if (!open_scaler(out)) {
            return false;
        }
    }
    if (hardware && opened) {
        hw_open_failures_ = 0;
        on_cpu_fallback_  = false;
        std::lock_guard<std::mutex> lock(params_mutex_);
        cpu_fallback_code_.clear();
    }
    // A driver too old for every NVENC API this build carries won't change until it's updated: no
    // retries, and auto never picks that GPU again in this run (ResolveAdapter).
    // The same for a GPU whose driver refuses it a session: it has no encoder.
    const std::string fault = hardware && !opened ? encoder->FaultCode() : std::string();
    const bool driver_too_old = fault == IVideoEncoder::kFaultDriverTooOld;
    const bool permanent      = driver_too_old || fault == IVideoEncoder::kFaultNoEncoderOnGpu;
    if (permanent) unusable_gpu_ = adapter.luid;
    // No NVENC library: no driver, or a GPU without NVENC. Retried like any failure (mid driver
    // update the DLL is briefly missing), but the fallback isn't a bug to report.
    const bool no_encoder = IVideoEncoder::NoHardwareEncoder(fault);
    if (hardware && !opened && (fatal_open || permanent || ++hw_open_failures_ >= kHwOpenFailuresBeforeCpu)) {
        const std::string reason = std::string(BackendName(adapter.backend)) + " would not open: " +
                                   encoder->FaultReason();
        // Auto picked the display's GPU over another with a hardware encoder: that one comes before
        // the CPU. The recheck tries this GPU again later (ReturnToPickedAdapter's backoff).
        if (other_gpu && encoder_opts_.adapter == "auto") {
            std::optional<EncodeAdapter> next = ResolveAdapter(EffectiveTarget(), &adapter.luid);
            if (next && next->backend != EncoderBackend::X264) {
                Log::Warn("%s: %s -- trying %s on the other GPU", context, reason.c_str(), BackendName(next->backend));
                Telemetry::Event("encoder_other_gpu", "from=%s to=%s reason=\"%s\"", BackendName(adapter.backend),
                                 BackendName(next->backend), encoder->FaultReason().c_str());
                encoder.reset();
                scaler.reset();
                *other_gpu   = std::move(next);
                refused_gpu_ = adapter.luid;
                return false;
            }
        }
        Log::Warn("%s: %s -- recording on the CPU (x264) instead", context, reason.c_str());
        Telemetry::Event("encoder_fallback", "from=%s reason=\"%s\"", BackendName(adapter.backend),
                         encoder->FaultReason().c_str());
        const std::string code = encoder->FaultCode();
        crash_upload::ErrorContext report = EncodeReportContext(capture, context, out, opts.codec);
        if (const auto lim = encoder->SizeLimits(); lim || limits) {
            const IVideoEncoder::SizeRange& r = lim ? *lim : *limits;
            report.emplace_back("encoder_limits", std::to_string(r.min_width) + "x" + std::to_string(r.min_height) +
                                                      " to " + std::to_string(r.max_width) + "x" +
                                                      std::to_string(r.max_height));
        }
        if (limits) report.emplace_back("refit", "tried");
        if (!no_encoder)
            crash_upload::ReportError(crash_upload::ErrorKind::Encoder, "fallback:" + (code.empty() ? "unknown" : code),
                                      BackendName(adapter.backend),
                                      "hardware encoder would not open, recording on the CPU", std::nullopt, report);
        encoder = make_encoder(EncoderBackend::X264);
        const uint32_t x264_kbps = BitrateForOpenedCodec(bitrate_kbps_, opts.preset_bitrate_codec, VideoCodec::H264);
        opened  = fatal_open ? encoder->Open(capture.Device(), out.width, out.height, fps_, x264_kbps,
                                             keyframe_sec_, opts)
                             : encoder->TryOpen(capture.Device(), out.width, out.height, fps_, x264_kbps,
                                                keyframe_sec_, opts);
        if (opened) {
            {
                std::lock_guard<std::mutex> lock(params_mutex_);
                encode_adapter_.backend = EncoderBackend::X264;
                cpu_fallback_code_      = code;
            }
            // Once per fallback, not on every rebuild that tries the GPU again and falls back again.
            if (!on_cpu_fallback_ && encoder_fallback_cb_) encoder_fallback_cb_(code);
            on_cpu_fallback_ = true;
        }
    }
    if (!opened) {
        Log::Warn("%s: encoder open failed at %ux%u -- %s", context, out.width, out.height,
                   encoder->FaultReason().c_str());
        encoder.reset();
        scaler.reset();
        return false;
    }
    // Scaled: the encoder's one input is the scaler's output (slot 0, pacer.h). Native: the
    // capture's stage slots, in slot order.
    const uint32_t inputs = scaler ? 1 : ICaptureSource::kSlots;
    for (uint32_t slot = 0; slot < inputs; ++slot) {
        GpuTexture* tex = scaler ? scaler->Output() : capture.SlotTexture(slot);
        if (!encoder->RegisterSlot(tex, out.width, out.height)) {
            Log::Warn("%s: RegisterSlot(%u) failed -- %s", context, slot, encoder->FaultReason().c_str());
            encoder.reset();
            scaler.reset();
            return false;
        }
    }
    // The health probe's settings should this encoder leak (NoteLeaks). x264 never leaks.
    if (const EncodeAdapter now_on = CurrentEncodeAdapter(); now_on.backend != EncoderBackend::X264) {
        last_open_ = EncoderHealthRequest{now_on.backend, now_on.luid, encoder->Codec(), out.width, out.height, fps_,
                                          kbps, keyframe_sec_, opts.preset, opts.rate_control, opts.cq,
                                          opts.max_bitrate_kbps};
        adapters_at_open_.clear();
        for (const AdapterFacts& a : ListAdapters()) adapters_at_open_.push_back(a.luid);
    }
    // What actually records (after any fallback), for telemetry.py's per-run summary.
    Telemetry::Event("encoder_open", "backend=%s codec=%s size=%ux%u fps=%u",
                     BackendName(CurrentEncodeAdapter().backend), VideoCodecName(encoder->Codec()), out.width,
                     out.height, fps_);
    return true;
}

// The one place a new generation's parameters are published, its barrier is dropped and its pacer
// is started -- in that order, and deliberately not duplicated between the two build paths (full
// rebuild and resolution reopen). Getting this order wrong in one of two copies is exactly how the
// one-avcC-per-track bug class comes back: the barrier has to carry the params of the segment it
// starts, and it has to be in the ring before the first AU of that segment is appended.
void PipelineSupervisor::StartSegment(ICaptureSource& capture, IVideoEncoder& encoder, FrameScaler* scaler) {
    // The coded size: the mux writes avcC/av1C/tkhd from it, so it must match the stream. H.264
    // codes the size it was opened at (its SPS crops any padding); AV1 may pad past it
    // (encode.amf_av1_unaligned=pad), and its sequence header says by how much.
    auto seg          = std::make_shared<SegmentParams>();
    seg->codec        = encoder.Codec();
    seg->codec_header = encoder.SequenceParams();
    seg->width        = scaler ? scaler->Width() : capture.Width();
    seg->height       = scaler ? scaler->Height() : capture.Height();
    seg->picture_width  = seg->width;
    seg->picture_height = seg->height;
    seg->fps          = fps_;
    if (seg->codec == VideoCodec::AV1)
        Av1CodedSize(seg->codec_header.data(), seg->codec_header.size(), seg->width, seg->height);
    {
        std::lock_guard<std::mutex> lock(params_mutex_);
        params_.codec_header  = seg->codec_header;
        params_.codec         = seg->codec;
        params_.width         = seg->width;
        params_.height        = seg->height;
        params_.source_width  = capture.Width();
        params_.source_height = capture.Height();
        params_.picture_width  = seg->picture_width;
        params_.picture_height = seg->picture_height;
        params_.fps           = fps_;
    }
    {
        // For a crash report (crash.h): what opened last. Kept through teardown on purpose, since a
        // crash inside an encoder's Close needs it; with one pipeline per monitor, the latest one.
        const EncodeAdapter adapter = CurrentEncodeAdapter();
        char line[256];
        std::snprintf(line, sizeof(line), "%s %s %ux%u@%u from %ux%u on %s", BackendName(adapter.backend),
                    VideoCodecName(seg->codec), seg->width, seg->height, fps_, capture.Width(), capture.Height(),
                    NarrowUtf8(adapter.description).c_str());
        crash::SetContext(crash::Context::Pipeline, line);
    }

    // A game that crashed with the GPU: the rebuild may have found another window, or the display.
    const uint64_t window = capture.TargetWindowId();
    if (window != segment_window_) pending_barrier_kind_ = BarrierKind::kHard;
    segment_window_ = window;

    if (pending_barrier_qpc_ != 0) {
        // Latched at teardown (when the last AU of the previous segment had already been appended,
        // since the pacer was joined first) and dropped here, before this generation's pacer
        // produces its first AU.
        if (ring_) ring_->Barrier(pending_barrier_qpc_, seg, pending_barrier_kind_);
        Log::Info("segment barrier  qpc=%lld  %ux%u  ring_barriers=%zu%s",
                  static_cast<long long>(pending_barrier_qpc_), seg->width, seg->height,
                  ring_ ? ring_->BarrierCount() : size_t{0},
                  pending_barrier_kind_ == BarrierKind::kInterruption ? "  (a save writes both sides)" : "");
        pending_barrier_qpc_ = 0;
    } else if (ring_) {
        // First generation of the process: no cut to mark, but the ring still needs to know what
        // the data arriving now was encoded with, for a save that happens before any barrier.
        ring_->SetBaseSegmentParams(seg);
    }

    auto pacer = std::make_unique<Pacer>();
    pacer->SetFlightRecorder(&flight_);
    pacer->SetPresetSource(&preset_, opened_preset_);
    preset_logged_seq_ = 0;
    pacer->Start(capture, encoder, fps_, cb_, pre_encode_cb_, scaler);
    std::lock_guard<std::mutex> lock(gen_mutex_);
    pacer_ = std::move(pacer);
}

// The monitor changed resolution: the frame pool has to be recreated at the new size and the
// encoder reopened (NVENC cannot change resolution in place), but the *capture device and WGC
// item survive* -- and so does everything already in the ring. Losing the user's buffer on every
// alt-tab is the wrong trade; the barrier is what keeps a save from straddling the two segments,
// not a flush.
//
// Returns false if the reopen failed, in which case the caller falls back to a full backoff
// rebuild -- pending_barrier_qpc_ is already latched by then, so that rebuild drops the same
// barrier this one would have.
bool PipelineSupervisor::ReopenForResolution(uint32_t w, uint32_t h) {
    if (!ReopenEncodeStage("resolution reopen", w, h)) return false;
    resolution_change_count_.fetch_add(1, std::memory_order_release);
    return true;
}

bool PipelineSupervisor::ReopenEncodeStage(const char* context, uint32_t w, uint32_t h) {
    std::unique_ptr<IVideoEncoder> old_encoder;
    std::unique_ptr<FrameScaler>   old_scaler;
    {
        std::lock_guard<std::mutex> lock(gen_mutex_);
        old_encoder = std::move(encoder_);
        old_scaler  = std::move(scaler_);
    }
    DetachAndStopPacer();  // must be first: the pacer thread may be inside EncodeSlot right now
    if (old_encoder) old_encoder->Close();
    old_scaler.reset();  // after the encoder that had its output registered

    ICaptureSource* capture = nullptr;
    {
        std::lock_guard<std::mutex> lock(gen_mutex_);
        capture = capture_.get();
    }
    if (!capture) return false;

    // Latched between the last AU of the old segment (the pacer is joined) and the first of the
    // new one (this generation's pacer has not started yet) -- the cut is genuinely empty. Before
    // Recreate, so the fallback rebuild after a failed one still drops it.
    CutSegment(BarrierKind::kHard);
    if (w && h && !capture->Recreate(w, h)) return false;

    // Same adapter as the capture device that survives this reopen (CurrentEncodeAdapter), and a
    // new scaler: the old one went with the encoder that registered its output (and Recreate
    // replaced the slot textures its views pointed at).
    std::unique_ptr<IVideoEncoder> encoder;
    std::unique_ptr<FrameScaler>   scaler;
    if (!OpenEncodeStage(*capture, /*fatal_open=*/false, context, encoder, scaler)) return false;

    IVideoEncoder* enc = encoder.get();
    FrameScaler*   scl = scaler.get();
    {
        std::lock_guard<std::mutex> lock(gen_mutex_);
        scaler_  = std::move(scaler);
        encoder_ = std::move(encoder);
    }
    StartSegment(*capture, *enc, scl);
    return true;
}

bool PipelineSupervisor::PresetWaitsForReopen(const Pacer& pacer) const {
    const Pacer::PresetReport r = pacer.LastPresetChange();
    return r.seq != 0 && r.result != IVideoEncoder::PresetChange::kApplied && r.preset != opened_preset_ &&
           r.preset == preset_.load(std::memory_order_relaxed);
}

// Moves the current Pacer out, stops (joins) it and records its per-generation counters. Both
// teardown paths go through here so the stats snapshot cannot drift between them.
std::unique_ptr<Pacer> PipelineSupervisor::DetachAndStopPacer() {
    std::unique_ptr<Pacer> pacer;
    {
        std::lock_guard<std::mutex> lock(gen_mutex_);
        pacer = std::move(pacer_);
    }
    if (!pacer) return pacer;
    pacer->Stop();
    LogPresetChange(*pacer);  // one made since the last watchdog poll would go with this pacer
    std::lock_guard<std::mutex> lock(stats_mutex_);
    last_stats_.ticks_submitted = pacer->TicksSubmitted();
    last_stats_.duplicate_ticks = pacer->DuplicateTicks();
    last_stats_.late_ticks      = pacer->LateTicks();
    last_stats_.resync_count    = pacer->ResyncCount();
    last_stats_.timer_backend   = pacer->TimerBackend();
    last_stats_.latency         = pacer->ComputeLatencyStats();
    retired_counters_.Add(pacer->ReadCounters());
    return pacer;
}

void PipelineSupervisor::TeardownGeneration(FaultInfo* out_fault,
                                            const std::function<void(const FaultInfo&)>& on_fault) {
    // This ordering is NOT wmain's final-shutdown ordering (capture.Close(); pacer.Stop();
    // encoder.Close(); -- safe there only because the pacer is known-idle by that point in a
    // single-shot run). Mid-session, the pacer thread may be inside ClaimSlotForEncoding/
    // EncodeSlot this instant; capture.Close() or encoder.Close() first would be a use-after-free
    // on the pointers that thread is holding. Stop (join) the pacer first, always.
    DetachAndStopPacer();

    std::unique_ptr<ICaptureSource> capture;
    std::unique_ptr<FrameScaler>    scaler;
    std::unique_ptr<IVideoEncoder> encoder;
    {
        std::lock_guard<std::mutex> lock(gen_mutex_);
        capture = std::move(capture_);
        scaler  = std::move(scaler_);
        encoder = std::move(encoder_);
    }
    // Read the fault reason here, with the pacer thread already joined above -- encoder.h's
    // FaultReason() contract requires that (a torn std::string read otherwise, since the pacer
    // thread is the only writer and Pacer::Stop() just guaranteed it is no longer running). Must
    // happen before `encoder`'s unique_ptr goes out of scope at the end of this function.
    if (out_fault) {
        if (capture && !capture->IsHealthy()) {
            out_fault->reason  = capture->HealthIssue();
            out_fault->code    = out_fault->reason.find("capture item closed") != std::string::npos ? "item_closed"
                                                                                                    : "device_removed";
            out_fault->capture = true;
        } else if (encoder && encoder->Faulted()) {
            out_fault->reason = encoder->FaultReason();
            out_fault->code   = encoder->FaultCode();
        }
        if (out_fault->code.empty()) out_fault->code = "unknown";
        out_fault->backend = CurrentEncodeAdapter().backend;
        if (on_fault) on_fault(*out_fault);
    }
    const uint32_t leaked_before = EncodersLeakedOnThisThread();  // this pipeline's, not another's
    if (encoder) encoder->Close();
    const bool leaked = EncodersLeakedOnThisThread() > leaked_before;
    // An encoder can fail before its device says it's gone, and closing it can take a minute: ask again
    // while the device is still here. The fault keeps the code it was logged with.
    if (out_fault && capture && !capture->IsHealthy() &&
        std::string_view(capture->HealthIssue()).find("capture item closed") == std::string_view::npos)
        BeginOutage(/*gpu=*/true);
    scaler.reset();  // after the encoder (its output was registered), before the capture slots it reads
    if (capture) capture->Close();
    // Not on Stop (running_ is already false): Exit must never wait for a probe or restart.
    if (leaked && running_.load(std::memory_order_acquire)) NoteLeak();
}

void PipelineSupervisor::NoteLeak() {
    const uint32_t leaked = EncodersLeaked();
    const bool was_closed = hang_gate_.IsClosed();
    if (!was_closed) adapters_at_hang_ = adapters_at_open_;
    hung_gpu_back_ = false;
    leaked_while_gated_ = was_closed;
    hang_gate_.Close(last_open_, std::chrono::steady_clock::now());
    hang_gated_.store(true, std::memory_order_release);
    if (!was_closed)
        Log::Warn("pipeline  encoder session leaked (%u so far): no %s encoder on this GPU until a test "
                  "encode in a child process passes (strike %d)",
                  leaked, BackendName(last_open_.backend), hang_gate_.Strikes());
    // The restart itself waits for a passing probe (PassHangGate): a successor on a GPU that
    // is still hung would only hang again, and leak again.
    if (leaked >= kLeakedEncodersBeforeRestart && encoder_leak_cb_) hang_gate_.RequestRestart();
}

void PipelineSupervisor::NoteCpuAfterLostGpu(EncoderBackend from) {
    {
        std::lock_guard<std::mutex> lock(params_mutex_);
        cpu_fallback_code_ = kFaultTestsLoseGpu;
    }
    if (std::exchange(on_cpu_fallback_, true)) return;  // once per fallback, as in OpenEncodeStage
    Log::Warn("pipeline  test encodes kept losing the GPU -- recording on the CPU (x264) instead");
    Telemetry::Event("encoder_fallback", "from=%s reason=\"%s\"", BackendName(from), kFaultTestsLoseGpu);
    crash_upload::ReportError(crash_upload::ErrorKind::Encoder, std::string("fallback:") + kFaultTestsLoseGpu,
                              BackendName(from), "test encodes kept losing the GPU, recording on the CPU");
    if (encoder_fallback_cb_) encoder_fallback_cb_(kFaultTestsLoseGpu);
}

std::optional<EncodeAdapter> PipelineSupervisor::InsteadOfGivenUp(const CaptureTarget& target, const EncodeAdapter& hung) {
    if (encoder_opts_.adapter != "auto" || leaked_while_gated_) return std::nullopt;
    std::optional<EncodeAdapter> other = ResolveAdapter(target, &hung.luid);
    if (other && (other->backend == EncoderBackend::X264 || IsHungGpu(*other))) other.reset();
    return other;
}

bool PipelineSupervisor::IsHungGpu(const EncodeAdapter& adapter) {
    if (!hang_gate_.IsClosed()) return false;
    if (hang_gate_.Blocks(adapter.luid, adapter.backend)) return true;
    if (adapter.backend != hang_gate_.Request().backend) return false;
    // Another GPU of the same make may open; the hung one back under a new LUID may not yet. It is
    // the hung one when that is gone and this one wasn't here when the encoder opened.
    const AdapterId hung = hang_gate_.Request().luid;
    for (const AdapterId& l : adapters_at_hang_)
        if (SameLuid(l, adapter.luid)) return false;
    for (const AdapterFacts& a : ListAdapters())
        if (SameLuid(a.luid, hung)) return false;
    Log::Info("pipeline  the GPU whose encoder hung is gone, a new %s one is here: testing it first",
              BackendName(adapter.backend));
    hang_gate_.Follow(adapter.luid);
    return true;
}

bool PipelineSupervisor::HungGpuIsBack() const {
    const EncoderHealthRequest& hung = hang_gate_.Request();
    const uint32_t vendor = hung.backend == EncoderBackend::Nvenc ? kVendorNvidia
                            : hung.backend == EncoderBackend::Amf ? kVendorAmd
                                                                  : kVendorIntel;
    bool back = false;
    for (const AdapterFacts& a : ListAdapters()) {
        if (SameLuid(a.luid, hung.luid)) return false;
        if (a.vendor_id == vendor && !a.software &&
            std::none_of(adapters_at_hang_.begin(), adapters_at_hang_.end(),
                         [&](const AdapterId& l) { return SameLuid(l, a.luid); }))
            back = true;
    }
    return back;
}

bool PipelineSupervisor::PassHangGate(const EncodeAdapter& adapter, bool recording) {
    if (restarting_) return false;
    if (!hang_gate_.IsClosed()) return true;
    if (!IsHungGpu(adapter)) {
        if (adapter.backend != EncoderBackend::X264 || encoder_opts_.adapter == "cpu" || hang_gate_.GaveUp())
            return true;
        // The hung GPU left the system (a driver reset can do that) and only the CPU is left. The gate
        // stays closed for the GPU, and a leak restart waits for its passing test.
        // Back as a new adapter that failed its encoder probe, there is nothing to wait for. Seen twice:
        // it may have come back since `adapter` was picked.
        const bool seen = hung_gpu_back_;
        hung_gpu_back_  = HungGpuIsBack();
        const bool back = seen && hung_gpu_back_;
        if (back) hang_gate_.AllowCpu();
        if (hang_gate_.AwaitMissing(std::chrono::steady_clock::now())) return false;
        Log::Warn("pipeline  the GPU whose encoder hung %s: recording on the CPU",
                  back ? "is back but can't encode yet" : "hasn't come back");
        return true;
    }
    hang_gate_.Present();
    hung_gpu_back_ = false;
    if (probe_task_.valid()) {
        if (recording) return false;  // ShouldReturnToPickedAdapter takes the outcome
        probe_interrupt_.Set();      // the recording it ran beside is gone
        const EncoderHealthResult r = probe_task_.get();
        if (r.verdict != HealthVerdict::kStopped) return SettleProbe(probe_request_, r);
    }
    if (!hang_gate_.ProbeDue(std::chrono::steady_clock::now())) return false;
    probe_interrupt_.Wait(0);  // clears one left from before
    // Set before that is seen here: a Stop, disarm or reconfigure that already happened.
    if (!running_.load(std::memory_order_acquire) || reconfig_requested_.load(std::memory_order_acquire) ||
        !armed_.load(std::memory_order_acquire))
        return false;
    const EncoderHealthRequest req = hang_gate_.Request();
    const auto run = [probe = health_probe_, stop = &probe_interrupt_, req] {
        return probe ? probe(req, stop) : supervisor_system::CheckHealth(req, stop);
    };
    if (!recording) return SettleProbe(req, run());
    probe_request_ = req;
    probe_task_    = std::async(std::launch::async, run);
    return false;
}

bool PipelineSupervisor::SettleProbe(const EncoderHealthRequest& req, const EncoderHealthResult& r) {
    // The gate may have moved on to the GPU's new LUID while the test ran: it says nothing about that.
    if (r.verdict == HealthVerdict::kStopped || !hang_gate_.Blocks(req.luid, req.backend)) return false;
    const auto now = std::chrono::steady_clock::now();
    hang_gate_.Record(r.verdict, now);
    const bool passed = !hang_gate_.IsClosed();
    hang_gated_.store(!passed, std::memory_order_release);
    Telemetry::Event("encoder_health", "backend=%s verdict=%s ms=%lu strikes=%d failed=%d", BackendName(req.backend),
                     HealthVerdictName(r.verdict), r.elapsed_ms, hang_gate_.Strikes(), hang_gate_.FailedProbes());
    if (r.verdict == HealthVerdict::kPassed) {
        Log::Info("pipeline  test encode passed (%lldms): the %s encoder may open again",
                  static_cast<long long>(r.elapsed_ms), BackendName(req.backend));
    } else if (passed) {
        Log::Warn("pipeline  test encode refused %d times in a row (%s): the usual fallback decides",
                  HangGate::kOpenFailuresBeforeOpening, r.detail.c_str());
    } else if (hang_gate_.GaveUp()) {
        Log::Warn("pipeline  test encode failed: %s (%lldms): %d of them lost the GPU, so no more until Ombra restarts",
                  r.detail.c_str(), static_cast<long long>(r.elapsed_ms), HangGate::kDeviceLossesBeforeGivingUp);
        // The CPU took over while that GPU was away: nothing rebuilds now, so nothing else would say it stays.
        if (encoder_opts_.adapter != "cpu" && CurrentEncodeAdapter().backend == EncoderBackend::X264)
            NoteCpuAfterLostGpu(req.backend);
    } else {
        const auto wait = std::chrono::duration_cast<std::chrono::seconds>(hang_gate_.NextProbe() - now).count();
        Log::Warn("pipeline  test encode failed: %s%s%s (%lldms, %d failed so far) -- next in %llds",
                  HealthVerdictName(r.verdict), r.detail.empty() ? "" : ", ", r.detail.c_str(),
                  static_cast<long long>(r.elapsed_ms), hang_gate_.FailedProbes(), static_cast<long long>(wait));
    }
    if (r.lingering && !reported_lingering_) {
        // A child stuck in a driver call past TerminateProcess: the GPU is wedged beyond one session.
        reported_lingering_ = true;
        crash_upload::ReportError(crash_upload::ErrorKind::Encoder, "encprobe_lingering", BackendName(req.backend),
                                  "test encode child outlived TerminateProcess", std::nullopt,
                                  {{"verdict", HealthVerdictName(r.verdict)}, {"detail", r.detail}});
    }
    if (!passed) return false;
    if (encoder_leak_cb_ && hang_gate_.TakeRestart() &&
        encoder_leak_cb_(EncodersLeaked(), hang_gate_.Strikes(), 
                         preset_auto_ ? std::to_string(preset_.load()) + " " + BackendName(req.backend) : std::string())) {
        restarting_ = true;
        return false;
    }
    return true;
}

PipelineSupervisor::RunStats PipelineSupervisor::LastStats() const {
    std::lock_guard<std::mutex> lock(stats_mutex_);
    return last_stats_;
}

TickCounters PipelineSupervisor::LifetimeCounters() const {
    TickCounters total;
    {
        std::lock_guard<std::mutex> lock(stats_mutex_);
        total = retired_counters_;
    }
    std::lock_guard<std::mutex> lock(gen_mutex_);
    if (pacer_) total.Add(pacer_->ReadCounters());
    return total;
}

void PipelineSupervisor::LogPresetChange(const Pacer& pacer) {
    const Pacer::PresetReport r = pacer.LastPresetChange();
    if (r.seq == preset_logged_seq_) return;
    preset_logged_seq_ = r.seq;
    using PC = IVideoEncoder::PresetChange;
    Log::Info("encoder preset  %s %s", PresetName(r.preset).c_str(),
              r.result == PC::kApplied       ? "applied live"
              : r.result == PC::kUnsupported ? "can't change live -- the encoder reopens"
                                             : "failed live -- the encoder reopens");
}

void PipelineSupervisor::TellEncoderState() {
    const int  preset = running_preset_.load(std::memory_order_relaxed);
    const bool over   = preset_overloaded_.load(std::memory_order_relaxed);
    const bool is_auto = preset_auto_.load(std::memory_order_relaxed);
    if (preset == told_preset_ && over == told_overloaded_ && is_auto == told_auto_) return;
    told_preset_ = preset, told_overloaded_ = over, told_auto_ = is_auto;
    if (encoder_state_cb_) encoder_state_cb_(preset, is_auto, over);
}

void PipelineSupervisor::JudgePreset(const Pacer& pacer) {
    const auto now = std::chrono::steady_clock::now();
    // What the encoder runs: the last Open's preset, or the last live change that applied. A step the
    // encoder can only take at its next start is still pending, and stepping again would pile on it.
    int running = opened_preset_;
    const Pacer::PresetReport r = pacer.LastPresetChange();
    if (r.seq != 0 && r.result == IVideoEncoder::PresetChange::kApplied) running = r.preset;
    running_preset_.store(running, std::memory_order_relaxed);

    if (&pacer != judged_pacer_) {  // a new generation: its counters start at zero
        judged_pacer_ = &pacer;
        judged_base_  = {};
        judged_since_ = now;
        judged_over_  = 0;
        judged_clean_ = 0;
        return;
    }
    if (now - judged_since_ < std::chrono::duration<double>(kPresetWindowSeconds)) return;
    const TickCounters total = pacer.ReadCounters();
    const TickCounters window = total.Since(judged_base_);
    judged_base_  = total;
    judged_since_ = now;

    const bool over = EncoderOverBudget(window, fps_);
    const int  wanted = preset_.load(std::memory_order_relaxed);
    // A preset change (the user's, or Auto's step) starts both streaks over: they judged another preset.
    if (wanted != judged_preset_) judged_preset_ = wanted, judged_over_ = 0, judged_clean_ = 0;
    // (The streaks still judge this window: it ran mostly at the new preset when the change applied live.)

    // Two windows in a row: one load spike (a loading screen, a hitch) must not cost quality for good.
    judged_over_  = over ? judged_over_ + 1 : 0;
    judged_clean_ = over ? 0 : judged_clean_ + 1;
    const bool can_step = preset_auto_.load(std::memory_order_relaxed) && wanted > 1;
    int expected = wanted;
    if (over && judged_over_ >= kPresetOverWindows && can_step && running == wanted &&
        preset_.compare_exchange_strong(expected, wanted - 1, std::memory_order_relaxed)) {
        judged_preset_ = wanted - 1, judged_over_ = 0, judged_clean_ = 0;
        Log::Info("encoder preset  auto: p%d used most of a frame period, trying p%d", wanted, wanted - 1);
        if (Telemetry::Enabled()) Telemetry::Event("preset_auto_step", "from=p%d to=p%d", wanted, wanted - 1);
        preset_overloaded_.store(false, std::memory_order_relaxed);
        return;
    }
    // Pending steps wait for the encoder's next start; overloaded means nothing faster is in reach.
    const bool was = preset_overloaded_.load(std::memory_order_relaxed);
    const bool stuck = !can_step && running == wanted;
    const bool now_over = PresetOverloadedAfter(was, judged_over_, judged_clean_, stuck);
    if (now_over != was) {
        // A clear by a preset change says nothing about the encoder: log only one it measured.
        if (now_over)
            Log::Info("encoder preset  p%d used most of a frame period for %d windows, and Auto won't step it",
                      running, judged_over_);
        else if (stuck)
            Log::Info("encoder preset  p%d within its frame period for %d windows", running, judged_clean_);
        preset_overloaded_.store(now_over, std::memory_order_relaxed);
    }
}

uint64_t PipelineSupervisor::CurrentTicksSubmitted() const {
    std::lock_guard<std::mutex> lock(gen_mutex_);
    return pacer_ ? pacer_->TicksSubmitted() : 0;
}

Pacer::PresetReport PipelineSupervisor::CurrentPresetChange() const {
    std::lock_guard<std::mutex> lock(gen_mutex_);
    return pacer_ ? pacer_->LastPresetChange() : Pacer::PresetReport{};
}

EncodeAdapter PipelineSupervisor::CurrentEncodeAdapter() const {
    std::lock_guard<std::mutex> lock(params_mutex_);
    return encode_adapter_;
}

std::string PipelineSupervisor::CpuFallbackCode() const {
    std::lock_guard<std::mutex> lock(params_mutex_);
    return cpu_fallback_code_;
}

PipelineParams PipelineSupervisor::CurrentParams() const {
    std::lock_guard<std::mutex> lock(params_mutex_);
    return params_;
}

void PipelineSupervisor::TestInjectItemClosed() {
    std::lock_guard<std::mutex> lock(gen_mutex_);
    if (capture_) capture_->TestInjectItemClosed();
}

void PipelineSupervisor::TestInjectDeviceRemoved() {
    std::lock_guard<std::mutex> lock(gen_mutex_);
    if (capture_) capture_->TestInjectDeviceRemoved();
}

void PipelineSupervisor::TestForceContentSize(uint32_t w, uint32_t h) {
    std::lock_guard<std::mutex> lock(gen_mutex_);
    if (capture_) capture_->TestForceContentSize(w, h);
}

// Runs BuildGeneration() on the capped backoff until it succeeds or shutdown is requested. A
// first attempt can fail even for a transient fault -- e.g. the NVIDIA adapter takes a moment to
// reappear after a TDR -- so one failed attempt must not give up; the retry policy says "capped at
// 30s," not "give up after N tries." Returns false only when shutdown was requested mid-backoff,
// in which case no barrier is dropped at all (StartSegment never runs) -- harmless, since nothing
// was ever appended after the cut it would have marked.
bool PipelineSupervisor::RebuildWithBackoff(int attempt, int& backoff_index) {
    // Each failed attempt is a WARN; recording that stays down this long is footage the user loses,
    // so it is reported once as an ERROR (ShownOutage).
    const auto     down_since   = std::chrono::steady_clock::now();  // the display wait's clock
    constexpr auto kDisplayWaitReport    = std::chrono::seconds(60);
    bool           reported_display_wait = false;
    constexpr auto kDisplayWaitBuild       = std::chrono::seconds(30);
    auto           last_display_wait_build = down_since;
    auto down_seconds = [&] {
        return static_cast<long long>(
            std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - down_since).count());
    };
    struct ClearWaiting {
        PipelineSupervisor& self;
        ~ClearWaiting() { self.SetWait(TargetWait::None); }
    } clear_waiting{*this};
    for (;;) {
        // A wait is polled, not backed off (see last_build_wait_), and quietly: BuildGeneration
        // logged it once.
        const TargetWait wait               = last_build_wait_;
        const bool       polling_for_target = wait != TargetWait::None;
        // The hang gate keeps its own schedule (PassHangGate): poll it each second, don't back off.
        const bool       gated              = last_build_gated_;
        const bool       polling            = polling_for_target || gated;
        // Waiting for a window that isn't open is the user's choice of target, and waiting for a
        // display is nothing to record yet: neither is a failure.
        // Nor is the wait for an engine restart (the engine finishing its saves before it exits).
        // A display that goes dark only pauses an outage (SetWait): a hung GPU can take it along.
        if (restarting_ || (polling_for_target && wait != TargetWait::NoDisplay)) EndOutage();
        SetWait(wait);
        if (!polling_for_target && !restarting_) BeginOutage(/*gpu=*/gated);
        if (const auto outage = ShownOutage(); outage && !polling_for_target && !outage_reported_) {
            const long long seconds = static_cast<long long>(outage->Seconds());
            // Can come before the first retry: closing an encoder on a hung GPU can take that long.
            Log::Error("pipeline  recording has been down %llds -- still trying to rebuild", seconds);
            outage_reported_ = true;
            // The fault that began this outage, if one did (not a window switch or a reconfigure).
            const FaultInfo& cause = outage_fault_;
            // Grouped by what started it: "down:device_removed" and an AMF timeout's outage are
            // different issues.
            const bool encoder_fault = !cause.code.empty() && !cause.capture;
            const EncoderBackend backend = cause.code.empty() ? CurrentEncodeAdapter().backend : cause.backend;
            crash_upload::ReportError(encoder_fault ? crash_upload::ErrorKind::Encoder : crash_upload::ErrorKind::Capture,
                                      cause.code.empty() ? std::string("rebuilds_failing") : "down:" + cause.code,
                                      BackendName(backend), "recording down, rebuilds failing",
                                      std::nullopt,
                                      {{"down_seconds", std::to_string(seconds)},
                                       {"hang_gated", gated ? "1" : "0"},
                                       {"hang_probes_failed", std::to_string(hang_gate_.FailedProbes())}});
        }
        // A display wait is told apart from a fault by DXGI showing no output for the monitor. If
        // Windows has active display paths all the while, that guess may be wrong (a display DXGI
        // doesn't list): report it once so it can't hide forever.
        if (wait == TargetWait::NoDisplay && !reported_display_wait &&
            std::chrono::steady_clock::now() - down_since >= kDisplayWaitReport) {
            if (const int paths = supervisor_system::DisplayPaths(); paths > 0) {
                reported_display_wait = true;
                Log::Error("pipeline  no capturable display for %llds though %d display paths are active -- still waiting",
                           down_seconds(), paths);
                crash_upload::ReportError(crash_upload::ErrorKind::Capture, "display_wait",
                                          BackendName(CurrentEncodeAdapter().backend),
                                          "no capturable display while displays are active", std::nullopt,
                                          {{"down_seconds", std::to_string(down_seconds())},
                                           {"active_paths", std::to_string(paths)}});
            }
        }
        const int  backoff_sec        = polling ? 1 : kBackoffSeconds[backoff_index];
        if (!polling) Log::Info("pipeline rebuild attempt=%d backing off %ds", attempt, backoff_sec);
        // Slept in 1s chunks (not one this_thread::sleep_for(backoff_sec)) so a pending
        // RequestReconfigure -- waiting on reconfig_mutex_, which this loop holds via WatchdogLoop's
        // reconfig_lock for its entire duration -- is noticed within ~1s instead of blocking behind
        // up to the full 30s-capped backoff. See reconfig_requested_'s declaration.
        for (int slept = 0; slept < backoff_sec; ++slept) {
            std::this_thread::sleep_for(std::chrono::seconds(1));
            if (!running_.load(std::memory_order_acquire) ||
                reconfig_requested_.load(std::memory_order_acquire) ||
                !armed_.load(std::memory_order_acquire)) {
                break;
            }
        }
        if (!polling && backoff_index + 1 < kBackoffSteps) ++backoff_index;

        if (!running_.load(std::memory_order_acquire)) {
            rebuilding_.store(false, std::memory_order_release);
            return false;
        }
        if (!armed_.load(std::memory_order_acquire)) {
            // Disarmed mid-retry (BufferController: the One window program stayed closed, the game
            // is gone, or the switch went off). Stop chasing the target; the watchdog's disarmed
            // branch takes over, so the ring can be released and the audio hub can sleep. The cut
            // stays latched in pending_barrier_qpc_ for the next arm, and is now a stop like any
            // other disarm: saves don't reach past it.
            pending_barrier_kind_ = BarrierKind::kHard;
            rebuilding_.store(false, std::memory_order_release);
            return false;
        }
        if (reconfig_requested_.load(std::memory_order_acquire)) {
            // Abandon this attempt -- a fresh RequestReconfigure call supersedes whatever target
            // this retry loop was still chasing (e.g. a closed window) and is waiting on
            // reconfig_mutex_ right now. The generation is already torn down at every call site
            // that reaches here, so there is nothing to clean up before backing off.
            rebuilding_.store(false, std::memory_order_release);
            return false;
        }

        if (restarting_) continue;  // the engine is exiting for its own restart: until Stop, build nothing

        // Waiting: look before building, so a target that stays closed or minimized costs one
        // window snapshot a second, and a display that stays dark one walk of DXGI's outputs, not
        // an adapter resolve.
        // The display probe is a guess about WGC's answer, so a full build still runs every
        // kDisplayWaitBuild: a wrong guess costs a delay, never the session.
        if (wait == TargetWait::NoDisplay) {
            const auto now = std::chrono::steady_clock::now();
            if (!(display_probe_ ? display_probe_() : supervisor_system::DisplayShows(EffectiveTarget().monitor_device)) &&
                now - last_display_wait_build < kDisplayWaitBuild)
                continue;
            last_display_wait_build = now;
        } else if (polling_for_target) {
            const std::vector<WindowCandidate> windows = SnapshotTargetWindows();
            const int pick = ChooseTargetWindow(EffectiveTarget().window, windows, 0);
            if (pick < 0 || windows[static_cast<size_t>(pick)].minimized) continue;
        }

        if (!TryBuild("pipeline rebuild")) continue;  // already logged; retry on the same backoff

        rebuild_count_.fetch_add(1, std::memory_order_release);
        rebuilding_.store(false, std::memory_order_release);
        Log::Info("pipeline rebuilt  attempt=%d  ring_barriers=%zu", attempt,
                  ring_ ? ring_->BarrierCount() : size_t{0});
        return true;
    }
}

CaptureTarget PipelineSupervisor::EffectiveTarget() const {
    CaptureTarget t = target_;
    if (t.mode == CaptureTarget::Mode::WindowWithFallback) {
        t.window.match.clear();  // capture.target_window is One window's, never the game's
        t.window.is_game = game_filter_ ? game_filter_() : [](const std::wstring&) { return false; };
        if (!game_fallback_.load(std::memory_order_acquire)) t.mode = CaptureTarget::Mode::Window;
    }
    return t;
}

uint64_t PipelineSupervisor::RecordedWindowId() const {
    std::lock_guard<std::mutex> lock(gen_mutex_);
    return capture_ ? capture_->TargetWindowId() : 0;
}

bool PipelineSupervisor::MaybeSwitchWindow(ICaptureSource& capture, int& backoff_index) {
    const auto now = std::chrono::steady_clock::now();
    if (now < next_window_check_) return false;
    next_window_check_ = now + kWindowResolveInterval;

    const uint64_t                     current = capture.TargetWindowId();
    const std::vector<WindowCandidate> windows = SnapshotTargetWindows();
    const int      pick = ChooseTargetWindow(EffectiveTarget().window, windows, current);
    // Recording the display (the game target's fallback), a minimized match isn't worth switching
    // to: Capture::Open would decline it and record the display again, a barrier for nothing.
    const bool     skip = pick >= 0 && current == 0 && windows[static_cast<size_t>(pick)].minimized;
    const uint64_t want = pick >= 0 && !skip ? windows[static_cast<size_t>(pick)].id : 0;

    // want == 0 with a window recorded that still exists: the target changed and it no longer
    // counts, so switch to the monitor fallback or to waiting.
    const auto ms = [](std::chrono::steady_clock::time_point t) {
        return std::chrono::duration_cast<std::chrono::milliseconds>(t.time_since_epoch()).count();
    };
    const bool current_exists = current != 0 && supervisor_system::WindowExists(current);
    if (StepWindowSwitch(window_switch_, want, current, current_exists, ms(now),
                         std::chrono::duration_cast<std::chrono::milliseconds>(kWindowSwitchSettle).count()) !=
        WindowSwitchAction::Switch) {
        return false;
    }

    if (pick >= 0) {
        const WindowCandidate& w = windows[static_cast<size_t>(pick)];
        Log::InfoW(L"capture target  switching window -> %ls  «%ls»", w.image_path.c_str(), w.title.c_str());
    } else {
        Log::Info("capture target  the recorded window no longer matches the target -- rebuilding");
    }
    rebuilding_.store(true, std::memory_order_release);
    TeardownGeneration();
    CutSegment(BarrierKind::kHard);
    target_.preferred_window = want;
    if (TryBuild("window switch")) {
        rebuild_count_.fetch_add(1, std::memory_order_release);
        rebuilding_.store(false, std::memory_order_release);
        return true;
    }
    const int attempt = static_cast<int>(rebuild_count_.load(std::memory_order_acquire)) + 1;
    RebuildWithBackoff(attempt, backoff_index);
    return true;
}

void PipelineSupervisor::WatchdogLoop() {
    Log::SetThreadName("watchdog");
    int backoff_index = 0;
    auto healthy_since = std::chrono::steady_clock::now();

    while (running_.load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(kWatchdogPollInterval);
        if (!running_.load(std::memory_order_acquire)) break;

        std::unique_lock<std::mutex> reconfig_lock(reconfig_mutex_, std::defer_lock);
        if (!reconfig_lock.try_lock()) {
            continue;
        }

        ICaptureSource* capture = nullptr;
        IVideoEncoder* encoder = nullptr;
        {
            std::lock_guard<std::mutex> lock(gen_mutex_);
            capture = capture_.get();
            encoder = encoder_.get();
        }

        const bool want_armed = armed_.load(std::memory_order_acquire);
        if (!want_armed) {
            EndOutage();
            if (capture || encoder) {
                // SetArmed(false) just landed with a live generation — tear it down and stay
                // down. This is deliberately not TeardownGeneration()'s caller elsewhere (fault,
                // resolution reopen): no backoff, no rebuild attempt follows, per SetArmed's own
                // comment on why the watchdog and not Stop()/Start() owns this transition.
                Log::Info("pipeline disarm  tearing down, buffer left intact, no rebuild until rearmed");
                rebuilding_.store(true, std::memory_order_release);
                TeardownGeneration();
                CutSegment(BarrierKind::kHard);
                rebuilding_.store(false, std::memory_order_release);
            }
            judged_pacer_ = nullptr;  // no encoder: no preset running, nothing overloaded
            preset_overloaded_.store(false, std::memory_order_relaxed);
            running_preset_.store(0, std::memory_order_relaxed);
            TellEncoderState();
            if (ring_ && ring_->ReleaseIfIdle(QpcNow())) {
                Log::Info("pipeline disarmed for a whole buffer length -- ring memory released");
                if (on_ring_released_) on_ring_released_();
            }
            continue;  // nothing else to watch while disarmed
        }
        if (!capture || !encoder) {
            // Armed but no generation exists — either the very first arm-on-demand (game mode
            // booted disarmed) or the far side of a disarm/rearm cycle. Build one on
            // the same capped backoff a fault rebuild uses; pending_barrier_qpc_ is
            // already latched from the disarm (or 0 for a first arm-on-demand), and StartSegment
            // drops it once this generation's SPS/PPS exist to attach to it.
            Log::Info("pipeline arm  building generation");
            rebuilding_.store(true, std::memory_order_release);
            if (!TryBuild("pipeline arm")) {
                const int attempt =
                    static_cast<int>(rebuild_count_.load(std::memory_order_acquire)) + 1;
                if (!RebuildWithBackoff(attempt, backoff_index)) {
                    // false means either shutdown (running_ false -- stop the thread) or a pending
                    // RequestReconfigure preempted the retry (running_ still true -- drop
                    // reconfig_lock via `continue` and let it through; it will build fresh).
                    if (!running_.load(std::memory_order_acquire)) return;
                    continue;
                }
            } else {
                rebuilding_.store(false, std::memory_order_release);
            }
            healthy_since = std::chrono::steady_clock::now();
            continue;
        }

        // Here, not in Append: that runs on the pacer's per-tick path.
        if (ring_) ring_->TrimCommitted();
        if (const bool capped = ring_ && ring_->CommitCapped(); capped != logged_commit_cap_) {
            if (capped)
                Log::Warn("ring  the system refused more memory -- buffer holds what %.0f MB fits until the ring is "
                          "released or rebuilt", static_cast<double>(ring_->CommittedBytes()) / (1024.0 * 1024.0));
            logged_commit_cap_ = capped;
        }
        if (ring_ && ring_->TakeStorageLost()) {
            Log::Error("ring  buffer.file_path isn't usable (its drive may be gone) -- the buffer is in RAM until "
                       "the next start or settings change");
            if (Telemetry::Enabled()) Telemetry::Event("ring_storage_lost", "");
            if (ring_storage_lost_cb_) ring_storage_lost_cb_();
        }
        if (pacer_) {  // assigned and detached only under reconfig_mutex_, held here
            LogPresetChange(*pacer_);
            JudgePreset(*pacer_);
        } else {
            judged_pacer_ = nullptr;  // a new pacer may reuse the address; its window starts fresh
            preset_overloaded_.store(false, std::memory_order_relaxed);
            running_preset_.store(0, std::memory_order_relaxed);
        }
        TellEncoderState();
        if (encoder != late_encoder_) late_encoder_ = encoder, late_logged_ = 0;
        // A rebuilt encoder can reuse the old one's address; its count starts lower, so resync quietly.
        if (const uint64_t late = encoder->LateFrames(); late < late_logged_) {
            late_logged_ = late;
        } else if (late > late_logged_) {
            Log::Warn("encoder late  %llu frame(s) needed more than one wait, longest %lld ms -- the GPU is busy",
                      static_cast<unsigned long long>(late), static_cast<long long>(encoder->LongestWaitMs()));
            if (Telemetry::Enabled())
                Telemetry::Event("encoder_late", "late=%llu longest_ms=%lld", static_cast<unsigned long long>(late),
                                 static_cast<long long>(encoder->LongestWaitMs()));
            late_logged_ = late;
        }

        const bool capture_ok = capture->IsHealthy();
        const bool encoder_ok = !encoder->Faulted();  // atomic read -- see encoder.h's contract
        if (capture_ok && encoder_ok) {
            // A resolution change is not a fault: the pipeline is healthy, it is just producing
            // frames at a size this generation's encoder cannot accept. Handled without
            // any backoff -- the user changed a display mode, there is nothing to wait for -- and
            // without tearing down the capture device, so the ring keeps every AU it already has.
            if (capture->SizeChanged()) {
                // A minimized window target is not a resolution change
                // to react to -- whatever (possibly degenerate) ContentSize WGC reports while
                // iconic isn't the size the user cares about, and reopening on it would cut a ring
                // barrier for no real content, same buffer-reset symptom as an unde-bounced resize.
                // Leave the generation alone; the real restored size, once real frames resume, goes
                // through the same debounce path below like any other change.
                if (capture->IsTargetMinimized()) continue;

                const uint32_t revision = capture->PendingRevision();
                const uint32_t nw = capture->PendingWidth();
                const uint32_t nh = capture->PendingHeight();
                if (nw != resize_debounce_w_ || nh != resize_debounce_h_ || revision != resize_debounce_revision_) {
                    // Pending size moved since the last poll -- still settling (e.g. mid-drag).
                    // Reset the debounce clock and wait rather than reopening on this intermediate
                    // size: each reopen cuts a ring segment barrier, and Ring::Pin() can't cross
                    // one, so reopening on every mid-resize frame was collapsing the replayable
                    // buffer to "since the last barrier" for the whole duration of a drag-resize.
                    resize_debounce_w_ = nw;
                    resize_debounce_h_ = nh;
                    resize_debounce_revision_ = revision;
                    resize_debounce_since_ = std::chrono::steady_clock::now();
                    continue;
                }
                if (std::chrono::steady_clock::now() - resize_debounce_since_ < kResizeSettleDelay) {
                    continue;  // same size as last poll, but not stable long enough yet
                }
                if (!capture->SizeChanged()) continue;  // withdrawn since the check above

                Log::Info("resolution change  %ux%u -> %ux%u  reopening encoder, ring preserved",
                          capture->Width(), capture->Height(), nw, nh);
                resize_debounce_w_ = 0;
                resize_debounce_h_ = 0;
                if (ReopenForResolution(nw, nh)) {
                    healthy_since = std::chrono::steady_clock::now();
                    continue;
                }
                // The reopen failed at the new size (pending_barrier_qpc_ is already latched, so
                // the rebuild below drops the same cut this one would have). Fall through to a
                // full teardown + backoff rebuild rather than leaving a generation half-built.
                Log::Warn("resolution reopen failed -- falling back to a full pipeline rebuild");
                rebuilding_.store(true, std::memory_order_release);
                TeardownGeneration();
                const int attempt =
                    static_cast<int>(rebuild_count_.load(std::memory_order_acquire)) + 1;
                if (!RebuildWithBackoff(attempt, backoff_index)) {
                    if (!running_.load(std::memory_order_acquire)) return;
                    continue;
                }
                healthy_since = std::chrono::steady_clock::now();
                continue;
            }
            // Withdrawn (PendingResize) or none: the same size coming back later settles from zero.
            resize_debounce_w_ = 0;
            resize_debounce_h_ = 0;
            // An encoder that can't change its preset live gets it now, the user's or Auto's: waiting
            // for some later reopen left a Save doing nothing and Auto stalled after one step.
            if (pacer_ && PresetWaitsForReopen(*pacer_)) {
                const int want = preset_.load(std::memory_order_relaxed);
                Log::Info("encoder preset  reopening the encoder at p%d", want);
                if (ReopenEncodeStage("preset reopen")) {
                    healthy_since = std::chrono::steady_clock::now();
                    continue;
                }
                Log::Warn("preset reopen failed -- falling back to a full pipeline rebuild");
                rebuilding_.store(true, std::memory_order_release);
                TeardownGeneration();
                const int attempt = static_cast<int>(rebuild_count_.load(std::memory_order_acquire)) + 1;
                if (!RebuildWithBackoff(attempt, backoff_index)) {
                    if (!running_.load(std::memory_order_acquire)) return;
                    continue;
                }
                healthy_since = std::chrono::steady_clock::now();
                continue;
            }
            if (target_.mode != CaptureTarget::Mode::Monitor && MaybeSwitchWindow(*capture, backoff_index)) {
                if (!running_.load(std::memory_order_acquire)) return;
                healthy_since = std::chrono::steady_clock::now();
                continue;
            }
            if (ShouldReturnToPickedAdapter()) {
                if (!ReturnToPickedAdapter(backoff_index)) {
                    if (!running_.load(std::memory_order_acquire)) return;
                    continue;
                }
                healthy_since = std::chrono::steady_clock::now();
                continue;
            }
            if (std::chrono::steady_clock::now() - healthy_since > kHealthyResetThreshold)
                backoff_index = 0;
            continue;
        }

        const int attempt = static_cast<int>(rebuild_count_.load(std::memory_order_acquire)) + 1;
        rebuilding_.store(true, std::memory_order_release);
        // Before the teardown: closing an encoder on a hung GPU can block for over a minute. A closed
        // capture item is no fault, though an outage follows it if the rebuilds keep failing.
        if (capture_ok || std::string_view(capture->HealthIssue()).find("capture item closed") == std::string_view::npos)
            BeginOutage(/*gpu=*/!capture_ok);

        // TeardownGeneration joins the pacer thread before reading `reason` from encoder.h's
        // FaultReason() -- the only point that read is safe (see its own comment).
        // Logged before the old generation is closed (on_fault): closing on a removed device has
        // crashed inside the driver, and the log must already say why it was being closed.
        FaultInfo fault;
        TeardownGeneration(&fault, [&](const FaultInfo& f) {
            // A monitor unplug or mode change closes the capture item: expected, and the rebuild
            // below recovers it. Anything else is a fault the rebuild recovers from (WARN); if it
            // doesn't, RebuildWithBackoff reports the outage as an ERROR.
            if (f.code == "item_closed") {
                Log::Info("pipeline  capture closed (%s), rebuilding  attempt=%d", f.reason.c_str(), attempt);
                return;
            }
            BeginOutage(/*gpu=*/f.capture || FaultIsGpu(f.code));
            Log::Warn("pipeline fault  reason=\"%s\"  attempt=%d, rebuilding", f.reason.c_str(), attempt);
            // What the encoder did just before: the pacer is joined, its ticks are all in.
            Log::Warn("%s", flight_.Summary(2.0).c_str());
        });
        if (fault.code != "item_closed") {
            fault_count_.fetch_add(1, std::memory_order_relaxed);
            const uint32_t today = UtcDay();
            if (today != fault_day_) {
                fault_day_ = today;
                faults_today_.clear();
            }
            const int times = ++faults_today_[fault.code];
            if (times == kRecurringFaultReport) {
                crash_upload::ReportError(fault.capture ? crash_upload::ErrorKind::Capture : crash_upload::ErrorKind::Encoder,
                                          fault.code, BackendName(fault.backend),
                                          "pipeline fault keeps recurring", std::nullopt,
                                          {{"faults_today", std::to_string(times)}});
            }
            outage_fault_ = fault;  // RebuildWithBackoff names it if the rebuild doesn't recover
        }

        // Latch the cut here, with the pacer joined and nothing able to append; StartSegment drops
        // it on the far side, once the new generation's SPS/PPS exist to attach to it (rather than
        // dropping a bare, params-less barrier at this point). Latched once
        // per fault, not once per retry: a barrier just marks "don't read past here," and retrying
        // BuildGeneration() does not create a second cut to mark. A closed capture item is no fault:
        // the window closed or the display changed.
        CutSegment(fault.code == "item_closed" ? BarrierKind::kHard : BarrierKind::kInterruption);

        if (!RebuildWithBackoff(attempt, backoff_index)) {
            if (!running_.load(std::memory_order_acquire)) return;
            continue;
        }
        healthy_since = std::chrono::steady_clock::now();
    }
}

bool PipelineSupervisor::RequestReconfigure(const SupervisorReconfigParams& req, bool* refused) {
    // Every accepted tier stores the preset: the running pacer applies it, or the next Open does
    // (Pacer::SetPresetSource). Quiet: the constructor already warned about a hand-edited value.
    const int preset = PresetIndex(req.encoder_opts.preset) ? PresetIndex(req.encoder_opts.preset) : kAutoStartPreset;
    // Auto staying Auto keeps the preset it learned; any other change takes the request's.
    const bool keep_learned = req.encoder_opts.preset_auto && preset_auto_.load(std::memory_order_relaxed);
    if (req.tier == ApplyTier::Free) {
        if (!keep_learned) preset_.store(preset, std::memory_order_relaxed);
        preset_auto_.store(req.encoder_opts.preset_auto, std::memory_order_relaxed);
        capture_cursor_ = req.capture_cursor;
        std::lock_guard<std::mutex> lock(gen_mutex_);
        if (capture_) {
            capture_->SetCursorCaptureEnabled(capture_cursor_);
        }
        return true;
    }

    uint64_t my_realloc_seq = 0;
    if (req.tier == ApplyTier::Realloc) {
        if (ring_ && ring_->IsPinned()) {
            Log::Warn("pipeline reconfigure: Ring is currently pinned, refusing realloc");
            if (refused) *refused = true;
            return false;
        }
        my_realloc_seq = realloc_seq_.fetch_add(1, std::memory_order_acq_rel) + 1;
    }
    if (!keep_learned) preset_.store(preset, std::memory_order_relaxed);
    preset_auto_.store(req.encoder_opts.preset_auto, std::memory_order_relaxed);

    // Tell RebuildWithBackoff (running on the watchdog thread, possibly holding reconfig_mutex_ for
    // up to its full 30s-capped backoff sleep while it retries a now-stale target) to abandon that
    // attempt instead of making this call block behind it. Cleared on every return path below so a
    // genuine future fault still gets its normal backoff.
    reconfig_requested_.store(true, std::memory_order_release);
    probe_interrupt_.Set();  // and a running test encode (PassHangGate), up to ~17 s otherwise
    struct ReconfigRequestedGuard {
        std::atomic<bool>& flag;
        ~ReconfigRequestedGuard() { flag.store(false, std::memory_order_release); }
    } reconfig_requested_guard{reconfig_requested_};

    std::unique_lock<std::mutex> lock(reconfig_mutex_);

    if (req.tier == ApplyTier::Realloc && realloc_seq_.load(std::memory_order_acquire) != my_realloc_seq) {
        // A fresher Realloc request has already been queued behind this one -- e.g. the user
        // dragged the buffer.seconds slider through several values -- so this call's ring reinit
        // would only be immediately discarded once the fresher call runs. Skip it; the fresher
        // call is the one that actually reallocates.
        Log::Info("pipeline reconfigure: superseded by a newer realloc request, skipping");
        return true;
    }

    rebuilding_.store(true, std::memory_order_release);

    TeardownGeneration();

    if (req.tier == ApplyTier::Realloc) {
        if (ring_ && req.ring_capacity > 0) {
            // Threaded through the request rather than left sticky on Ring,
            // so both directions of a live buffer.storage change (ram->file and file->ram) do the
            // right thing instead of one direction silently no-oping — see reconfig.cpp, which
            // populates these two fields from the live Config on every Realloc-tier request, not
            // just ones that actually touch buffer.storage/buffer.file_path.
            if (req.ring_file_backed) {
                ring_->Init(req.ring_capacity, req.ring_overshoot, req.ring_file_path);
            } else {
                ring_->Init(req.ring_capacity, req.ring_overshoot);
            }
        }
        pending_barrier_qpc_ = 0;
    } else {
        CutSegment(BarrierKind::kHard);
    }

    fps_ = req.fps;
    bitrate_kbps_ = req.bitrate_kbps;
    keyframe_sec_ = req.keyframe_sec;
    encoder_opts_ = req.encoder_opts;
    capture_cursor_ = req.capture_cursor;
    // Only mode/window.match come from a live patch — target_.monitor_device is
    // deliberately left untouched. This supervisor's own monitor never changes at runtime (only
    // capture.monitors' pipeline *count* can, and that's a Rebuild-the-whole-vector-of-pipelines
    // change wmain does, not something RequestReconfigure's single-supervisor scope reaches); if
    // this branch also overwrote monitor_device from a request that left it at its CaptureTarget{}
    // default ("primary"), every unrelated Realloc/Rebuild reconfigure (e.g. buffer.seconds alone)
    // would silently reset a non-primary monitor target back to primary.
    target_.mode         = CaptureTarget::ParseMode(req.capture_target_mode);
    target_.window.match = WideFromUtf8(req.capture_target_window);
    capture_resolution_  = req.capture_resolution;

    const bool built = !armed_.load(std::memory_order_acquire) || TryBuild("pipeline reconfigure");

    rebuild_count_.fetch_add(1, std::memory_order_relaxed);
    rebuilding_.store(false, std::memory_order_release);
    return built;
}

}  // namespace ombra
