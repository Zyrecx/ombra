#include "ombra/clip.h"

#include "ombra/crash_upload.h"
#include "ombra/log.h"
#include "ombra/mux.h"
#include "ombra/recording.h"
#include "ombra/telemetry.h"
#include "ombra/util.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <thread>
#include <utility>

namespace ombra {

namespace {

// How long a live clip sleeps when it has written everything there is: a few frames at 60 fps,
// so the disk keeps pace without a wakeup per frame.
constexpr DWORD kClipPollMs = 50;

int64_t SecondsToQpc(double seconds, int64_t freq) {
    return static_cast<int64_t>(std::llround(seconds * static_cast<double>(freq)));
}

// The whole action's outcome, the same rule as SaveReplay's: any failed or busy monitor fails it.
SaveOutcome FoldOutcome(const std::vector<ReplaySaveResult>& monitors) {
    bool saved = false, incomplete = false;
    for (const auto& m : monitors) {
        saved |= m.outcome == SaveOutcome::kSaved;
        incomplete |= m.outcome == SaveOutcome::kFailed || m.outcome == SaveOutcome::kBusy;
    }
    return incomplete ? SaveOutcome::kFailed : saved ? SaveOutcome::kSaved : SaveOutcome::kNothingNew;
}

}  // namespace

const char* ClipEndName(ClipEnd end) {
    switch (end) {
        case ClipEnd::kReached:      return "reached";
        case ClipEnd::kSegmentEnded: return "segment_ended";
        case ClipEnd::kClosing:      return "closing";
        case ClipEnd::kStalled:      return "stalled";
        case ClipEnd::kStopped:      return "stopped";
        case ClipEnd::kBroken:       return "broken";
    }
    return "stopped";
}

std::shared_ptr<ClipSession> ClipSession::Open(SaveContext* ctx, const ClipRequest& request,
                                               const std::wstring* group_folder_name, SaveOutcome* why) {
    const auto refuse = [why](SaveOutcome outcome) {
        if (why) *why = outcome;
        return std::shared_ptr<ClipSession>{};
    };
    std::shared_ptr<ClipSession> s(new ClipSession());
    s->ctx_      = ctx;
    s->qpc_freq_ = QpcFrequency();
    {
        // Listed before the pin is taken, so a reallocation either sees this clip and refuses, or
        // has already blocked it here.
        std::lock_guard<std::mutex> lock(ctx->clip_mutex);
        if (ctx->clips_blocked) return refuse(SaveOutcome::kBusy);
        // Instant Replay off: what capture takes now is a recording's. Checked here, as switching
        // off sets it before it stops the clips listed, so none slips in between.
        if (ctx->replay_off_qpc.load(std::memory_order_acquire)) return refuse(SaveOutcome::kNothingNew);
        ctx->open_clips.push_back(s.get());
        s->listed_ = true;
    }

    const double before = std::clamp(request.before_seconds, 0.0, ctx->buffer_seconds);
    const double after  = std::clamp(request.after_seconds, 0.0, kClipMaxAfterSeconds);
    s->marker_app_ = request.marker_app;
    s->app_        = request.app;
    s->title_      = request.title;
    s->id_         = request.id;
    s->from_saved_run_ = request.from_saved_run;
    s->event_qpc_ = request.event_qpc;
    s->until_     = request.event_qpc + SecondsToQpc(after, s->qpc_freq_);
    s->hold_ = s->was_held_ = request.hold;
    // Nothing before Instant Replay's floor (ApplyReplayReach): from the first keyframe after it.
    const int64_t from = request.event_qpc - SecondsToQpc(before, s->qpc_freq_);
    const int64_t replay_floor = ctx->replay_floor_qpc.load(std::memory_order_acquire);
    s->pin_ = replay_floor > from ? ctx->ring->Pin(replay_floor, s->until_, TruncateFloor::kIgnore)
                                  : ctx->ring->PinCovering(from, s->until_, TruncateFloor::kIgnore);
    if (s->pin_.empty()) return refuse(SaveOutcome::kNothingNew);
    // Recording is down and what's held ends before the clip begins: PinCovering's last keyframe,
    // however old. Live, that keyframe is the clip's opening, its next frame on the way.
    if (s->pin_.back().qpc < from && ctx->supervisor && ctx->supervisor->CurrentOutage())
        return refuse(SaveOutcome::kNothingNew);
    // Held from the pin on, before the disk checks: a marker added meanwhile mustn't prune ours.
    s->first_qpc_ = s->pin_.front().qpc;
    if (ctx->markers) s->marker_hold_ = ctx->markers->HoldFrom(s->first_qpc_);

    s->segment_ = s->pin_.Params();
    if (!s->segment_) {
        if (!ctx->supervisor) return refuse(SaveOutcome::kFailed);
        auto live = ctx->supervisor->CurrentParams();
        auto fallback = std::make_shared<SegmentParams>();
        fallback->codec_header = std::move(live.codec_header);
        fallback->codec        = live.codec;
        fallback->width        = live.width;
        fallback->height       = live.height;
        s->segment_ = fallback;
    }
    s->fps_ = s->segment_->fps ? s->segment_->fps : ctx->fps.load();

    // The clip's size, from the footage already pinned when it spans long enough to say, never under
    // the configured bitrate: a quiet scene before the event mustn't promise room for a busy one.
    uint64_t pinned_bytes = 0;
    for (const AuDescriptor& d : s->pin_) pinned_bytes += d.length;
    const double span = static_cast<double>(s->pin_.back().qpc - s->pin_.front().qpc) / s->qpc_freq_;
    double rate = ctx->bitrate_kbps.load() * 1000.0 / 8.0;
    if (span >= 1.0) rate = (std::max)(rate, static_cast<double>(pinned_bytes) / span);
    s->bytes_per_second_ = rate;
    const double seconds = static_cast<double>(s->until_ - s->pin_.front().qpc) / s->qpc_freq_;
    const uint64_t estimate = (std::max)(pinned_bytes, static_cast<uint64_t>(rate * seconds));
    s->dest_ = PickClipPath(ctx, request.event_qpc, group_folder_name, request.title, ClipRoomNeeded(estimate), "clip");
    if (s->dest_.path.empty()) {
        ReportNoRoom(s->dest_, "clip_no_room", "clip folder can't take the clip");
        return refuse(SaveOutcome::kFailed);
    }

    s->queue_       = s->pin_.Aus();
    s->clock_.emplace(s->qpc_freq_, s->fps_);
    s->newest_qpc_  = s->queue_.back().qpc;
    s->first_index_ = s->queue_.front().index;
    s->written_qpc_.store(s->queue_.front().qpc, std::memory_order_relaxed);
    if (ctx->audio) s->audio_ = ctx->audio->BeginClip(s->queue_.front().qpc);
    return s;
}

ClipSession::~ClipSession() { Close(); }

void ClipSession::Close() {
    if (!listed_) return;
    std::lock_guard<std::mutex> lock(ctx_->clip_mutex);
    auto& open = ctx_->open_clips;
    open.erase(std::remove(open.begin(), open.end(), this), open.end());
    listed_ = false;
}

int64_t ClipSession::CapQpc(bool hold) const {
    return event_qpc_ + SecondsToQpc(hold ? kClipMaxHoldSeconds : kClipMaxAfterSeconds, qpc_freq_);
}

bool ClipSession::Extend(int64_t until_qpc, bool from_saved_run, bool hold) {
    ClipSession* self = this;
    return ExtendAll(&self, 1, until_qpc, from_saved_run, hold);
}

bool ClipSession::ExtendAll(ClipSession* const* sessions, size_t count, int64_t until_qpc,
                            bool from_saved_run, bool hold) {
    // The disk first, outside the locks: the clips keep writing while it's asked. Room for what each
    // clip hasn't written yet up to the new end, its index and audio included.
    for (size_t i = 0; i < count; ++i) {
        ClipSession& s = *sessions[i];
        {
            std::lock_guard<std::mutex> lock(s.mutex_);
            if (until_qpc > s.CapQpc(hold || s.was_held_)) return false;
            if (s.ended_ || s.stop_) return false;  // no disk probe for a clip that's done
        }
        const int64_t unwritten =
            (std::max)(int64_t{0}, until_qpc - s.written_qpc_.load(std::memory_order_relaxed));
        const auto bytes = static_cast<uint64_t>(s.bytes_per_second_ * static_cast<double>(unwritten) / s.qpc_freq_);
        if (!FolderTakesFile(s.dest_.path, ClipRoomNeeded(bytes))) {
            Log::Warn("clip: \"%ls\" has no room to run longer; not extended", s.dest_.path.c_str());
            return false;
        }
    }
    // Every clip's lock at once (no other path holds two), so none ends between the check and the
    // change: all of them run longer, or none does.
    std::vector<std::unique_lock<std::mutex>> locks;
    locks.reserve(count);
    for (size_t i = 0; i < count; ++i) locks.emplace_back(sessions[i]->mutex_);
    for (size_t i = 0; i < count; ++i)
        if (sessions[i]->ended_ || sessions[i]->stop_) return false;
    for (size_t i = 0; i < count; ++i) {
        sessions[i]->until_ = (std::max)(sessions[i]->until_, until_qpc);
        sessions[i]->from_saved_run_ &= from_saved_run;
        if (hold) sessions[i]->hold_ = sessions[i]->was_held_ = true;
    }
    return true;
}

void ClipSession::Release() {
    std::lock_guard<std::mutex> lock(mutex_);
    hold_ = false;
}

bool ClipSession::PastEnd(bool release) {
    std::lock_guard<std::mutex> lock(mutex_);
    const bool past = ended_ || (!past_.empty() && past_.back().qpc >= until_);
    if (past && release) hold_ = false;
    return past;
}

bool ClipSession::DiskNearlyFull() const {
    const std::wstring folder = dest_.path.substr(0, dest_.path.find_last_of(L"\\/") + 1);
    ULARGE_INTEGER     free_now{};
    return GetDiskFreeSpaceExW(folder.empty() ? L"." : folder.c_str(), &free_now, nullptr, nullptr) &&
           free_now.QuadPart < ClipRoomNeeded(static_cast<uint64_t>(bytes_per_second_ * 5));
}

void ClipSession::Stop() {
    std::lock_guard<std::mutex> lock(mutex_);
    stop_ = true;
}

ClipSession::Pull ClipSession::EndLocked(ClipEnd why) {
    ended_ = true;
    // Everything asked for is written and a hold ran on: cut back to the end, whatever ended it.
    const auto past = std::find_if(past_.begin(), past_.end(), [&](const Past& p) { return p.qpc >= until_; });
    if (past != past_.end()) {
        end_tick_ = past->tick;
        broken_   = false;
        why       = ClipEnd::kReached;
    }
    end_ = why;
    // A clip that reached its end runs to it; one cut short ends one frame past its last.
    end_qpc_ = why == ClipEnd::kReached ? until_ : (written_ ? written_->qpc : first_qpc_) + qpc_freq_ / fps_;
    return why == ClipEnd::kBroken ? Pull::kFail : Pull::kEnd;
}

ClipSession::Pull ClipSession::Step(int64_t now, MuxVideoSample& sample, std::vector<uint8_t>& bytes) {
    if (next_ < queue_.size()) {
        // Followed for a hold that has ended since: nothing past the end is the clip's any more.
        std::lock_guard<std::mutex> lock(mutex_);
        if (replaced_) return Pull::kFail;
        if (!hold_ && queue_[next_].qpc >= until_) return EndLocked(ClipEnd::kReached);
    } else {
        // Held across Follow and the decision, so an Extend lands either before (and counts) or
        // after (and is refused).
        std::lock_guard<std::mutex> lock(mutex_);
        if (replaced_) return Pull::kFail;
        if (stop_) return EndLocked(ClipEnd::kStopped);
        if (!hold_ && written_ && written_->qpc >= until_) return EndLocked(ClipEnd::kReached);
        const TailState state = pin_.Follow(hold_ ? (std::max)(until_, CapQpc(true)) : until_, queue_);
        next_ = 0;
        if (queue_.empty()) {
            switch (state) {
                case TailState::kOpen:
                    if (now - newest_qpc_ < SecondsToQpc(kClipStallSeconds, qpc_freq_)) return Pull::kWait;
                    return EndLocked(ClipEnd::kStalled);
                case TailState::kReached:      return EndLocked(ClipEnd::kReached);
                case TailState::kSegmentEnded: return EndLocked(ClipEnd::kSegmentEnded);
                case TailState::kClosing:      return EndLocked(ClipEnd::kClosing);
                case TailState::kBroken:
                    broken_ = true;
                    return EndLocked(ClipEnd::kBroken);
            }
        }
        newest_qpc_ = queue_.back().qpc;
    }

    const AuDescriptor d = queue_[next_++];
    if (written_) pin_.ReleaseThrough(*written_);
    if (!pin_.ReadInto(d, bytes)) {
        std::lock_guard<std::mutex> lock(mutex_);
        broken_ = true;
        return EndLocked(ClipEnd::kBroken);
    }
    sample   = {d.is_keyframe, d.index};
    clock_->Add(d.qpc, d.index);
    written_ = d;
    written_qpc_.store(d.qpc, std::memory_order_relaxed);
    bool past_end = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        past_end = d.qpc >= until_;
        if (past_end) past_.push_back({d.qpc, d.index});
    }
    if (now - last_drain_ >= SecondsToQpc(kClipDrainSeconds, qpc_freq_)) {
        if (audio_) ctx_->audio->DrainClip(*audio_, d.qpc);
        // A hold mustn't fill the disk with footage nobody asked for.
        if (past_end && DiskNearlyFull()) {
            Log::Warn("clip: \"%ls\" is no longer held, the disk is nearly full", dest_.path.c_str());
            Release();
        }
        last_drain_ = now;
    }
    return Pull::kSample;
}

