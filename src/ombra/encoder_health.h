// Can this GPU encode again after one of its encoders hung? Asked in a child (`ombra.exe encprobe`),
// because the question is exactly what may hang: an encoder that never returns a frame, or a driver
// still recovering from a reset. In the engine every such hang leaks a session (encoder.h,
// NoteEncoderLeaked); in a child it costs a process.
//
// The supervisor keeps a HangGate per pipeline: a leak closes it for that GPU and backend, and no
// encoder opens there in-process until the child encoded frames with the same settings. Probes
// space out while they fail: a GPU that recovers gets its hardware encoder back without x264 in
// between, and one that stays hung costs a child process every few minutes. They stop only when the
// test encodes themselves lose the GPU (kDeviceLost): a reset takes down everything drawing on it.
//
// The gate is shared; the child is Windows only so far.
#pragma once

#include "ombra/encode_target.h"
#include "ombra/video_codec.h"
#include "ombra/wake_event.h"

#include <chrono>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <utility>

namespace ombra {

// What the hung encoder was opened with: the child opens the same.
struct EncoderHealthRequest {
    EncoderBackend backend = EncoderBackend::Amf;
    AdapterId      luid{};
    VideoCodec     codec = VideoCodec::H264;
    uint32_t       width = 0, height = 0, fps = 0, kbps = 0, keyframe_sec = 2;
    std::string    preset = "p4";
    std::string    rate_control = "vbr";
    uint32_t       cq = 20, max_bitrate_kbps = 0;
};

enum class HealthVerdict {
    kPassed,        // encoded every frame and closed
    kHung,          // stopped moving (the child's deadline, or ours)
    kEncodeFailed,  // opened, then failed or crashed while encoding
    kDeviceLost,    // the GPU worked until the test encoded on it, then its device was removed
    kOpenFailed,    // the GPU answered but its encoder won't open: not a hang (see HangGate)
    kStopped,       // interrupted by the engine (exit, reconfigure, disarm): says nothing
};
const char* HealthVerdictName(HealthVerdict v);

struct EncoderHealthResult {
    HealthVerdict verdict = HealthVerdict::kEncodeFailed;
    std::string   detail;              // the child's fault or step, for the log and reports
    unsigned long elapsed_ms = 0;
    bool          lingering = false;   // the child outlived TerminateProcess (stuck in the driver)
};

#ifdef _WIN32

// The child's command line after the verb, and back. Nullopt for anything malformed.
std::wstring                        EncoderHealthArgs(const EncoderHealthRequest& req);
std::optional<EncoderHealthRequest> ParseEncoderHealthArgs(const std::wstring& args);

struct ChildRun;

// Pure, for tests: the verdict from what the child printed and how it ended.
EncoderHealthResult FinishEncoderHealth(const ChildRun& run);

// Parent side: runs the child and waits; `stop` (may be null) ends it early as kStopped. Up to
// ~20 s when the child hangs. Not on any thread that must stay responsive without `stop`.
EncoderHealthResult CheckEncoderHealth(const EncoderHealthRequest& req, WakeEvent* stop);

// Child side (`ombra.exe encprobe ...`): prints "key=value" lines, exit code 0 only on a pass. Runs
// before Log::Init, the instance lock and crash::Install, like the vendor probes.
int RunEncoderHealthChild(const std::wstring& args);

#endif  // _WIN32

// The gate's policy, kept pure (time passed in) so its schedule is tested without waiting.
class HangGate {
public:
    using Clock = std::chrono::steady_clock;

    // Waits after the Nth consecutive bad event (a failed probe, or a hang soon after a pass): the
    // first probe runs at once, then 5 s, 15 s, 30 s, 1 min, 2 min, and every 5 min from there.
    static Clock::duration DelayAfter(int strikes);
    // A hang this long after the last pass starts the schedule over.
    static constexpr auto kHealthyReset = std::chrono::minutes(10);

