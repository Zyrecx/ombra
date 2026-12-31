#include "ombra/pacer_timer.h"

#include "ombra/log.h"

#include <cerrno>
#include <cstring>
#include <thread>

#include <sys/prctl.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

namespace ombra {

// A nice value, for this thread alone. Without an RLIMIT_NICE that allows it the call is refused.
// 60 waits a second, two busy threads per core, 10 s, twice each: p99 lateness 1.0-1.2 -> 0.015 ms.
// TODO: ask RealtimeKit (org.freedesktop.RealtimeKit1, MakeThreadHighPriority) then, as PipeWire does.
void RaisePacerPriority() {
    constexpr int kNice = -10;
    if (setpriority(PRIO_PROCESS, static_cast<id_t>(gettid()), kNice) != 0)
        Log::Info("pacer keeps normal priority (%s)", std::strerror(errno));
}

PacerTimer::PacerTimer() : backend_(PacerTimerBackend::kClockNanosleep) {
    // The kernel may end a normal thread's sleep 50 us late, to wake several at once.
    prctl(PR_SET_TIMERSLACK, 1UL);
    Log::Info("pacer timer backend: clock_nanosleep");
}

PacerTimer::~PacerTimer() = default;

bool PacerTimer::WaitUntil(std::chrono::steady_clock::time_point target) {
    // steady_clock is CLOCK_MONOTONIC here (libstdc++ and libc++).
    const auto     ns = std::chrono::duration_cast<std::chrono::nanoseconds>(target.time_since_epoch()).count();
    const timespec at{static_cast<time_t>(ns / 1000000000), static_cast<long>(ns % 1000000000)};
    int            error;
    do error = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &at, nullptr);
    while (error == EINTR);
    if (error == 0) return true;
    std::this_thread::sleep_until(target);
    return false;
}

}  // namespace ombra
