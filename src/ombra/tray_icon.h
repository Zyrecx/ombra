// The engine's icon in the system's tray, as the code both systems share sees it. Windows': tray.h.
#pragma once

#include "ombra/ui_palette.h"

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

// ui.themes as loaded or as set_config last wrote it, for a ui.theme naming one (the menu's light or
// dark). Any thread.
void SetTrayUserThemes(std::vector<UserTheme> themes);

}  // namespace ombra