    // A leak: blocks req.luid/req.backend. While already closed, keeps the schedule (a second
    // pipeline on the same GPU leaking adds nothing).
    void Close(const EncoderHealthRequest& req, Clock::time_point now);
    bool IsClosed() const { return closed_; }
    bool Blocks(const AdapterId& luid, EncoderBackend backend) const;
    bool ProbeDue(Clock::time_point now) const { return closed_ && !GaveUp() && now >= next_probe_; }
    Clock::time_point NextProbe() const { return next_probe_; }
    const EncoderHealthRequest& Request() const { return request_; }

    // A probe's outcome. kPassed opens the gate, and so does kOpenFailed kOpenFailuresBeforeOpening
    // times in a row (the encoder refuses, not hangs); kStopped changes nothing.
    static constexpr int kOpenFailuresBeforeOpening = 3;
    void Record(HealthVerdict verdict, Clock::time_point now);
    // This many kDeviceLost in one closure, in a row or not: no more probes, and the gate stays closed
    // until the engine restarts. Two, since one may be the reset that closed the gate still going on.
    static constexpr int kDeviceLossesBeforeGivingUp = 2;
    bool GaveUp() const { return closed_ && device_losses_ >= kDeviceLossesBeforeGivingUp; }
    int  Strikes() const { return strikes_; }
    int  FailedProbes() const { return failed_probes_; }

    // The GPU came back from a driver restart as a new adapter: gate and probe that one instead.
    void Follow(const AdapterId& luid);

    // The gated GPU isn't in the system and only the CPU is left: true while it is worth waiting for.
    // After kMissingWait of asking, whatever the schedule, the CPU may record for the rest of this
    // closure; the GPU stays gated. A gap of kMissingGap between two asks starts the wait over.
    static constexpr auto kMissingWait = std::chrono::seconds(20);
    static constexpr auto kMissingGap  = std::chrono::seconds(5);
    bool AwaitMissing(Clock::time_point now);
    void Present() { missing_since_.reset(); }  // it is in the system
    void AllowCpu() { cpu_allowed_ = true; }    // it is back but can't encode: nothing to wait for

    // A restarted engine continues its predecessor's schedule: `strikes` as if it had passed at `now`.
    void Inherit(int strikes, Clock::time_point now);

    // kLeakedEncodersBeforeRestart reached: restart on the next pass instead of rebuilding.
    // Taken once: a restart that didn't start isn't retried on every later pass.
    void RequestRestart() { restart_pending_ = true; }
    bool RestartPending() const { return restart_pending_; }
    bool TakeRestart() { return std::exchange(restart_pending_, false); }

private:
    bool                 closed_ = false;
    EncoderHealthRequest request_;
    Clock::time_point    next_probe_{};
    std::optional<Clock::time_point> last_pass_;
    std::optional<Clock::time_point> missing_since_;
    Clock::time_point    missing_asked_{};
    bool                 cpu_allowed_ = false;  // the missing GPU was waited for once this closure
    int                  strikes_ = 0;
    int                  failed_probes_ = 0;  // this closure's
    int                  open_failures_ = 0;  // kOpenFailed in a row
    int                  device_losses_ = 0;  // this closure's, also across Follow
    bool                 restart_pending_ = false;
};

// An engine restart that several pipelines may ask for at once: the first starts it, the others are
// told it is under way. One that didn't start may be tried again.
class SharedRestart {
public:
    template <class Start>
    bool Request(Start&& start) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!begun_) begun_ = start();
        return begun_;
    }

private:
    std::mutex mutex_;
    bool       begun_ = false;
};

// Environment variable an engine restart hands its successor: HangGate::Strikes at the restart.
inline constexpr wchar_t kHangStrikesEnv[] = L"OMBRA_HANG_STRIKES";
// And the preset Auto had stepped to with its encoder ("3 AMF"), so the successor doesn't overload that
// encoder learning it again.
inline constexpr wchar_t kAutoPresetEnv[] = L"OMBRA_AUTO_PRESET";

}  // namespace ombra
