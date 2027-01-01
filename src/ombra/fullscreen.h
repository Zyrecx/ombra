// Legacy exclusive fullscreen: a game that owns the display outright. WGC then delivers the desktop,
// or nothing, instead of the game. Windows normally swaps that mode for one WGC can record
// ("fullscreen optimizations"); the Compatibility tab's "Disable fullscreen optimizations" turns the
// swap off for one program. Here: is the game in that mode, is that box ticked, and unticking it.
#pragma once

#include <cstdint>
#include <string>

namespace ombra {

enum class FullscreenFlag {
    None,
    User,     // ticked for this user: Ombra can untick it
    Machine,  // ticked for all users (whatever the user's own value says): only an administrator can
};
const char* FullscreenFlagName(FullscreenFlag flag);  // "none", "user", "machine"

FullscreenFlag ReadFullscreenFlag(const std::wstring& exe_path);
// Unticks the box for this user. The game has to be started again for it to count. True when the
// user's value no longer carries the token, including when it never did.
bool ClearUserFullscreenFlag(const std::wstring& exe_path);

// Whether any program owns a display exclusively now. One system call.
bool AnyDisplayOwnedExclusively();
// Whether this window's process is that program. Asks about the process only while there is one, so
// a game in any other mode is never queried.
bool OwnsDisplayExclusively(uint64_t window);
// Whether this window's process has its display in any fullscreen mode, the ones Windows optimizes
// included: no other program's window is seen over it then. False when Windows doesn't say.
bool GameOwnsDisplay(uint64_t window);

// Which process is in exclusive fullscreen, remembered while its window is minimized: opening the
// overlay minimizes such a game, and the overlay is where the user reads about it.
struct ExclusiveState {
    uint32_t pid     = 0;  // 0: none
    uint32_t pending = 0;  // seen exclusive once; a second look in a row counts
    int      clear   = 0;  // looks in a row that saw it on screen and not exclusive
};
// One look at the game being recorded (pid 0: none open). Returns the new state's pid.
uint32_t StepExclusive(ExclusiveState& state, uint32_t game_pid, bool exclusive, bool minimized);

}  // namespace ombra