bool ClipSession::OpenFile() {
    std::vector<MuxAudioTrack> formats;
    if (audio_) {
        for (const auto& p : audio_->parts) {
            MuxAudioTrack format = p.track;
            format.frames.clear();
            formats.push_back(std::move(format));
        }
    }
    record_.Begin(ctx_->open_records_dir, dest_.path, app_, marker_app_, id_, NarrowUtf8(ctx_->monitor_label),
                  NarrowUtf8(title_), /*clip=*/true);
    if (!writer_.Open(dest_.path, segment_->codec_header, segment_->width, segment_->height, fps_, segment_->codec,
                      {segment_->picture_width, segment_->picture_height}, formats)) {
        record_.End();
        return false;
    }
    record_.Opened();
    return true;
}

void ClipSession::TakeAudio() {
    if (!audio_) return;
    for (size_t i = 0; i < audio_->parts.size(); ++i) {
        auto& p = audio_->parts[i];
        for (const MuxAudioFrame& frame : p.track.frames) writer_.AddAudio(i, frame);  // fails as AddVideo then does
        p.taken += p.track.frames.size();
        p.track.frames.clear();
    }
}

void ClipSession::KeepRecordMarkers() {
    if (!ctx_->markers || !record_.Active()) return;
    const uint64_t durable = writer_.DurableTicks();
    if (durable == durable_ticks_) return;  // no fragment synced since the last look
    durable_ticks_ = durable;
    const int64_t end_qpc = first_qpc_ + static_cast<int64_t>(durable) * qpc_freq_ / fps_;
    record_.SetMarkers(MarkersForFile(ctx_->markers->ForFile(first_qpc_, end_qpc, marker_app_), *clock_));
}

