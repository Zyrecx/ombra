#include "ombra/pool_timer.h"

#include <windows.h>

#include <mutex>
#include <utility>

namespace ombra {

// The system's thread pool: no thread and no handle of its own.
struct PoolTimer::Impl {
    std::function<void()> callback;
    PTP_TIMER             timer = nullptr;
    std::mutex            mutex;            // never held across the callback
    bool                  closing = false;  // a callback under way at the end arms nothing

    static void CALLBACK OnTimer(PTP_CALLBACK_INSTANCE, void* context, PTP_TIMER) { static_cast<Impl*>(context)->callback(); }
};

std::unique_ptr<PoolTimer> PoolTimer::Create(std::function<void()> callback) {
    auto impl      = std::make_unique<Impl>();
    impl->callback = std::move(callback);
    impl->timer    = CreateThreadpoolTimer(&Impl::OnTimer, impl.get(), nullptr);
    if (!impl->timer) return nullptr;
    return std::unique_ptr<PoolTimer>(new PoolTimer(std::move(impl)));
}

PoolTimer::PoolTimer(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

PoolTimer::~PoolTimer() {
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->closing = true;
    }
    Disarm();
    WaitForThreadpoolTimerCallbacks(impl_->timer, TRUE);
    CloseThreadpoolTimer(impl_->timer);
}

void PoolTimer::Arm(uint32_t ms) {
    ULARGE_INTEGER due{};
    due.QuadPart = static_cast<ULONGLONG>(-static_cast<LONGLONG>(ms) * 10000);
    FILETIME at{due.LowPart, due.HighPart};
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (!impl_->closing) SetThreadpoolTimer(impl_->timer, &at, 0, 0);
}

void PoolTimer::Disarm() { SetThreadpoolTimer(impl_->timer, nullptr, 0, 0); }

}  // namespace ombra
