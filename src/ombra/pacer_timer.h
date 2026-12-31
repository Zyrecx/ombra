// How the pacer waits for a tick: pacer_timer_win.cpp and pacer_timer_linux.cpp each answer it.
#pragma once

#include <chrono>

namespace ombra {

// Which wait mechanism the pacer actually used, logged once at startup (never on the tick path) so a
// fresh session can tell which path is live without re-deriving it.
enum class PacerTimerBackend {
    kHighResWaitableTimer,  // CreateWaitableTimerExW(..., CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, ...)
    kTimeBeginPeriod,       // Windows' fallback: timeBeginPeriod(1) + sleep_until (pre-Windows 10 1803)
    kClockNanosleep,        // Linux: clock_nanosleep to an absolute time
};
inline const char* PacerTimerBackendName(PacerTimerBackend b) {
    switch (b) {
        case PacerTimerBackend::kHighResWaitableTimer: return "high-res waitable timer";
        case PacerTimerBackend::kTimeBeginPeriod: return "timeBeginPeriod(1) fallback";
        case PacerTimerBackend::kClockNanosleep: return "clock_nanosleep";
    }
    return "unknown";
}

// Lets the calling thread go before normal ones. Refused is logged, not an error: the pacer then
// competes for a core like any other thread.
void RaisePacerPriority();

// Made, used and destroyed on the pacer's thread.
class PacerTimer {
public:
    PacerTimer();
    ~PacerTimer();
    PacerTimer(const PacerTimer&) = delete;
    PacerTimer& operator=(const PacerTimer&) = delete;

    PacerTimerBackend Backend() const { return backend_; }

    // Returns at `target`, at once if it has passed. False when the precise wait failed and a plain
    // sleep stood in for it. On the tick path: no logging, no allocation.
    bool WaitUntil(std::chrono::steady_clock::time_point target);

private:
    void*             handle_ = nullptr;  // Windows: the timer's HANDLE, null on the fallback
    PacerTimerBackend backend_;
};

}  // namespace ombra