bool ClipSession::FinishFile(Pull pull) {
    if (!open_) return false;
    if (pull == Pull::kFail) {  // replaced, or footage missing from its middle: no file
        writer_.Discard();
        record_.End();
        return false;
    }
    Mp4FragmentedWriter::Cut cut;
    cut.end_tick = end_tick_;
    if (audio_) {
        cut.audio_frames = ctx_->audio->SettleClip(*audio_, end_qpc_);
        TakeAudio();
        audio_.reset();
    }
    pin_.Unpin();  // the last AU is written: finishing the file must not hold back eviction
    MuxMarkers markers;
    if (ctx_->markers) markers = MarkersForFile(ctx_->markers->ForFile(first_qpc_, end_qpc_, marker_app_), *clock_);
    marker_hold_.Reset();
    if (writer_.Finish(1, markers, cut)) {
        record_.End();
        return true;
    }
    if (writer_.HasFile())
        record_.SetMarkers(markers);  // the next engine start makes it plain from its fragments
    else
        record_.End();  // not a frame reached the disk
    return false;
}

ClipSession::Result ClipSession::Run(const std::function<int64_t()>& now, const std::function<void()>& wait) {
    ComInit com;  // the AAC encoder SettleClip may open
    const auto started = std::chrono::steady_clock::now();
    Result result;
    result.path      = dest_.path;
    result.fell_back = dest_.fell_back;
    result.last_resort = dest_.last_resort;
    last_drain_      = now();

    MuxVideoSample       sample;
    std::vector<uint8_t> bytes;
    Pull                 pull = Pull::kWait;
    for (;;) {
        pull = Step(now(), sample, bytes);
        if (pull == Pull::kWait) {
            wait();
            continue;
        }
        if (pull != Pull::kSample) break;
        if (!open_ && !(open_ = OpenFile())) break;
        if (!writer_.AddVideo(sample, bytes)) {
            // A hold's footage past the end may be all that didn't fit: EndLocked finds the end.
            std::lock_guard<std::mutex> lock(mutex_);
            pull = EndLocked(ClipEnd::kStopped);
            break;
        }
        TakeAudio();
        KeepRecordMarkers();
    }
    const bool ok = FinishFile(pull);
    pin_.Unpin();
    audio_.reset();
    marker_hold_.Reset();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        ended_     = true;  // a file that couldn't be made never reached EndLocked
        result.end = broken_ ? ClipEnd::kBroken : end_;
        result.from_saved_run = from_saved_run_;
        result.named    = dest_.reservation.use_count() > 0;  // a null pointer, held for its deleter
        result.replaced = replaced_;
    }
    if (result.replaced) {
        if (writer_.HasFile()) DeleteFileW(dest_.path.c_str());  // finished, or its write failed, just then
        record_.End();
        return result;
    }

    const uint64_t ticks = !written_ ? 0 : (std::min)(written_->index + 1, end_tick_) - first_index_;
    if (ok && ticks < static_cast<uint64_t>(std::ceil(kMinClipSeconds * fps_))) {
        DeleteFileW(dest_.path.c_str());
        result.outcome = SaveOutcome::kNothingNew;
    } else {
        result.outcome = ok ? SaveOutcome::kSaved : SaveOutcome::kFailed;
        if (ok) result.seconds = static_cast<double>(ticks) / fps_;
    }
    if (!ok) {
        Log::Error("clip: \"%ls\" not written (%s)", dest_.path.c_str(),
                   broken_             ? "the disk fell behind the encoder by more than the ring's headroom"
                   : record_.Active() ? "couldn't finish the file; the next engine start makes what's on the disk plain"
                                      : "couldn't write the file");
        crash_upload::ReportError(crash_upload::ErrorKind::Save, broken_ ? "clip_footage_evicted" : "clip_write_failed",
                                  "", broken_ ? "footage gone before the clip was written" : "couldn't write the clip");
    }
    if (Telemetry::Enabled()) {
        WIN32_FILE_ATTRIBUTE_DATA info{};
        const bool have_size = result.outcome == SaveOutcome::kSaved &&
                               GetFileAttributesExW(dest_.path.c_str(), GetFileExInfoStandard, &info);
        const double output_mb = have_size
            ? static_cast<double>((static_cast<uint64_t>(info.nFileSizeHigh) << 32) | info.nFileSizeLow) /
                  (1024.0 * 1024.0)
            : -1.0;
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - started).count();
        Telemetry::Event("clip", "outcome=%s end=%s duration_ms=%lld output_mb=%.2f clip_s=%.1f monitor=%s "
                                 "codec=%s fell_back=%d path=%s",
                         SaveOutcomeName(result.outcome), ClipEndName(result.end), static_cast<long long>(ms),
                         output_mb, result.seconds, NarrowUtf8(ctx_->monitor_label).c_str(),
                         VideoCodecName(segment_->codec), result.fell_back ? 1 : 0,
                         NarrowUtf8(dest_.path).c_str());
    }
    return result;
}

