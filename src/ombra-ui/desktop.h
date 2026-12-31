// What the overlay asks of the desktop around it: the file manager, the browser, the clipboard, a folder.
// desktop_win.cpp and desktop_linux.cpp each answer it. For the UI thread. What opens
// another program brings it to the front, so the caller closes the overlay, before or after.
#pragma once

#include <functional>
#include <string>

namespace ombra_ui {

// For what a screen calls things ("Recycle Bin" or "trash"), not for what it does.
#ifdef _WIN32
inline constexpr bool kOnWindows = true;
#else
inline constexpr bool kOnWindows = false;
#endif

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

// False: the clipboard couldn't be had. `owner`: the overlay's HWND; unused on Linux.
bool CopyFileToClipboard(const std::wstring& path, void* owner);  // the file itself, to paste as an attachment
bool CopyTextToClipboard(const std::wstring& text, void* owner);

// Windows only; on Linux they do nothing, and no screen offers them.
void OpenDecoderStore(bool hevc);  // the Store's page of the HEVC or AV1 decoder
bool OpenRansomwareProtection();   // Windows Security's page; false: it didn't open

// The system's folder dialog, starting in `initial` ("": wherever it likes) and in front of the overlay. `picked`
// gets the folder the user chose, and isn't called when they chose none. Windows: before this returns. Linux:
// later, and not if the overlay has closed by then, which also closes the dialog; `owner` is its GtkWindow,
// hidden while the dialog is open because nothing else can be in front of it.
// `refused` comes instead of `picked`, at the same time, when that folder is no use to Ombra or there was no dialog.
enum class FolderRefused { NoDialog, NotLocal, BadName };
void PickFolder(const std::wstring& initial, void* owner, std::function<void(const std::wstring&)> picked,
                std::function<void(FolderRefused)> refused);
std::wstring FolderRefusedText(FolderRefused why);  // a sentence for the screen that asked
// --drive and tests: the next PickFolder the sink stops is refused with this.
void RefuseNextFolderForTest(FolderRefused why);

// For the end of the program, once its window is closed: returns when the above has reached the desktop. On
// Linux what was copied is served by this program, so that is when something else is copied.
void FinishDesktopRequests();

}  // namespace ombra_ui
