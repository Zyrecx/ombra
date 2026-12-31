#include "ombra-ui/desktop.h"
#include "ombra-ui/desktop_platform.h"

#include "ombra/log.h"

#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include <wrl/client.h>

#include <cstdint>
#include <cstring>

namespace ombra_ui {

using Microsoft::WRL::ComPtr;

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

void OpenDecoderStore(bool hevc) {
    ShellExecuteW(nullptr, L"open",
                  hevc ? L"ms-windows-store://pdp/?ProductId=9NMZLZ57R3T7" : L"ms-windows-store://pdp/?ProductId=9MVZQVXJBQ9V",
                  nullptr, nullptr, SW_SHOWNORMAL);
}

bool OpenRansomwareProtection() {
    const auto r = reinterpret_cast<INT_PTR>(
        ShellExecuteW(nullptr, L"open", L"windowsdefender://ransomwareprotection/", nullptr, nullptr, SW_SHOWNORMAL));
    if (r <= 32) ombra::Log::Warn("setup: Windows Security didn't open (%lld)", static_cast<long long>(r));
    return r > 32;
}

bool CopyFileToClipboard(const std::wstring& path, void* owner) {
    // CF_HDROP: the file itself, which Discord, Explorer and chat apps paste as an attachment.
    const size_t chars = path.size() + 2;  // double-null-terminated list of one
    HGLOBAL drop = GlobalAlloc(GHND, sizeof(DROPFILES) + chars * sizeof(wchar_t));
    HGLOBAL effect = GlobalAlloc(GHND, sizeof(DWORD));
    bool ok = false;
    if (drop && effect) {
        auto* df = static_cast<DROPFILES*>(GlobalLock(drop));
        df->pFiles = sizeof(DROPFILES);
        df->fWide = TRUE;
        memcpy(reinterpret_cast<uint8_t*>(df) + sizeof(DROPFILES), path.c_str(), path.size() * sizeof(wchar_t));
        GlobalUnlock(drop);
        *static_cast<DWORD*>(GlobalLock(effect)) = DROPEFFECT_COPY;
        GlobalUnlock(effect);
        if (OpenClipboard(static_cast<HWND>(owner))) {
            EmptyClipboard();
            ok = SetClipboardData(CF_HDROP, drop) != nullptr;
            if (ok) drop = nullptr;  // the clipboard owns it now
            if (SetClipboardData(RegisterClipboardFormatW(CFSTR_PREFERREDDROPEFFECT), effect)) effect = nullptr;
            CloseClipboard();
        }
    }
    if (drop) GlobalFree(drop);
    if (effect) GlobalFree(effect);
    return ok;
}

bool CopyTextToClipboard(const std::wstring& text, void* owner) {
    bool ok = false;
    if (HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, (text.size() + 1) * sizeof(wchar_t))) {
        memcpy(GlobalLock(mem), text.c_str(), (text.size() + 1) * sizeof(wchar_t));
        GlobalUnlock(mem);
        if (OpenClipboard(static_cast<HWND>(owner))) {
            EmptyClipboard();
            if (SetClipboardData(CF_UNICODETEXT, mem)) {
                mem = nullptr;  // the clipboard owns it now
                ok = true;
            }
            CloseClipboard();
        }
        if (mem) GlobalFree(mem);
    }
    return ok;
}

// Owned by the overlay so it stacks above the topmost overlay window. COM is already initialised on the UI
// thread (OverlayWindow).
void PickFolder(const std::wstring& initial, void* owner, std::function<void(const std::wstring&)> picked,
                std::function<void(FolderRefused)> refused) {
    const auto no_dialog = [&](HRESULT hr) {
        ombra::Log::Warn("desktop: no folder dialog: 0x%08lx", static_cast<unsigned long>(hr));
        refused(FolderRefused::NoDialog);
    };
    ComPtr<IFileOpenDialog> dlg;
    if (const HRESULT hr = CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg)); FAILED(hr))
        return no_dialog(hr);
    DWORD opts = 0;
    dlg->GetOptions(&opts);
    dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
    if (!initial.empty()) {
        ComPtr<IShellItem> start;
        if (SUCCEEDED(SHCreateItemFromParsingName(initial.c_str(), nullptr, IID_PPV_ARGS(&start)))) {
            dlg->SetFolder(start.Get());
        }
    }
    if (const HRESULT hr = dlg->Show(static_cast<HWND>(owner)); FAILED(hr)) {
        if (hr != HRESULT_FROM_WIN32(ERROR_CANCELLED)) no_dialog(hr);
        return;
    }
    ComPtr<IShellItem> item;
    PWSTR              raw = nullptr;
    HRESULT            hr  = dlg->GetResult(&item);
    if (SUCCEEDED(hr)) hr = item->GetDisplayName(SIGDN_FILESYSPATH, &raw);
    const std::wstring folder = SUCCEEDED(hr) && raw ? raw : L"";
    CoTaskMemFree(raw);
    if (!folder.empty()) return picked(folder);
    ombra::Log::Warn("desktop: the folder chosen has no path: 0x%08lx", static_cast<unsigned long>(hr));
    refused(FolderRefused::NotLocal);
}

}  // namespace desktop_detail

void FinishDesktopRequests() {}  // Windows has taken it all by the time each call returns

}  // namespace ombra_ui