std::wstring GroupFolderName(const std::vector<SaveContext*>& contexts, int64_t at_qpc, const std::wstring& title) {
    if (contexts.size() < 2) return {};
    const auto* controller = contexts.front()->controller;
    const std::tm at = LocalTimeAtQpc(at_qpc);  // as a single monitor's file is named
    std::wstring folder = FormatFilename("{game} {date} {time}", controller ? controller->CurrentGameFolder() : L"", L"", &at);
    const std::wstring titled = ClipTitleForName(title);
    if (!titled.empty()) folder += L" - " + titled;
    return SanitizeFileName(folder);
}

// One request on every monitor, from its start to its one result.
struct ClipGroup::Operation {
    std::vector<SaveContext*>       contexts;
    std::promise<ReplaySaveResults> promise;
    ReplaySaveResults               result{SaveOutcome::kNothingNew, {}, {}};
    std::atomic<size_t>             remaining{0};
    SaveFeedback                    feedback;
    std::atomic<bool>               from_saved_run{true};  // every clip was only such runs'
    std::atomic<bool>               named{true};           // every file by the template
    int64_t                         at_qpc = 0;  // the first event's
    std::string                     app;
    uint64_t                        id = 0;
    std::wstring                    folder;      // the monitors' shared one; empty for one monitor
    std::wstring                    first_title;  // the one the names were made with
    std::mutex                      title_mutex;  // held across ExtendAll: a title joins with its request
    std::wstring                    title;

