#pragma once

// Small pictures of a clip for the editor's timeline, decoded on a thread of their own, mostly
// from the keyframe before each time asked for. In software: a sleeping GPU stays asleep.

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace ombra_ui {

class StripThumbs {
public:
    struct Picture {
        std::vector<uint8_t> bgra;  // empty until decoded
        uint32_t w = 0, h = 0;
    };

    StripThumbs() = default;
    ~StripThumbs() { Release(); }
    StripThumbs(const StripThumbs&) = delete;
    StripThumbs& operator=(const StripThumbs&) = delete;

    // One picture per time (ascending), each at least w x h. Drops what an earlier Load had or was
    // still doing. `keys`, the clip's keyframes: times that share one are decoded on from it.
    void Load(const std::wstring& path, std::vector<double> times, uint32_t w, uint32_t h, std::vector<double> keys);
    // Stops and forgets, without waiting: the file may stay open for one more frame.
    void Drop();
    // Drop, then waits until no file is open: before one is renamed, replaced or deleted.
    void Release();

    // The picture at `i` once, when it has arrived.
    bool Take(size_t i, Picture& out);
    // Whether any arrived since the last call.
    bool News();

private:
    struct Job {
        std::atomic<bool> stop{false}, news{false}, done{false};
        std::mutex lock;
        std::vector<Picture> pictures;
        std::thread thread;
    };
    static void Run(Job& job, const std::wstring& path, const std::vector<double>& times, uint32_t w, uint32_t h,
                    const std::vector<double>& keys);
    static void Read(Job& job, const std::wstring& path, const std::vector<double>& times, uint32_t w, uint32_t h,
                     const std::vector<double>& keys);
    void Sweep(bool wait);

    std::unique_ptr<Job> job_;
    std::vector<std::unique_ptr<Job>> ending_;
};

}  // namespace ombra_ui
