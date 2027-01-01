#include "ombra/engine_loop.h"

#include <windows.h>

#include <atomic>

namespace ombra {

namespace {
// A message posted to the thread, not PostQuitMessage: that one reaches only the calling thread's own
// queue, and the callers are console handler, pipe and watchdog threads.
std::atomic<DWORD> g_loop_thread{0};
}  // namespace

void SetEngineLoopThread() { g_loop_thread = GetCurrentThreadId(); }

bool EngineLoopRunning() { return g_loop_thread.load() != 0; }

bool QuitEngineLoop() {
    const DWORD thread = g_loop_thread.load();
    return thread != 0 && PostThreadMessageW(thread, WM_QUIT, 0, 0);
}

}  // namespace ombra