    void Finish() {
        result.outcome = FoldOutcome(result.monitors);
        NoteOutage(result, contexts);
        result.displays_down = SomeDisplaysDown(contexts);  // at its end: it took footage until now
        const bool saved = std::any_of(result.monitors.begin(), result.monitors.end(),
                                       [](const ReplaySaveResult& m) { return m.outcome == SaveOutcome::kSaved; });
        if (saved) {
            if (named) Retitle();
            PlaceClipSavedMarker(contexts, at_qpc, app);
            PublishClipSaved(contexts, result, app, id, from_saved_run);
        }
        if (feedback) feedback(result);
        promise.set_value(std::move(result));
    }

    // Before anyone hears a path: the files take the latest title.
    void Retitle() {
        std::wstring latest;
        {
            std::lock_guard<std::mutex> lock(title_mutex);
            latest = title;
        }
        std::vector<std::wstring> paths;
        for (const ReplaySaveResult& m : result.monitors)
            if (m.outcome == SaveOutcome::kSaved) paths.push_back(m.path);
        RetitleClips(paths, !folder.empty(), first_title, latest);
        size_t next = 0;
        for (ReplaySaveResult& m : result.monitors)
            if (m.outcome == SaveOutcome::kSaved) {
                m.path  = paths[next++];
                m.paths = {m.path};
            }
    }
};

