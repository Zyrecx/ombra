// What the overlay asks of the desktop around it: the file manager, the browser.
// desktop_win.cpp and desktop_linux.cpp each answer it. For the UI thread. Another program comes to the
// front, so the caller closes the overlay, before or after.
#pragma once

#include <functional>
#include <string>

namespace ombra_ui {

// While set, the UI opens no native window (folder pickers, the file manager) and tells the sink what it
// would have opened instead. `ombra-ui --drive` sets it: its clicks must never put a window on
// the user's screen.
void SetNativeWindowSink(std::function<void(const std::wstring&)> sink);
// True = don't open `what` (a window, dialog, the clipboard, the Recycle Bin): the sink was told.
// Everything below asks it first.
bool NativeWindowBlocked(const std::wstring& what);

void ShowFileInFolder(const std::wstring& path);  // the file manager, on its folder with it selected
void OpenFolder(const std::wstring& dir);
void OpenWebPage(const std::wstring& url);
void OpenTextFile(const std::wstring& path);  // in the text editor, whatever its extension opens with

// For the end of the program, once its window is closed: returns when the above has reached the desktop.
void FinishDesktopRequests();

}  // namespace ombra_ui
