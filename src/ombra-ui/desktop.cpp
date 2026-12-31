#include "ombra-ui/desktop.h"
#include "ombra-ui/desktop_platform.h"

#include <utility>

namespace ombra_ui {

static std::function<void(const std::wstring&)> g_native_window_sink;

void SetNativeWindowSink(std::function<void(const std::wstring&)> sink) { g_native_window_sink = std::move(sink); }

bool NativeWindowBlocked(const std::wstring& what) {
    if (!g_native_window_sink) return false;
    g_native_window_sink(what);
    return true;
}

void ShowFileInFolder(const std::wstring& path) {
    if (!NativeWindowBlocked(L"Explorer selecting " + path)) desktop_detail::ShowFileInFolder(path);
}

void OpenFolder(const std::wstring& dir) {
    if (!NativeWindowBlocked(L"Explorer at " + dir)) desktop_detail::OpenFolder(dir);
}

void OpenWebPage(const std::wstring& url) {
    if (!NativeWindowBlocked(L"the browser at " + url)) desktop_detail::OpenWebPage(url);
}

void OpenTextFile(const std::wstring& path) {
    if (!NativeWindowBlocked(L"Notepad with " + path)) desktop_detail::OpenTextFile(path);
}

bool CopyFileToClipboard(const std::wstring& path, void* owner) {
    return NativeWindowBlocked(L"clipboard: " + path) || desktop_detail::CopyFileToClipboard(path, owner);
}

bool CopyTextToClipboard(const std::wstring& text, void* owner) {
    return NativeWindowBlocked(L"clipboard: text") || desktop_detail::CopyTextToClipboard(text, owner);
}

void OpenDecoderStore(bool hevc) {
    if (!NativeWindowBlocked(hevc ? L"Microsoft Store (HEVC Video Extensions)" : L"Microsoft Store (AV1 Video Extension)"))
        desktop_detail::OpenDecoderStore(hevc);
}

bool OpenRansomwareProtection() {
    return !NativeWindowBlocked(L"Windows Security (Ransomware protection)") && desktop_detail::OpenRansomwareProtection();
}

void PickFolder(const std::wstring& initial, void* owner, std::function<void(const std::wstring&)> picked) {
    if (!NativeWindowBlocked(L"folder picker")) desktop_detail::PickFolder(initial, owner, std::move(picked));
}

}  // namespace ombra_ui