std::vector<std::shared_ptr<ClipSession>> ClipGroup::OpenEarlier(const ClipRequest& request) {
    const int64_t freq = QpcFrequency();
    std::vector<std::shared_ptr<ClipSession>> earlier(sessions_.size());
    bool any = false;
    for (size_t i = 0; i < sessions_.size(); ++i) {
        ClipSession& old = *sessions_[i];
        SaveContext* ctx = op_->contexts[monitors_[i]];
        const double before = std::clamp(request.before_seconds, 0.0, ctx->buffer_seconds);
        const int64_t from  = (std::max)(request.event_qpc - SecondsToQpc(before, freq),
                                         ctx->replay_floor_qpc.load(std::memory_order_acquire));
        if (from >= old.FirstQpc()) continue;
        if (old.dest_.reservation.use_count() == 0) continue;  // a fixed file name: a second file can't have it
        ClipRequest whole = request;
        bool        was_held = false;
        {
            std::lock_guard<std::mutex> lock(old.mutex_);
            whole.from_saved_run &= old.from_saved_run_;
            whole.hold |= old.hold_;
            was_held = whole.hold || old.was_held_;
            // Its own end may still be the later one.
            whole.after_seconds = (std::max)(whole.after_seconds,
                                             static_cast<double>(old.until_ - request.event_qpc) / static_cast<double>(freq));
        }
        if (whole.after_seconds > kClipMaxAfterSeconds) return {};
        whole.marker_app = old.marker_app_;
        whole.app        = old.app_;
        whole.id         = old.id_;
        whole.title      = op_->first_title;  // as the others are named: Retitle renames from it
        {
            // A look at what the ring still holds, before a file is picked for it.
            const RingPin reach = ctx->ring->PinCovering(from, old.FirstQpc(), TruncateFloor::kIgnore);
            if (reach.empty() || reach.front().qpc >= old.FirstQpc()) continue;
        }
        earlier[i] = ClipSession::Open(ctx, whole, op_->folder.empty() ? nullptr : &op_->folder, nullptr);
        if (!earlier[i] || earlier[i]->FirstQpc() >= old.FirstQpc()) return {};
        earlier[i]->event_qpc_ = old.event_qpc_;  // the limit stays the first event's
        earlier[i]->was_held_  = was_held;
        earlier[i]->takes_name_ = old.takes_name_.empty() ? old.dest_.path : old.takes_name_;
        any = true;
    }
    return any ? earlier : std::vector<std::shared_ptr<ClipSession>>{};
}

