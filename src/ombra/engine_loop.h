// The resident engine's main loop, as the threads that may end it see it: every way out (tray Exit,
// Ctrl+C, a shutdown request, a self-restart) ends this loop, and the normal teardown follows.
#pragma once

#include <chrono>
#include <functional>
#include <optional>

namespace ombra {

// On the loop's own thread, before it runs: from here it can be asked to end. A test that calls
// the pipe handlers directly stays "not running".
void SetEngineLoopThread();
// The loop has ended, whatever ended it: the engine is closing. Drops the step, which may reach what
// teardown destroys.
void EngineLoopEnded();

// What the loop does besides waiting, on its own thread: runs after WakeLoopStep and again after the
// delay it returns, or only when woken if it returns none. A wake doesn't add to a pending delay, it
// replaces it. Set on the loop's thread; it may be set and woken before the loop runs.
using LoopStep = std::function<std::optional<std::chrono::milliseconds>()>;
// False, and logged, when the system refuses: it never runs.
bool SetLoopStep(LoopStep step);
// Any thread. Nothing without a step.
void WakeLoopStep();

// The rest: any thread.
bool EngineLoopRunning();
// Asks it to end, without waiting. False when it never ran; true while the engine is already closing,
// as whoever asks gets what they asked for.
bool QuitEngineLoop();

#ifdef __linux__
// The loop itself, on its own thread: runs the step, returns once someone has asked it to end.
void WaitForEngineQuit();
#endif

}  // namespace ombra
