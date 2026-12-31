#include "ombra/pacer_timer.h"

#include "ombra/log.h"

#include <windows.h>
#include <mmsystem.h>  // timeBeginPeriod/timeEndPeriod (winmm), the fallback path

#include <thread>

namespace ombra {

void RaisePacerPriority() {
    if (!SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL))
        Log::Info("pacer keeps normal priority (error %lu)", GetLastError());
}

PacerTimer::PacerTimer()
    : handle_(CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_MANUAL_RESET | CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                     TIMER_ALL_ACCESS)),
      backend_(handle_ ? PacerTimerBackend::kHighResWaitableTimer : PacerTimerBackend::kTimeBeginPeriod) {
    if (handle_) {
        Log::Info("pacer timer backend: high-resolution waitable timer");
        return;
    }
    // Pre-Windows 10 1803, or the flag is otherwise unsupported. timeBeginPeriod(1) raises
    // the *global* system timer resolution to ~1ms, which sleep_until's underlying wait then
    // inherits — coarser than the waitable timer path and it affects the whole system for as
    // long as this process holds it, but it's a real fallback, not a silent no-op.
    timeBeginPeriod(1);
    Log::Info("pacer timer backend: timeBeginPeriod(1) fallback "
              "(CreateWaitableTimerExW high-res flag unsupported)");
}

PacerTimer::~PacerTimer() {
    if (handle_) CloseHandle(handle_);
    else timeEndPeriod(1);
}

bool PacerTimer::WaitUntil(std::chrono::steady_clock::time_point target) {
    if (!handle_) {
        std::this_thread::sleep_until(target);
        return true;
    }
    const auto now = std::chrono::steady_clock::now();
    if (target <= now) return true;
    LARGE_INTEGER due;
    // Negative due time = relative, in 100ns units. Must be non-zero or the timer is
    // treated as already-expired-and-cancel, which on some builds fires immediately
    // without actually waiting — round up to at least 1 tick (100ns).
    due.QuadPart = -(static_cast<LONGLONG>(std::chrono::duration_cast<std::chrono::nanoseconds>(target - now).count() / 100));
    if (due.QuadPart == 0) due.QuadPart = -1;
    // A timer that couldn't be armed stays unsignaled, and waiting for it would block forever, and
    // Pacer::Stop()'s join with it.
    if (SetWaitableTimerEx(handle_, &due, 0, nullptr, nullptr, nullptr, 0)) {
        WaitForSingleObject(handle_, INFINITE);
        return true;
    }
    std::this_thread::sleep_until(target);
    return false;
}

}  // namespace ombra