bool ClipGroup::Extend(const ClipRequest& request) {
    if (sessions_.empty()) return false;
    const int64_t until = request.event_qpc +
        SecondsToQpc(std::clamp(request.after_seconds, 0.0, kClipMaxAfterSeconds), QpcFrequency());
    std::vector<ClipSession*> all;
    for (const auto& s : sessions_) all.push_back(s.get());
    {
        std::lock_guard<std::mutex> lock(op_->title_mutex);
        if (!ClipSession::ExtendAll(all.data(), all.size(), until, request.from_saved_run, request.hold)) return false;
        if (!ClipTitleForName(request.title).empty()) op_->title = request.title;
    }
    if (!request.before_given) return true;
    const auto earlier = OpenEarlier(request);
    for (size_t i = 0; i < earlier.size(); ++i) {
        if (!earlier[i]) continue;
        {
            std::lock_guard<std::mutex> lock(sessions_[i]->mutex_);
            if (sessions_[i]->ended_ || sessions_[i]->stop_) continue;  // it's being finished: that file stays
            sessions_[i]->replaced_ = true;
        }
        sessions_[i] = earlier[i];
        std::thread(&ClipGroup::RunClip, op_, sessions_[i], monitors_[i]).detach();
    }
    return true;
}

void ClipGroup::Release() {
    for (const auto& s : sessions_) s->Release();
}

void ClipGroup::RunClip(std::shared_ptr<Operation> op, std::shared_ptr<ClipSession> session, size_t monitor) {
    Log::SetThreadName("clip");
    ClipSession::Result r = session->Run(QpcNow, [] { Sleep(kClipPollMs); });
    if (!r.replaced) {
        // The name of the first event's time, which the clip it replaced held when this one was named.
        const std::wstring& name = session->takes_name_;
        if (r.outcome == SaveOutcome::kSaved && !name.empty() &&
            name.substr(0, name.find_last_of(L"\\/")) == r.path.substr(0, r.path.find_last_of(L"\\/")) &&
            MoveFileW(r.path.c_str(), name.c_str()))
            r.path = name;
        op->result.monitors[monitor] = {r.outcome, r.path, r.fell_back, r.seconds, r.last_resort, {}};
        if (r.outcome == SaveOutcome::kSaved) op->result.monitors[monitor].paths.push_back(r.path);
        if (!r.from_saved_run) op->from_saved_run = false;
        if (!r.named) op->named = false;
        if (op->remaining.fetch_sub(1) == 1) op->Finish();
    }
    session->Close();  // last: the engine's exit waits for it before tearing the context down
}

std::shared_ptr<ClipGroup> StartClip(const std::vector<SaveContext*>& contexts, const ClipRequest& request,
                                     SaveFeedback feedback) {
    auto op = std::make_shared<ClipGroup::Operation>();
    op->contexts    = contexts;
    op->feedback    = std::move(feedback);
    op->at_qpc      = request.event_qpc;
    op->app         = request.app;
    op->id          = request.id;
    op->first_title = op->title = request.title;
    op->folder      = GroupFolderName(contexts, request.event_qpc, request.title);
    if (!contexts.empty() && contexts.front()->controller)
        op->result.game = contexts.front()->controller->CurrentGameFolder();
    std::shared_ptr<ClipGroup> group(new ClipGroup());
    group->op_   = op;
    group->done_ = op->promise.get_future().share();

    op->result.monitors.resize(contexts.size());
    for (size_t i = 0; i < contexts.size(); ++i) {
        SaveOutcome why = SaveOutcome::kFailed;
        auto session = ClipSession::Open(contexts[i], request, op->folder.empty() ? nullptr : &op->folder, &why);
        if (!session) {
            op->result.monitors[i].outcome = why;
            continue;
        }
        group->sessions_.push_back(std::move(session));
        group->monitors_.push_back(i);
    }
    if (group->sessions_.empty()) {
        op->Finish();
        return group;
    }
    op->remaining = group->sessions_.size();  // fixed before any clip thread can finish
    for (size_t k = 0; k < group->sessions_.size(); ++k)
        std::thread(&ClipGroup::RunClip, op, group->sessions_[k], group->monitors_[k]).detach();
    return group;
}

