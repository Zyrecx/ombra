#include "ombra/wake_event.h"

#include <algorithm>
#include <chrono>
#include <climits>
#include <thread>

#include <poll.h>
#include <sys/eventfd.h>
#include <unistd.h>

namespace ombra {

WakeEvent::WakeEvent() : handle_(eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)) {}

WakeEvent::~WakeEvent() {
    if (handle_ >= 0) close(handle_);
}

void WakeEvent::Set() { eventfd_write(handle_, 1); }

bool WakeEvent::Wait(unsigned long timeout_ms) {
    if (handle_ < 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(std::min(timeout_ms, kBlindWaitMs)));
        return true;
    }
    using Clock         = std::chrono::steady_clock;
    const auto deadline = Clock::now() + std::chrono::milliseconds(timeout_ms);
    for (;;) {
        eventfd_t count = 0;
        if (eventfd_read(handle_, &count) == 0) return true;  // and back to zero
        int wait_ms = -1;
        if (timeout_ms != kForever) {
            const auto left = std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now()).count();
            if (left <= 0) return false;
            wait_ms = static_cast<int>(std::min<long long>(left, INT_MAX));
        }
        pollfd wait{handle_, POLLIN, 0};
        poll(&wait, 1, wait_ms);
    }
}

bool WakeEvent::Valid() const { return handle_ >= 0; }

// Never read, so it stays readable once set.
StopEvent::StopEvent() : handle_(eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)) {}

StopEvent::~StopEvent() {
    if (handle_ >= 0) close(handle_);
}

void StopEvent::Set() {
    set_.store(true, std::memory_order_release);  // first: who the event wakes finds it set
    if (handle_ >= 0) eventfd_write(handle_, 1);
}

bool StopEvent::Valid() const { return handle_ >= 0; }

}  // namespace ombra
