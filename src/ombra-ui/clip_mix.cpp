#include "ombra-ui/clip_mix.h"

#include <algorithm>

namespace ombra_ui {

namespace {
constexpr int64_t kPreroll  = ClipMixer::kRate / 20;             // an AAC frame needs the one before it
constexpr float   kGainStep = 1.0f / (ClipMixer::kRate / 100);  // a level crosses 0..1 in 10 ms, or it clicks
}  // namespace

void ClipMixer::AddTrack(bool broken) {
    Track t;
    t.ended = t.broken = broken;
    t.gain = Asked(tracks_.size());
    tracks_.push_back(std::move(t));
}

void ClipMixer::Append(size_t track, int64_t at, const float* pcm, size_t frames) {
    Track& t = tracks_[track];
    if (t.pcm.empty()) t.start = at;
    // Placed by its own time where that differs by more than rounding (a gap in the track).
    if (at > t.End() + 2) t.pcm.resize(static_cast<size_t>(at - t.start) * kChannels, 0.0f);
    t.pcm.insert(t.pcm.end(), pcm, pcm + frames * kChannels);
}

void ClipMixer::Seek(int64_t frame) {
    Rewind((std::max<int64_t>)(0, frame - kPreroll));
    for (size_t i = 0; i < tracks_.size(); ++i) {
        tracks_[i].pcm.clear();
        tracks_[i].ended = tracks_[i].broken;
        tracks_[i].gain = Asked(i);
    }
    limiter_.Reset();
    next_ = frame;
}

void ClipMixer::Read(float* out, int64_t count) {
    std::fill(out, out + count * static_cast<int64_t>(kChannels), 0.0f);
    for (size_t i = 0; i < tracks_.size(); ++i) {
        Track& t = tracks_[i];
        while (!t.ended && (t.pcm.empty() || t.End() < next_ + count))
            if (!Decode(i, next_ + count)) break;
        const float   to   = Asked(i);
        const int64_t have = static_cast<int64_t>(t.pcm.size() / kChannels);
        for (int64_t k = 0; k < count; ++k) {
            t.gain += std::clamp(to - t.gain, -kGainStep, kGainStep);
            const int64_t p = next_ + k - t.start;
            if (p < 0 || p >= have) continue;
            for (size_t c = 0; c < kChannels; ++c)
                out[static_cast<size_t>(k) * kChannels + c] += t.pcm[static_cast<size_t>(p) * kChannels + c] * t.gain;
        }
        const int64_t used = std::clamp<int64_t>(next_ + count - t.start, 0, have);
        t.pcm.erase(t.pcm.begin(), t.pcm.begin() + used * static_cast<int64_t>(kChannels));
        t.start += used;
    }
    limiter_.Run(out, static_cast<size_t>(count), kChannels);
    next_ += count;
}

}  // namespace ombra_ui
