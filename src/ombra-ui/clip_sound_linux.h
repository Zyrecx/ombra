// The Clips preview's sound on Linux: a thread decodes and mixes the clip's tracks ahead of time, and
// PipeWire takes from that. It follows the player's clock, never leads it: without a sound server, or
// without sound in the clip, the picture plays the same.
#pragma once

#include "ombra-ui/clip_mix.h"
#include "ombra-ui/time_stretch.h"

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace ombra_ui {

// Nanoseconds of the clock PipeWire states its times in too (CLOCK_MONOTONIC).
inline int64_t SteadyNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// Where in the clip the player is. Set by the UI thread, read by any without waiting.
class PlayClock {
public:
    struct Now {
        double   at = 0.0;         // seconds in the clip, from from_ns on
        int64_t  from_ns = 0;
        double   rate = 1.0;
        bool     running = false;
        bool     playing = false;  // or about to: true while a seek holds a clip that plays
        uint32_t cue = 0;          // another one: the sound starts over from `at`
        double At(int64_t ns) const { return running && ns > from_ns ? at + static_cast<double>(ns - from_ns) * 1e-9 * rate : at; }
    };
    void Set(const Now& now);
    Now  Get() const;

private:
    std::atomic<uint32_t> turn_{0};  // odd while Set writes
    std::atomic<double>   at_{0.0}, rate_{1.0};
    std::atomic<int64_t>  from_ns_{0};
    std::atomic<bool>     running_{false}, playing_{false};
    std::atomic<uint32_t> cue_{0};
};

// A clip's audio tracks through FFmpeg; null when it has none that can be opened. `stop` breaks off a slow read.
std::unique_ptr<ClipMixer> OpenClipMixer(const std::wstring& path, std::shared_ptr<TrackGains> gains, const std::atomic<bool>* stop = nullptr);

class ClipSound {
public:
    // `output` false: no PipeWire, for tests that call Render.
    ClipSound(const PlayClock& clock, std::shared_ptr<TrackGains> gains, bool output = true);
    ~ClipSound();
    ClipSound(const ClipSound&) = delete;
    ClipSound& operator=(const ClipSound&) = delete;

    void Open(const std::wstring& path);  // empty: lets go of the file. Doesn't wait for it
    void Wake();                          // after the clock was set
    void SetLevel(float level) { level_ = level; }  // heard with the next piece PipeWire takes

    // `frames` of stereo sound that will be heard from `at_ns` on. PipeWire's thread; never waits.
    void Render(float* out, size_t frames, int64_t at_ns);

    // The mix for the clock's cue is decoded as far ahead as it goes.
    bool ReadyForTest() const { return full_cue_.load() == clock_.Get().cue; }

private:
    class Output;
    void Run();
    void Cue(const PlayClock::Now& now);
    bool Fill();  // a piece more; false when there is enough

    static constexpr int64_t kRing  = 16384;  // frames; a power of two
    static constexpr int64_t kAhead = 12000;  // 250 ms: how late a track's new level is heard, at most

    const PlayClock&            clock_;
    std::shared_ptr<TrackGains> gains_;
    const bool                  with_output_;
    std::atomic<float>          level_{1.0f};

    std::mutex              mutex_;  // the three below
    std::condition_variable wake_;
    std::wstring            path_;
    bool                    changed_ = false, reopen_ = false, quit_ = false;
    std::atomic<bool>       stop_{false};  // the file being read isn't wanted any more

    // The mix, decoded ahead. Render reads it while the thread writes; both only move their own end,
    // except in Cue, which starts it over under cue_mutex_ (Render only ever tries that lock).
    std::array<float, kRing * 2> ring_{};
    std::atomic<int64_t>         read_{0}, written_{0};  // frames since the cue
    std::mutex                   cue_mutex_;
    uint32_t                     cue_ = 0;
    double                       cue_at_ = 0.0, cue_rate_ = 1.0;
    bool                         cued_ = false;
    std::atomic<uint32_t>        full_cue_{0};

    // The thread's.
    std::unique_ptr<ClipMixer> mixer_;
    TimeStretch                stretch_;

    // Render's.
    bool                 in_time_ = false;
    float                gain_ = 0.0f, presence_ = 0.0f;
    std::array<float, 2> last_{};

    std::unique_ptr<Output> output_;
    std::thread             thread_;
};

}  // namespace ombra_ui
