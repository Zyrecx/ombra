#include "ombra/engine_loop.h"

#include "ombra/wake_event.h"

#include <atomic>
#include <chrono>
#include <utility>

namespace ombra {

namespace {
std::atomic<bool> g_loop_begun{false};
std::atomic<bool> g_loop_ended{false};
std::atomic<bool> g_quit{false};
std::atomic<bool> g_step_woken{false};
// Set for a quit and for the step; the flags above say which.
WakeEvent& LoopWake() {
    static WakeEvent wake;
    return wake;
}

// The loop's thread only.
using Clock = std::chrono::steady_clock;
LoopStep                         g_step;
std::optional<Clock::time_point> g_step_at;

void RunStep() {
    const auto again = g_step();
    g_step_at        = again ? std::optional(Clock::now() + *again) : std::nullopt;
}
}  // namespace

void SetEngineLoopThread() {
    LoopWake();  // made here: a signal handler may be the first to set it
    g_quit       = false;
    g_loop_ended = false;
    g_loop_begun = true;
}

void EngineLoopEnded() {
    g_loop_ended = true;
    SetLoopStep(nullptr);
}

bool SetLoopStep(LoopStep step) {
    g_step       = std::move(step);
    g_step_at    = std::nullopt;
    g_step_woken = false;
    return true;
}

void WakeLoopStep() {
    g_step_woken = true;
    LoopWake().Set();
}

bool EngineLoopRunning() { return g_loop_begun && !g_loop_ended; }

bool QuitEngineLoop() {
    if (!g_loop_begun) return false;
    g_quit = true;
    LoopWake().Set();
    return true;
}

void WaitForEngineQuit() {
    while (!g_quit) {
        const auto now = Clock::now();
        if (g_step && (g_step_woken.exchange(false) || (g_step_at && now >= *g_step_at))) {
            RunStep();
            continue;
        }
        // Rounded up, or the last part of a millisecond is spent spinning.
        LoopWake().Wait(g_step_at ? static_cast<unsigned long>(std::chrono::ceil<std::chrono::milliseconds>(*g_step_at - now).count())
                                  : WakeEvent::kForever);
    }
}

}  // namespace ombra
