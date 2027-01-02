// The resident engine's main loop, as the threads that may end it see it: every way out (tray Exit,
// Ctrl+C, a shutdown request, a self-restart) ends this loop, and the normal teardown follows.
#pragma once

namespace ombra {

// On the loop's own thread, just before it runs. Resident engine only: a timed test's loop and a
// test that calls the pipe handlers directly stay "not running".
void SetEngineLoopThread();
// The loop has ended, whatever ended it: the engine is closing.
void EngineLoopEnded();
// The rest: any thread.
bool EngineLoopRunning();
// Asks it to end, without waiting. False when it never ran; true while the engine is already closing,
// as whoever asks gets what they asked for.
bool QuitEngineLoop();

#ifdef __linux__
// The loop itself, on its own thread: returns once someone has asked it to end.
void WaitForEngineQuit();
#endif

}  // namespace ombra
