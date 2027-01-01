#include "ombra/encoder_health.h"

#include <algorithm>
#include <iterator>

namespace ombra {

const char* HealthVerdictName(HealthVerdict v) {
    switch (v) {
    case HealthVerdict::kPassed:       return "passed";
    case HealthVerdict::kHung:         return "hung";
    case HealthVerdict::kEncodeFailed: return "encode_failed";
    case HealthVerdict::kDeviceLost:   return "device_lost";
    case HealthVerdict::kOpenFailed:   return "open_failed";
    case HealthVerdict::kStopped:      return "stopped";
    }
    return "?";
}

// --- HangGate ---

HangGate::Clock::duration HangGate::DelayAfter(int strikes) {
    static constexpr int kSeconds[] = {0, 5, 15, 30, 60, 120, 300};
    constexpr int        kSteps     = static_cast<int>(std::size(kSeconds));
    return std::chrono::seconds(kSeconds[std::clamp(strikes, 0, kSteps - 1)]);
}

void HangGate::Close(const EncoderHealthRequest& req, Clock::time_point now) {
    if (closed_) return;
    // A hang soon after the GPU passed is the same trouble coming back: wait longer than last time.
    strikes_   = last_pass_ && now - *last_pass_ < kHealthyReset ? strikes_ + 1 : 0;
    closed_    = true;
    request_   = req;
    failed_probes_ = 0;
    open_failures_ = 0;
    device_losses_ = 0;
    missing_since_.reset();
    cpu_allowed_   = false;
    next_probe_    = now + DelayAfter(strikes_);
}

bool HangGate::Blocks(const AdapterId& luid, EncoderBackend backend) const {
    return closed_ && SameLuid(luid, request_.luid) && backend == request_.backend;
}

void HangGate::Follow(const AdapterId& luid) {
    request_.luid  = luid;
    open_failures_ = 0;  // those were the old adapter's
    missing_since_.reset();
}

bool HangGate::AwaitMissing(Clock::time_point now) {
    if (!closed_ || cpu_allowed_) return false;
    if (!missing_since_ || now - missing_asked_ > kMissingGap) missing_since_ = now;
    missing_asked_ = now;
    cpu_allowed_   = now - *missing_since_ >= kMissingWait;
    return !cpu_allowed_;
}

void HangGate::Record(HealthVerdict verdict, Clock::time_point now) {
    if (!closed_ || verdict == HealthVerdict::kStopped || GaveUp()) return;
    // A GPU mid-reset often has no device or encoder yet: wait like a hang. Only a refusal that
    // lasts goes back to the normal open path, which falls back (other GPU, x264) instead of
    // leaving recording down behind the gate.
    open_failures_ = verdict == HealthVerdict::kOpenFailed ? open_failures_ + 1 : 0;
    if (verdict == HealthVerdict::kPassed || open_failures_ >= kOpenFailuresBeforeOpening) {
        closed_        = false;
        open_failures_ = 0;
        if (verdict == HealthVerdict::kPassed) last_pass_ = now;
        return;
    }
    if (verdict == HealthVerdict::kDeviceLost) ++device_losses_;
    ++strikes_;
    ++failed_probes_;
    next_probe_ = now + DelayAfter(strikes_);
}

void HangGate::Inherit(int strikes, Clock::time_point now) {
    strikes_   = (std::max)(0, strikes);
    last_pass_ = now;
}

}  // namespace ombra
