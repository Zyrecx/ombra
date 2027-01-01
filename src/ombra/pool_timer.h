// Calls back once, some time from now, on a thread the caller doesn't own; armed again for the next time.
//
// Its owner keeps it in a unique_ptr made at first use. A callback may arm its own timer, and may still be
// running when the next one comes: the owner keeps count of that under its own lock.
#pragma once

#include <cstdint>
#include <functional>
#include <memory>

namespace ombra {

class PoolTimer {
public:
    // Null when the system has no thread for it.
    static std::unique_ptr<PoolTimer> Create(std::function<void()> callback);
    // Disarms, and waits for a callback under way: not from that callback, nor under a lock it takes.
    ~PoolTimer();
    PoolTimer(const PoolTimer&)            = delete;
    PoolTimer& operator=(const PoolTimer&) = delete;

    // In `ms` from now, in place of the time set before. Never waits for a callback.
    void Arm(uint32_t ms);
    // One under way still ends.
    void Disarm();

private:
    struct Impl;
    explicit PoolTimer(std::unique_ptr<Impl> impl);
    const std::unique_ptr<Impl> impl_;
};

}  // namespace ombra