std::optional<AppClips::Started> AppClips::Request(const std::string& app,
                                                   const std::vector<SaveContext*>& contexts,
                                                   const ClipRequest& request,
                                                   const StartClipFeedback& feedback) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (closed_) return std::nullopt;
    // A finished clip's group holds no footage (Run unpinned it), only its result: drop it here.
    std::erase_if(open_, [](const auto& entry) {
        return entry.second.group->Done().wait_for(std::chrono::seconds(0)) == std::future_status::ready;
    });
    const int64_t until = request.event_qpc +
        SecondsToQpc(std::clamp(request.after_seconds, 0.0, kClipMaxAfterSeconds), QpcFrequency());
    const auto it = std::find_if(open_.begin(), open_.end(), [&](const auto& e) { return e.first == app; });
    if (it != open_.end()) {
        if (it->second.group->Extend(request)) {
            auto& holders = it->second.holders;
            if (request.hold && std::find(holders.begin(), holders.end(), request.holder) == holders.end())
                holders.push_back(request.holder);
            if (it->second.extended) it->second.extended(until, request);
            return Started{it->second.id, true, it->second.group->Done()};
        }
        it->second.group->Release();
        open_.erase(it);  // past the cap or already ended: this request gets a clip of its own
    }
    const uint64_t id = next_id_++;
    ClipRequest numbered = request;
    numbered.id = id;
    // Its markers are this app's (every command-line script is one app): not another app's.
    numbered.marker_app = app;
    ClipFeedback made = feedback ? feedback(until, request) : ClipFeedback{};
    auto group = StartClip(contexts, numbered, std::move(made.done));
    Started started{id, false, group->Done()};
    if (started.done.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
        open_.emplace_back(app, Open{id, std::move(group), std::move(made.extended),
                                     request.hold ? std::vector<uint64_t>{request.holder} : std::vector<uint64_t>{}});
    return started;
}

bool AppClips::Release(uint64_t holder) {
    std::lock_guard<std::mutex> lock(mutex_);
    bool held = false;
    for (auto& entry : open_) {
        Open& open = entry.second;
        if (std::erase(open.holders, holder) == 0) continue;
        held = true;
        if (open.holders.empty()) open.group->Release();
    }
    return held;
}

bool AppClips::Holds(uint64_t holder) {
    std::lock_guard<std::mutex> lock(mutex_);
    return std::any_of(open_.begin(), open_.end(), [&](const auto& entry) {
        const Open& open = entry.second;
        return std::find(open.holders.begin(), open.holders.end(), holder) != open.holders.end() &&
               open.group->Done().wait_for(std::chrono::seconds(0)) != std::future_status::ready;
    });
}

void AppClips::Close() {
    std::lock_guard<std::mutex> lock(mutex_);
    closed_ = true;
    open_.clear();  // each clip's own thread keeps it running; nothing here outlives the engine's contexts
}

void EndHoldsPastEnd(const std::vector<SaveContext*>& contexts) {
    for (SaveContext* ctx : contexts) {
        if (ctx->save_in_flight.load()) return;
        std::lock_guard<std::mutex> lock(ctx->clip_mutex);
        if (!ctx->open_recordings.empty()) return;
        for (ClipSession* s : ctx->open_clips)
            if (!s->PastEnd()) return;
    }
    for (SaveContext* ctx : contexts) {
        std::lock_guard<std::mutex> lock(ctx->clip_mutex);
        for (ClipSession* s : ctx->open_clips)
            if (!s->PastEnd(/*release=*/true)) return;  // a request joined it since
    }
    const ULONGLONG give_up = GetTickCount64() + kHoldEndWaitMs;
    for (SaveContext* ctx : contexts)
        while (ClipsOpen(ctx) && GetTickCount64() < give_up) Sleep(10);
}

void StopClipsAndWait(SaveContext* ctx) {
    {
        std::lock_guard<std::mutex> lock(ctx->clip_mutex);
        ctx->clips_blocked = true;  // and none opens behind this
        for (ClipSession* s : ctx->open_clips) s->Stop();
        const int64_t now = QpcNow();
        for (RecordingSession* s : ctx->open_recordings) s->StopAt(now);
    }
    while (ClipsOpen(ctx)) Sleep(10);
}

bool ClipsOpen(SaveContext* ctx) {
    std::lock_guard<std::mutex> lock(ctx->clip_mutex);
    return !ctx->open_clips.empty() || !ctx->open_recordings.empty();
}

}  // namespace ombra
