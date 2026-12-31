// A clip's audio tracks decoded and mixed into one from any time on, each at its own level: what the
// preview plays. Reading the file is the platform's (mix_source.cpp, clip_sound_linux.cpp).
#pragma once

#include "ombra/limiter.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace ombra_ui {

// One gain per audio track in file order, 1 as recorded. Written by the UI thread while the player's
// threads read it; it holds across clips until written again.
struct TrackGains {
    static constexpr size_t kMax = 32;
    std::array<std::atomic<float>, kMax> gain;
    TrackGains() { Reset(); }
    void Reset() {
        for (auto& g : gain) g = 1.0f;
    }
};

// 48 kHz stereo; a frame is one sample of each channel. One caller at a time.
class ClipMixer {
public:
    static constexpr int64_t kRate     = 48000;
    static constexpr size_t  kChannels = 2;

    virtual ~ClipMixer() = default;
    ClipMixer(const ClipMixer&) = delete;
    ClipMixer& operator=(const ClipMixer&) = delete;

    void    Seek(int64_t frame);
    int64_t Next() const { return next_; }
    // `count` frames from Next() on, silence where a track has nothing.
    void Read(float* out, int64_t count);

protected:
    explicit ClipMixer(std::shared_ptr<TrackGains> gains) : gains_(std::move(gains)) {}

    void AddTrack(bool broken);  // in file order; a broken one is silent, but keeps its place
    void Append(size_t track, int64_t at, const float* pcm, size_t frames);  // decoded audio, which belongs at frame `at`
    void End(size_t track) { tracks_[track].ended = true; }                  // the file has no more of it

    virtual void Rewind(int64_t frame) = 0;  // Decode goes on from here
    // Appends more of `track`, or ends it. False when there is nothing before frame `until`.
    virtual bool Decode(size_t track, int64_t until) = 0;

private:
    struct Track {
        std::vector<float> pcm;        // decoded, not yet mixed
        int64_t            start = 0;  // the frame pcm begins at
        bool               ended = false, broken = false;
        float              gain  = 1.0f;  // on its way to the one asked for
        int64_t            End() const { return start + static_cast<int64_t>(pcm.size() / kChannels); }
    };
    float Asked(size_t track) const { return track < TrackGains::kMax ? gains_->gain[track].load() : 1.0f; }

    std::shared_ptr<TrackGains> gains_;
    std::vector<Track>          tracks_;
    ombra::PeakLimiter          limiter_;  // as a save's (clip_audio_join.cpp)
    int64_t                     next_ = 0;
};

}  // namespace ombra_ui
