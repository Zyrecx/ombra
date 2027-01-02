#include "ombra/ui_process.h"

#include "ombra/log.h"
#include "ombra/tray.h"

#include <windows.h>

#include <cstdint>
#include <vector>

namespace ombra {

namespace {

// Starts ombra-ui.exe with `args`. The `inherit` handles (already inheritable) pass to it and nothing
// else does: the explicit handle list keeps every other inheritable handle in the engine out of it.
// Its process handle, the caller's to close; null when it didn't start.
HANDLE StartUi(const std::wstring& ui_path, const std::wstring& args, const std::vector<HANDLE>& inherit) {
    std::wstring cmdline = L"\"" + ui_path + L"\" " + args;
    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof(si);
    // No "app starting" cursor while it starts: it takes no input.
    si.StartupInfo.dwFlags = STARTF_FORCEOFFFEEDBACK;
    std::vector<uint8_t> attr_storage;
    DWORD flags = 0;
    if (!inherit.empty()) {
        SIZE_T size = 0;
        InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
        attr_storage.resize(size);
        si.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attr_storage.data());
        if (!InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &size) ||
            !UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                       const_cast<HANDLE*>(inherit.data()),
                                       inherit.size() * sizeof(HANDLE), nullptr, nullptr)) {
            Log::Warn("StartUi: handle list setup failed (err=%lu)", GetLastError());
            return nullptr;
        }
        flags = EXTENDED_STARTUPINFO_PRESENT;
    }
    PROCESS_INFORMATION pi{};
    const BOOL created = CreateProcessW(ui_path.c_str(), cmdline.data(), nullptr, nullptr,
                                        inherit.empty() ? FALSE : TRUE, flags, nullptr, nullptr,
                                        &si.StartupInfo, &pi);
    if (si.lpAttributeList) DeleteProcThreadAttributeList(si.lpAttributeList);
    if (!created) {
        Log::Warn("StartUi: CreateProcessW failed for %ls (err=%lu)", ui_path.c_str(), GetLastError());
        return nullptr;
    }
    CloseHandle(pi.hThread);
    return pi.hProcess;
}

std::wstring HandleArg(HANDLE h) {
    return L" " + std::to_wstring(static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(h)));
}

// Every handle in it is inheritable, and only StartToast passes them on.
class Channel : public ToastChannel {
public:
    ~Channel() override {
        for (HANDLE h : {ok, nothing_new, failed, engine, elsewhere, changed, info})
            if (h) CloseHandle(h);
    }
    bool OpenInfo() {
        SECURITY_ATTRIBUTES inheritable{sizeof(inheritable), nullptr, TRUE};
        info = CreateFileMappingW(INVALID_HANDLE_VALUE, &inheritable, PAGE_READWRITE, 0, sizeof(SaveToastInfo), nullptr);
        return info != nullptr;
    }
    bool OpenSignals() {
        SECURITY_ATTRIBUTES inheritable{sizeof(inheritable), nullptr, TRUE};
        ok          = CreateEventW(&inheritable, TRUE, FALSE, nullptr);
        nothing_new = CreateEventW(&inheritable, TRUE, FALSE, nullptr);
        failed      = CreateEventW(&inheritable, TRUE, FALSE, nullptr);
        engine      = OpenProcess(SYNCHRONIZE, TRUE, GetCurrentProcessId());
        elsewhere   = CreateEventW(&inheritable, TRUE, FALSE, nullptr);
        changed     = CreateEventW(&inheritable, FALSE, FALSE, nullptr);
        return ok && nothing_new && failed && engine && elsewhere && changed;
    }
    // What the toast's argv names: a save's five result handles (in WaitForMultipleObjects order), the
    // change event, then the info.
    std::vector<HANDLE> Handles() const {
        if (!ok) return {info};
        return {ok, nothing_new, failed, engine, elsewhere, changed, info};
    }

    bool Write(const std::function<void(SaveToastInfo&)>& change) override {
        void* view = MapViewOfFile(info, FILE_MAP_WRITE, 0, 0, sizeof(SaveToastInfo));
        if (!view) {
            Log::Warn("ToastChannel: what the toast reads couldn't be written (err=%lu)", GetLastError());
            return false;
        }
        change(*static_cast<SaveToastInfo*>(view));
        UnmapViewOfFile(view);
        return true;
    }
    void TellChanged() override { SetEvent(changed); }
    // SetEvent orders what was written above before the toast's wait returns.
    void TellResult(SaveToastResult result) override {
        switch (result) {
            case SaveToastResult::kSaved:      SetEvent(ok); break;
            case SaveToastResult::kNothingNew: SetEvent(nothing_new); break;
            case SaveToastResult::kFailed:     SetEvent(failed); break;
            case SaveToastResult::kElsewhere:  SetEvent(elsewhere); break;
        }
    }

private:
    HANDLE ok = nullptr, nothing_new = nullptr, failed = nullptr, engine = nullptr, elsewhere = nullptr;
    HANDLE changed = nullptr;  // auto-reset: the end or the names moved, not a result
    HANDLE info    = nullptr;  // a SaveToastInfo
};

class Process : public ToastProcess {
public:
    explicit Process(HANDLE process) : process_(process) {}
    ~Process() override { CloseHandle(process_); }
    bool Running() const override { return WaitForSingleObject(process_, 0) == WAIT_TIMEOUT; }
    void End() override { TerminateProcess(process_, 0); }

private:
    const HANDLE process_;
};

}  // namespace

std::unique_ptr<ToastChannel> OpenSaveToastChannel() {
    auto channel = std::make_unique<Channel>();
    if (channel->OpenSignals() && channel->OpenInfo()) return channel;
    Log::Warn("OpenSaveToastChannel: handle setup failed (err=%lu)", GetLastError());
    return nullptr;
}

std::unique_ptr<ToastChannel> OpenInfoToastChannel() {
    auto channel = std::make_unique<Channel>();
    if (channel->OpenInfo()) return channel;
    Log::Warn("OpenInfoToastChannel: mapping failed (err=%lu)", GetLastError());
    return nullptr;
}

std::unique_ptr<ToastProcess> StartToast(const std::wstring& args, ToastChannel* channel) {
    const std::wstring ui_path = ResolveOmbraUiExePath();
    if (ui_path.empty()) return nullptr;
    std::wstring        line = L"--toast " + args;
    std::vector<HANDLE> inherit;
    if (channel) inherit = static_cast<Channel*>(channel)->Handles();
    for (HANDLE h : inherit) line += HandleArg(h);
    const HANDLE process = StartUi(ui_path, line, inherit);
    return process ? std::make_unique<Process>(process) : nullptr;
}

PanelChild::Handle StartPanelsUi(PanelChild::Handle feed) {
    const std::wstring ui_path = ResolveOmbraUiExePath();
    if (ui_path.empty()) return nullptr;
    return StartUi(ui_path, L"--panels" + HandleArg(feed), {feed});
}

}  // namespace ombra
