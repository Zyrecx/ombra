#include "ombra/audio_targets.h"

#include "ombra/util.h"

#include <utility>

namespace ombra {

uint32_t FindTargetRootPid(const std::vector<RunningProcess>& processes, const std::wstring& exe) {
    if (exe.empty()) return 0;
    auto matches = [&](const RunningProcess& p) { return SameIgnoringCase(p.exe, exe); };
    uint32_t first = 0;
    for (const auto& p : processes) {
        if (!matches(p)) continue;
        if (first == 0) first = p.pid;
        bool parent_matches = false;
        for (const auto& q : processes) {
            if (q.pid == p.parent_pid && q.pid != p.pid && matches(q)) { parent_matches = true; break; }
        }
        if (!parent_matches) return p.pid;
    }
    return first;  // every match has a same-named parent (PID reuse): any match beats none
}

AudioTargetCapture WantedTargetCapture(const std::string& mode, uint32_t target_pid) {
    if (mode == "all_except") {
        return target_pid ? AudioTargetCapture::kAllExceptTarget : AudioTargetCapture::kAllDesktop;
    }
    if (mode == "only" || mode == "game_only") {
        return target_pid ? AudioTargetCapture::kTargetOnly : AudioTargetCapture::kNothing;
    }
    return AudioTargetCapture::kAllDesktop;
}

AudioTargetCapture WantedSourceCapture(bool enabled, const std::string& kind, const std::string& mode,
                                       uint32_t target_pid) {
    if (!enabled) return AudioTargetCapture::kNothing;
    if (kind == "input") return AudioTargetCapture::kAllDesktop;
    return WantedTargetCapture(mode, target_pid);
}

bool AudioSourceHasTarget(const std::string& kind, const std::string& mode) {
    return kind == "output_loopback" && (mode == "only" || mode == "all_except" || mode == "game_only");
}

const char* AudioTargetCaptureName(AudioTargetCapture capture) {
    switch (capture) {
        case AudioTargetCapture::kNothing:         return "nothing";
        case AudioTargetCapture::kTargetOnly:      return "target_only";
        case AudioTargetCapture::kAllExceptTarget: return "all_except_target";
        case AudioTargetCapture::kAllDesktop:      return "all_desktop_audio";
    }
    return "unknown";
}

TargetWatcherDecision DecideTargetWatcherAction(const TargetWatcherState& cur, AudioTargetCapture want,
                                                 uint32_t want_pid, int poll, int snapshot_every_polls) {
    if (cur.started && cur.capture == want && cur.pid == want_pid) return {false, false};
    const bool retrying = want_pid != 0 && cur.failed_pid == want_pid;
    if (retrying && poll % snapshot_every_polls != 0) return {false, true};
    return {true, retrying};
}

TargetWatcherState NextTargetWatcherState(AudioTargetCapture want, uint32_t want_pid, bool activation_failed) {
    using C = AudioTargetCapture;
    C        got        = want;
    uint32_t failed_pid = 0;
    if ((want == C::kTargetOnly || want == C::kAllExceptTarget) && activation_failed) {
        got        = want == C::kAllExceptTarget ? C::kAllDesktop : C::kNothing;
        failed_pid = want_pid;
    }
    return TargetWatcherState{true, got, got == want ? want_pid : 0, failed_pid};
}

const char* AudioSourceStateName(AudioSourceState state) {
    switch (state) {
        case AudioSourceState::kLive:    return "live";
        case AudioSourceState::kQuiet:   return "quiet";
        case AudioSourceState::kWaiting: return "waiting";
        case AudioSourceState::kNoGame:  return "no_game";
        case AudioSourceState::kFailed:  return "failed";
        case AudioSourceState::kOff:     return "off";
        case AudioSourceState::kPaused:  return "paused";
    }
    return "quiet";
}

AudioSourceState ClassifyAudioSource(bool enabled, const std::string& mode, const TargetWatcherState* watch,
                                     int64_t last_audible_qpc, int64_t now_qpc, int64_t qpc_freq) {
    if (!enabled) return AudioSourceState::kOff;
    if (watch) {
        // all_except falls back to the whole desktop on a failed activation, so it records, but
        // not what was asked: that's a failure too.
        if (watch->failed_pid != 0) return AudioSourceState::kFailed;
        if (!watch->started || watch->capture == AudioTargetCapture::kNothing)
            return mode == "game_only" ? AudioSourceState::kNoGame : AudioSourceState::kWaiting;
    }
    const auto hold = static_cast<int64_t>(kAudibleHoldSeconds * static_cast<double>(qpc_freq));
    if (last_audible_qpc > 0 && now_qpc - last_audible_qpc <= hold) return AudioSourceState::kLive;
    return AudioSourceState::kQuiet;
}

void AudioSourceBoard::Init(std::vector<Entry> entries, std::vector<TargetWatcherState> watch) {
    std::lock_guard<std::mutex> lock(mutex_);
    entries_ = std::move(entries);
    watch_   = std::move(watch);
    watch_.resize(entries_.size());
}

void AudioSourceBoard::SetWatch(size_t source, const TargetWatcherState& state) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (source < watch_.size()) watch_[source] = state;
}

void AudioSourceBoard::SetPaused(bool paused) {
    std::lock_guard<std::mutex> lock(mutex_);
    paused_ = paused;
}

std::vector<AudioSourceBoard::Status> AudioSourceBoard::Snapshot(
    const std::function<int64_t(size_t)>& last_audible_qpc, int64_t now_qpc, int64_t qpc_freq) const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<Status> out;
    out.reserve(entries_.size());
    for (size_t i = 0; i < entries_.size(); ++i) {
        const Entry& e = entries_[i];
        AudioSourceState state = ClassifyAudioSource(e.enabled, e.mode, e.watched ? &watch_[i] : nullptr,
                                                     last_audible_qpc(e.slot), now_qpc, qpc_freq);
        // "No game running" still says the true thing; "Quiet" or "Not running" wouldn't.
        if (paused_ && state != AudioSourceState::kOff && state != AudioSourceState::kNoGame)
            state = AudioSourceState::kPaused;
        out.push_back({e.id, state});
    }
    return out;
}

}  // namespace ombra
