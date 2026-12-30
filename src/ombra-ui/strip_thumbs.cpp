#include "ombra-ui/strip_thumbs.h"

#include "ombra/log.h"

#include <algorithm>
#include <chrono>
#include <new>

namespace ombra_ui {

void StripThumbs::Run(Job& job, const std::wstring& path, const std::vector<double>& times, uint32_t w, uint32_t h,
                      const std::vector<double>& keys) {
    LowerThreadPriority();
    try {
        Read(job, path, times, w, h, keys);
    } catch (const std::bad_alloc&) {  // pictures are a nicety: the strip stays plain
        ombra::Log::Warn("timeline pictures: out of memory");
    }
    job.done = true;
}

void StripThumbs::Read(Job& job, const std::wstring& path, const std::vector<double>& times, uint32_t w, uint32_t h,
                       const std::vector<double>& keys) {
    const auto t0 = std::chrono::steady_clock::now();
    const auto elapsed_ms = [&] {
        return static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count());
    };
    size_t got = 0;
    long long first_ms = 0;
    ClipPictureReader reader(path, w, h);
    if (reader.IsOpen()) {
        const auto shares = [&](size_t i) {  // the keyframe of the picture before it
            const auto key = [&](double t) { return std::upper_bound(keys.begin(), keys.end(), t); };
            return i > 0 && !keys.empty() && key(times[i]) == key(times[i - 1]);
        };
        const auto put = [&](size_t i, Picture pic) {
            const std::lock_guard hold(job.lock);
            job.pictures[i] = std::move(pic);
            job.news = true;
        };
        // Keyframes first: AV1 decodes in software, and reading on to a time takes it about a second.
        Picture last;
        for (size_t i = 0; i < times.size() && !job.stop; ++i) {
            if (!shares(i) && !reader.Read(times[i], false, job.stop, last)) last = {};
            if (last.bgra.empty()) continue;
            put(i, last);
            ++got;
        }
        first_ms = elapsed_ms();
        // Then the frame at its own time for each picture that repeats the one before it.
        for (size_t i = 1; i < times.size() && !job.stop; ++i) {
            if (!shares(i)) continue;
            Picture pic;
            if (!shares(i - 1) && !reader.Read(times[i - 1], false, job.stop, pic)) continue;
            if (reader.Read(times[i], true, job.stop, pic)) put(i, std::move(pic));
        }
    }
    if (!job.stop) ombra::Log::Info("timeline pictures: %zu of %zu in %lld ms, own frames by %lld ms", got, times.size(),
                                          first_ms, elapsed_ms());
}

void StripThumbs::Load(const std::wstring& path, std::vector<double> times, uint32_t w, uint32_t h, std::vector<double> keys) {
    Drop();
    job_ = std::make_unique<Job>();
    job_->pictures.resize(times.size());
    job_->thread = std::thread([job = job_.get(), path, times = std::move(times), w, h, keys = std::move(keys)] { Run(*job, path, times, w, h, keys); });
}

void StripThumbs::Drop() {
    if (job_) {
        job_->stop = true;
        ending_.push_back(std::move(job_));
    }
    Sweep(false);
}

void StripThumbs::Release() {
    Drop();
    Sweep(true);
}

void StripThumbs::Sweep(bool wait) {
    std::erase_if(ending_, [wait](const std::unique_ptr<Job>& j) {
        if (!wait && !j->done) return false;
        j->thread.join();
        return true;
    });
}

bool StripThumbs::Take(size_t i, Picture& out) {
    if (!job_) return false;
    const std::lock_guard hold(job_->lock);
    if (i >= job_->pictures.size() || job_->pictures[i].bgra.empty()) return false;
    out = std::move(job_->pictures[i]);
    job_->pictures[i] = {};
    return true;
}

bool StripThumbs::News() { return job_ && job_->news.exchange(false); }

}  // namespace ombra_ui
