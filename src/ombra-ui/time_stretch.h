// Sound at another speed with its pitch kept (WSOLA): 10 ms pieces of the input, each taken from near
// where the speed puts it, at the spot that best continues the piece before, and faded into it.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace ombra_ui {

class TimeStretch {
public:
    static constexpr int64_t kHop = 480;  // frames of output at a time; 48 kHz stereo

    void Start(double rate) {
        rate_ = rate;
        in_.clear();
        base_ = last_ = pieces_ = 0;
    }

    // kHop frames into `out`. `read(float* to, int64_t frames)` gives the input that follows.
    template <class Read>
    void Next(float* out, Read&& read) {
        const int64_t follow = last_ + kHop;  // what would come next at normal speed
        const int64_t ideal  = std::llround(static_cast<double>(pieces_) * static_cast<double>(kHop) * rate_);
        const int64_t from   = (std::max)(base_, ideal - kSearch);
        const int64_t need   = (std::max)(follow, ideal + kSearch) + kHop - base_ - static_cast<int64_t>(in_.size() / 2);
        if (need > 0) {
            const size_t had = in_.size();
            in_.resize(had + static_cast<size_t>(need) * 2);
            read(in_.data() + had, need);
        }
        if (pieces_++ == 0) {
            std::copy_n(At(0), kHop * 2, out);
            last_ = 0;
            return;
        }
        // Coarse, then every frame around the best.
        int64_t best = Best(follow, from, ideal + kSearch, 8, 4);
        best = Best(follow, (std::max)(from, best - 7), (std::min)(ideal + kSearch, best + 7), 1, 2);
        const float *a = At(follow), *b = At(best);
        for (int64_t i = 0; i < kHop; ++i) {
            const float in = 0.5f - 0.5f * std::cos(3.14159265f * (static_cast<float>(i) + 0.5f) / static_cast<float>(kHop));
            for (int c = 0; c < 2; ++c) out[i * 2 + c] = a[i * 2 + c] * (1.0f - in) + b[i * 2 + c] * in;
        }
        last_ = best;
        const int64_t next = std::llround(static_cast<double>(pieces_) * static_cast<double>(kHop) * rate_);
        const int64_t keep = (std::min)(best + kHop, next - kSearch);
        if (keep > base_) {
            in_.erase(in_.begin(), in_.begin() + (keep - base_) * 2);
            base_ = keep;
        }
    }

private:
    static constexpr int64_t kSearch = 480;  // either way: a whole wave of 50 Hz

    const float* At(int64_t frame) const { return in_.data() + (frame - base_) * 2; }

    // The start in [from, to] whose piece looks most like the one at `follow`.
    int64_t Best(int64_t follow, int64_t from, int64_t to, int64_t step, int64_t skip) const {
        int64_t best = from;
        float   most = -2.0f;
        const float* a = At(follow);
        for (int64_t p = from; p <= to; p += step) {
            const float* b = At(p);
            float same = 0.0f, power = 1e-9f;
            for (int64_t i = 0; i < kHop; i += skip) {
                const float x = a[i * 2] + a[i * 2 + 1], y = b[i * 2] + b[i * 2 + 1];
                same += x * y;
                power += y * y;
            }
            if (const float like = same / std::sqrt(power); like > most || p == from) {
                most = like;
                best = p;
            }
        }
        return best;
    }

    std::vector<float> in_;        // stereo input from frame base_ on
    int64_t            base_ = 0;
    int64_t            last_ = 0;  // where the piece last played began
    int64_t            pieces_ = 0;
    double             rate_ = 1.0;
};

}  // namespace ombra_ui
