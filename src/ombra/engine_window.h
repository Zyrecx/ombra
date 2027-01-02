// What the system tells the resident engine and how its main loop takes it: displays going off, the
// session ending, Ctrl+C, the tray icon and the hotkeys. engine_window_win.cpp and engine_window_linux.cpp.
// The loop's thread only, except where noted.
#pragma once

#include "ombra/hotkeys.h"
#include "ombra/tray_icon.h"

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace ombra {

class EngineWindow {
public:
    // Null, and logged, when the system refuses. One per process, kept until the engine has torn down.
    static std::unique_ptr<EngineWindow> Open();
    virtual ~EngineWindow() = default;

    // True while the system reports every display off; dimmed counts as on. What the engine can see
    // ahead of standby, not "the system is asleep". Any thread.
    virtual bool DisplayOff() const = 0;
    // Called with the state now and on each change. Null ends it.
    virtual void SetDisplaySink(std::function<void(bool off)> sink) = 0;

    // The tray icon, until HideTray. Its Exit ends the loop. Null where there is no tray.
    virtual EngineTray* ShowTray(const std::string& accent, const std::string& theme) = 0;
    virtual void        HideTray() = 0;
};

// The hotkeys on this system. With `window`, a press and a changed setting also arrive while the tray
// menu is open; without one (a timed test, an isolated engine) only ApplyPending applies a change.
// Made before the loop runs, gone after it.
std::unique_ptr<HotkeyRegistry> MakeHotkeys(std::vector<HotkeyActionSpec> actions, HotkeyPolicy policy, EngineWindow* window);

// Ctrl+C in a terminal, and on Linux a request to terminate or a closed terminal, end the loop like the tray's Exit. After
// SetEngineLoopThread: before it there is no loop to end.
void StopOnCtrlC(bool on);

// The loop itself (engine_loop.h): returns once someone has asked it to end.
void RunEngineLoop();

}  // namespace ombra
