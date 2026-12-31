#include "ombra-ui/desktop.h"
#include "ombra-ui/desktop_platform.h"

#include "ombra/i18n.h"

#include <optional>
#include <utility>

namespace ombra_ui {

using ombra::Tr;

static std::function<void(const std::wstring&)> g_native_window_sink;
static std::optional<FolderRefused>             g_refuse_next;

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

void PickFolder(const std::wstring& initial, void* owner, std::function<void(const std::wstring&)> picked,
                std::function<void(FolderRefused)> refused) {
    if (!NativeWindowBlocked(L"folder picker"))
        desktop_detail::PickFolder(initial, owner, std::move(picked), std::move(refused));
    else if (const auto why = std::exchange(g_refuse_next, std::nullopt))
        refused(*why);
}

std::wstring FolderRefusedText(FolderRefused why) {
    switch (why) {
        case FolderRefused::NotLocal: return Tr(L"That folder isn't on this computer.");
        case FolderRefused::BadName: return Tr(L"Ombra can't read that folder's name.");
        case FolderRefused::NoDialog: break;
    }
    return Tr(L"The folder dialog didn't open.");
}

void RefuseNextFolderForTest(FolderRefused why) { g_refuse_next = why; }

}  // namespace ombra_ui
