// The engine's icon in the system's tray, as the code both systems share sees it. Windows': tray.h.
#pragma once

#include "ombra/conditions.h"
#include "ombra/ui_palette.h"

#include <functional>
#include <string>
#include <vector>

namespace ombra {

// Any thread: pipe workers (a settings Save) and the pump thread (the toggle hotkey) both call these.
class TrayIcon {
public:
    virtual ~TrayIcon() = default;

    // Push, not pull: call it again after every change the tooltip should show.
    virtual void SetTooltip(const std::wstring& text) = 0;
    // The ring's colour: a ui.accent value, where "theme" takes the accent of `theme_key` (ui.theme).
    virtual void SetAccent(const std::string& accent_key, const std::string& theme_key) = 0;
    // A notification on this icon. Doesn't block or take the focus.
    virtual void ShowBalloon(const std::wstring& title, const std::wstring& text) = 0;
};

// What the context menu shows, read on the pump thread each time it opens.
struct TrayMenuState {
    bool         replay_on = false;   // the Instant Replay switch (BufferController::UserEnabled)
    bool         recording = false;   // the pipelines are armed (footage is going into the ring)
    DisplaysDown down;                // armed, but these displays don't record (save.h RecordingDownNow)
    bool         down_gpu = false;    // ...because the GPU stopped responding
    std::wstring game;                // the game being recorded, empty when none
    double       buffer_seconds = 0;
    std::string  theme = "dark";      // ui.theme (ombra/ui_palette.h)
    std::wstring save_hotkey, toggle_hotkey, overlay_hotkey;
    std::wstring update_ready;        // a downloaded, verified update's version, empty when none
};

// The engine's side of the menu's items. Every callback runs on the pump thread.
struct TrayMenuActions {
    std::function<TrayMenuState()> state;
    std::function<void()>          save_clip;
    std::function<void()>          toggle_replay;
    std::function<std::wstring()>  clips_folder;  // resolved output root
    std::function<void()>          install_update;
};

// The icon as the engine's start-up has it. Pump thread only, except what TrayIcon says.
class EngineTray : public TrayIcon {
public:
    // Opens the overlay if it isn't on screen, closes it if it is.
    virtual void ToggleOverlay() = 0;
    // Opens it if it isn't on screen; never closes it.
    virtual void OpenOverlay() = 0;
    // Without these the menu shows only Settings, Get logs and Exit.
    virtual void SetMenuActions(TrayMenuActions actions) = 0;
};

// ui.themes as loaded or as set_config last wrote it, for a ui.theme naming one (the menu's light or
// dark). Any thread.
void SetTrayUserThemes(std::vector<UserTheme> themes);

}  // namespace ombra
