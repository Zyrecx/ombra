// The controller's system half on Windows: the foreground event, and what a window and its process say.
#include "ombra/controller.h"
#include "ombra/controller_system.h"

#include "ombra/capturebench.h"
#include "ombra/gputopo.h"
#include "ombra/log.h"
#include "ombra/util.h"

#include <windows.h>
#include <winver.h>

#include <cstdio>
#include <utility>
#include <vector>

namespace ombra {

std::wstring ReadVersionResourceName(const std::wstring& exe_path) {
    DWORD handle = 0;
    DWORD size   = GetFileVersionInfoSizeW(exe_path.c_str(), &handle);
    if (size == 0) return L"";
    std::vector<uint8_t> buf(size);
    if (!GetFileVersionInfoW(exe_path.c_str(), handle, size, buf.data())) return L"";

    struct LangCodepage { WORD lang; WORD codepage; };
    LangCodepage* translations = nullptr;
    UINT translations_len = 0;
    if (!VerQueryValueW(buf.data(), L"\\VarFileInfo\\Translation",
                          reinterpret_cast<void**>(&translations), &translations_len) ||
        translations_len < sizeof(LangCodepage))
        return L"";

    for (UINT i = 0; i * sizeof(LangCodepage) < translations_len; ++i) {
        for (const wchar_t* field : {L"FileDescription", L"ProductName"}) {
            wchar_t subblock[128];
            swprintf_s(subblock, L"\\StringFileInfo\\%04x%04x\\%ls", translations[i].lang,
                       translations[i].codepage, field);
            wchar_t* value = nullptr;
            UINT     value_len = 0;
            if (VerQueryValueW(buf.data(), subblock, reinterpret_cast<void**>(&value), &value_len) &&
                value_len > 1 && value && value[0] != L'\0')
                return value;
        }
    }
    return L"";
}

namespace controller_system {

namespace {

// SetWinEventHook's callback has no user-data parameter. Only the pump thread touches this: Windows
// calls back on the thread that installed the hook.
std::function<void(uint64_t)> g_changed;

void CALLBACK OnForeground(HWINEVENTHOOK /*hook*/, DWORD event, HWND hwnd, LONG id_object, LONG /*id_child*/,
                           DWORD /*thread_id*/, DWORD /*event_time*/) {
    // id_object != OBJID_WINDOW filters out sub-element events EVENT_SYSTEM_FOREGROUND can carry.
    if (event != EVENT_SYSTEM_FOREGROUND || id_object != OBJID_WINDOW || !hwnd) return;
    if (g_changed) g_changed(reinterpret_cast<uint64_t>(hwnd));
}

HWND Hwnd(uint64_t window) { return reinterpret_cast<HWND>(window); }

}  // namespace

std::shared_ptr<void> WatchForeground(std::function<void(uint64_t window)> changed) {
    g_changed = std::move(changed);
    const HWINEVENTHOOK hook = SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND, nullptr, OnForeground,
                                               0, 0, WINEVENT_OUTOFCONTEXT);
    if (!hook) {
        Log::Error("buffer controller  SetWinEventHook failed (err=%lu) -- programs not in the Games "
                   "list are never scored as games",
                   GetLastError());
        g_changed = nullptr;
        return nullptr;
    }
    return std::shared_ptr<void>(hook, [](void* h) {
        UnhookWinEvent(static_cast<HWINEVENTHOOK>(h));
        g_changed = nullptr;
    });
}

uint64_t ForegroundWindow() { return reinterpret_cast<uint64_t>(GetForegroundWindow()); }

uint32_t ProcessOf(uint64_t window) {
    DWORD pid = 0;
    GetWindowThreadProcessId(Hwnd(window), &pid);
    return pid;
}

std::wstring ImageOf(uint32_t pid) { return ProcessImagePath(DWORD{pid}); }

std::wstring ClassOf(uint64_t window) {
    wchar_t cls[256]{};
    GetClassNameW(Hwnd(window), cls, 255);
    return cls;
}

// Never null here: that would ask about whichever window is in front.
bool CoversMonitor(uint64_t window) { return window && ForegroundLooksFullscreen(Hwnd(window), nullptr); }

std::optional<AdapterId> RenderAdapterOf(uint32_t pid) {
    const ProcessAdapterResult r = QueryProcessAdapter(pid);
    if (!r.found || r.util_percent <= 0) return std::nullopt;
    return r.luid;
}

std::string AdapterText(const AdapterId& adapter) {
    char text[32];
    std::snprintf(text, sizeof(text), "%08lX:%08lX", static_cast<unsigned long>(adapter.HighPart), adapter.LowPart);
    return text;
}

}  // namespace controller_system

}  // namespace ombra
