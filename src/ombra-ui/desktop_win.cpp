#include "ombra-ui/desktop.h"
#include "ombra-ui/desktop_platform.h"

#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>

namespace ombra_ui {

namespace desktop_detail {

void ShowFileInFolder(const std::wstring& path) {
    if (PIDLIST_ABSOLUTE pidl = ILCreateFromPathW(path.c_str())) {
        SHOpenFolderAndSelectItems(pidl, 0, nullptr, 0);
        ILFree(pidl);
    }
}

void OpenFolder(const std::wstring& dir) { ShellExecuteW(nullptr, L"open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL); }

void OpenWebPage(const std::wstring& url) { ShellExecuteW(nullptr, L"open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL); }

void OpenTextFile(const std::wstring& path) {
    ShellExecuteW(nullptr, L"open", L"notepad.exe", (L"\"" + path + L"\"").c_str(), nullptr, SW_SHOWNORMAL);
}

}  // namespace desktop_detail

void FinishDesktopRequests() {}  // Windows has taken it all by the time each call returns

}  // namespace ombra_ui
