// The add-ons' on-screen panels, drawn by a process of their own (ombra-ui --panels HANDLE) that
// lives only while one is up over a game. PanelBoard (panel_board.h) is what it draws, without a window.
#pragma once

#include "ombra-ui/desktop_panels.h"

#include <windows.h>

#include <vector>

namespace ombra_ui {

// Draws what comes over `feed` (ombra/panel_feed.h) until it ends. Returns the process's exit code;
// not 0 when drawing failed, a lost graphics device included: the engine starts a new one.
int RunPanels(HANDLE feed);

// The panel windows on screen now that reach into `monitor`, on the desktop, whichever process drew
// them: a toast goes past these.
std::vector<RECT> PanelsOnScreen(const RECT& monitor);

// Has every panel window look whether it stands in a toast's place (ToastInPlaceOf). Doesn't wait.
void TellPanels();
// What SetHeaderParts said of `overlay`, on the desktop.
std::vector<RECT> HeaderParts(HWND overlay);

}  // namespace ombra_ui
