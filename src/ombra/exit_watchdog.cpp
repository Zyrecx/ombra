#include "ombra/exit_watchdog.h"

#include <chrono>

namespace ombra {

struct ExitWatchdog::State {
    std::mutex                            mutex;
    std::condition_variable               cv;
    const char*                           step = nullptr;
    std::chrono::steady_clock::time_point since;
    bool                                  stop = false;
};

ExitWatchdog::ExitWatchdog(unsigned long step_limit_ms, std::function<void(const char*)> on_hung)
    : state_(std::make_shared<State>()) {
    const auto limit = std::chrono::milliseconds(step_limit_ms);
    // The thread shares the state, so a leaked watchdog (the engine's) never reads freed memory.
    thread_ = std::thread([s = state_, limit, on_hung = std::move(on_hung)] {
        std::unique_lock<std::mutex> lock(s->mutex);
        while (!s->stop) {
            if (s->step == nullptr) {
                s->cv.wait(lock, [&] { return s->stop || s->step != nullptr; });
                continue;
            }
            const auto since = s->since;
            // Step() always moves `since`, even for the same name: that's how a step restarts.
            if (s->cv.wait_until(lock, since + limit, [&] { return s->stop || s->since != since; })) continue;
            const char* step = s->step;
            lock.unlock();
            on_hung(step);
            return;
        }
    });
}

ExitWatchdog::~ExitWatchdog() {
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        state_->stop = true;
    }
    state_->cv.notify_all();
    if (thread_.joinable()) thread_.join();
}

void ExitWatchdog::Step(const char* step) {
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        state_->step  = step;
        state_->since = std::chrono::steady_clock::now();
    }
    state_->cv.notify_all();
}

}  // namespace ombra
