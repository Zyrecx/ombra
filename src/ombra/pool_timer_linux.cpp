#include "ombra/pool_timer.h"

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <system_error>
#include <thread>
#include <utility>

namespace ombra {

// A thread of its own, asleep until the time set: there is no system pool to borrow one from.
struct PoolTimer::Impl {
    using Clock = std::chrono::steady_clock;

    std::function<void()>            callback;
    std::mutex                       mutex;  // never held across the callback, which may arm the timer
    std::condition_variable          changed;
    std::optional<Clock::time_point> due;
    bool                             stopped = false;
    std::thread                      thread;

    void Run() {
        std::unique_lock<std::mutex> lock(mutex);
        while (!stopped) {
            if (!due) {
                changed.wait(lock);
            } else if (const Clock::time_point at = *due; Clock::now() < at) {
                changed.wait_until(lock, at);
            } else {
                due.reset();
                lock.unlock();
                callback();
                lock.lock();
            }
        }
    }
};

std::unique_ptr<PoolTimer> PoolTimer::Create(std::function<void()> callback) {
    auto impl      = std::make_unique<Impl>();
    impl->callback = std::move(callback);
    try {
        impl->thread = std::thread([i = impl.get()] { i->Run(); });
    } catch (const std::system_error&) {
        return nullptr;
    }
    return std::unique_ptr<PoolTimer>(new PoolTimer(std::move(impl)));
}

PoolTimer::PoolTimer(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

PoolTimer::~PoolTimer() {
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->stopped = true;
    }
    impl_->changed.notify_one();
    impl_->thread.join();
}

void PoolTimer::Arm(uint32_t ms) {
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->due = Impl::Clock::now() + std::chrono::milliseconds(ms);
    }
    impl_->changed.notify_one();
}

void PoolTimer::Disarm() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->due.reset();
}

}  // namespace ombra
