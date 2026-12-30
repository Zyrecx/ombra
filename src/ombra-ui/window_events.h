// What the overlay's window and its owner say to each other, the same on every system (overlay_window.h on
// Windows, overlay_window_gtk.h on Linux).
#pragma once

#include "ombra-ui/engine_event.h"
#include "ombra-ui/ui/canvas.h"
#include "ombra-ui/ui/keys.h"

#include <optional>
#include <string>

namespace ombra_ui {

// What the window tells its owner and asks it, on the UI thread. Points are physical pixels in the
// window. Any On... may close it.
class WindowEvents {
public:
    virtual bool OnKey(const KeyEvent& e) = 0;  // false: not ours, the system may act on it
    virtual bool OnText(wchar_t ch) = 0;        // typed, apart from the keys; false as above
    virtual void OnPaste(const std::wstring& text) = 0;
    virtual void OnPointerMove(Point pt) = 0;
    virtual void OnPointerDown(Point pt) = 0;
    virtual void OnPointerUp(Point pt) = 0;
    virtual void OnPointerCancel() = 0;          // the press gets no release
    virtual void OnPointerLeave() = 0;           // only after a move that WantsPointerLeave
    virtual void OnSecondaryDown(Point pt) = 0;  // its menu comes on the release, as OnContextMenu
    virtual void OnContextMenu(std::optional<Point> pt) = 0;  // no point: from the keyboard
    virtual void OnWheel(float notches) = 0;     // up is positive
    virtual void OnFocusLost() = 0;
    virtual void OnSystemThemeChanged() = 0;
    virtual void OnStatusTimer() = 0;  // once a second
    virtual void OnMeterTimer() = 0;   // while SetMeterTicks
    virtual void OnFrameTick() = 0;    // while SetFrameTicks
    virtual void OnPaint() = 0;        // the system wants the window drawn
    virtual void OnPanelCards() = 0;   // the add-on panels' cards changed, while the window shows
    virtual void OnEngineEvent(EngineEvent e) = 0;
    virtual void OnUserLeft() = 0;  // the user switched to another app: close, without going back to the last one
    virtual void OnClose() = 0;     // the overlay hotkey, or the foreground is lost for good
    // The window's size or scale changed. Only on Linux, where the display gives the first ones too once the window
    // is shown: nothing can be laid out or drawn before.
    virtual void OnResized() {}

    virtual bool RecordingShortcut() const = 0;  // every key is the shortcut's: none types or pastes
    virtual bool WantsPointerLeave() const = 0;  // asked after each move
    virtual bool StaysOpen() const = 0;  // asked when another app takes the foreground: true, and nothing is done about it
    // A text field has the keyboard, so keys go to the input method first. Only asked on Linux: Windows does it itself.
    virtual bool WantsText() const { return false; }

protected:
    ~WindowEvents() = default;
};

}  // namespace ombra_ui
