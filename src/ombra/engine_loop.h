// The resident engine's main loop, as the threads that may end it see it: every way out (tray Exit,
// Ctrl+C, a shutdown request, a self-restart) ends this loop, and the normal teardown follows.
#pragma once

namespace ombra {

// On the loop's own thread, just before it runs. Resident engine only: a timed test's loop and a
// test that calls the pipe handlers directly stay "not running".
void SetEngineLoopThread();
// The rest: any thread.
bool EngineLoopRunning();
// Asks it to end, without waiting. False when there is no loop to ask.
bool QuitEngineLoop();

}  // namespace ombra
