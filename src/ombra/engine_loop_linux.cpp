#include "ombra/engine_loop.h"

#include "ombra/wake_event.h"

#include <atomic>

namespace ombra {

namespace {
std::atomic<bool> g_loop_begun{false};
std::atomic<bool> g_loop_ended{false};
std::atomic<bool> g_quit{false};
WakeEvent&        QuitWake() {
    static WakeEvent wake;
    return wake;
}
}  // namespace

void SetEngineLoopThread() {
    g_quit       = false;
    g_loop_ended = false;
    g_loop_begun = true;
}

void EngineLoopEnded() { g_loop_ended = true; }

bool EngineLoopRunning() { return g_loop_begun && !g_loop_ended; }

bool QuitEngineLoop() {
    if (!g_loop_begun) return false;
    g_quit = true;
    QuitWake().Set();
    return true;
}

void WaitForEngineQuit() {
    while (!g_quit) QuitWake().Wait(WakeEvent::kForever);
}

}  // namespace ombra
