#include "ombra/panel_child.h"

#include "ombra/log.h"

#include <windows.h>

#include <atomic>

namespace ombra {
namespace {

constexpr DWORD kPipeBytes = 64 * 1024;

void CloseAndClear(HANDLE& h) {
    if (h) CloseHandle(h);
    h = nullptr;
}

void LogEnded(HANDLE process) {
    DWORD code = 0;
    GetExitCodeProcess(process, &code);
    Log::Warn("panels: the drawing process ended by itself (0x%lx)", code);
}

// A pipe whose write end can be given up on (an anonymous one's can't: a write waits for the reader).
bool MakeFeedPipe(HANDLE& read, HANDLE& write) {
    static std::atomic<uint32_t> count{0};
    const std::wstring name = L"\\\\.\\pipe\\ombra-panels-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
                              std::to_wstring(++count) + L"-" + std::to_wstring(GetTickCount64());
    write = CreateNamedPipeW(name.c_str(), PIPE_ACCESS_OUTBOUND | FILE_FLAG_FIRST_PIPE_INSTANCE | FILE_FLAG_OVERLAPPED,
                             PIPE_TYPE_BYTE | PIPE_REJECT_REMOTE_CLIENTS, 1, kPipeBytes, 0, 0, nullptr);
    if (write == INVALID_HANDLE_VALUE) {
        write = nullptr;
        return false;
    }
    SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
    // Opened here, so the one instance is taken: nothing else can read it.
    read = CreateFileW(name.c_str(), GENERIC_READ, 0, &inherit, OPEN_EXISTING, 0, nullptr);
    if (read == INVALID_HANDLE_VALUE) {
        read = nullptr;
        CloseAndClear(write);
        return false;
    }
    return true;
}

class WindowsPanelChild final : public PanelChild {
public:
    WindowsPanelChild(HANDLE process, HANDLE pipe) : process_(process), pipe_(pipe) {}
    ~WindowsPanelChild() override {
        CloseAndClear(pipe_);
        if (WaitForSingleObject(process_, 0) != WAIT_OBJECT_0) TerminateProcess(process_, 1);
        CloseHandle(process_);
    }
    bool Send(const std::string& line, const StopEvent& stop, uint32_t unread_ms) override;
    void Finish(uint32_t ms) override {
        CloseAndClear(pipe_);
        if (WaitForSingleObject(process_, ms) != WAIT_OBJECT_0) Log::Warn("panels: the drawing process didn't end: terminated");
    }
    Handle Process() const override { return process_; }

private:
    const HANDLE process_;
    HANDLE       pipe_;
};

bool WindowsPanelChild::Send(const std::string& line, const StopEvent& stop, uint32_t unread_ms) {
    OVERLAPPED ov{};
    ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!ov.hEvent) {
        Log::Warn("panels: no event to write with (%lu)", GetLastError());
        return false;
    }
    DWORD written = 0;
    bool  ok      = WriteFile(pipe_, line.data(), static_cast<DWORD>(line.size()), nullptr, &ov) != FALSE;
    DWORD error   = ok ? ERROR_SUCCESS : GetLastError();
    if (ok || error == ERROR_IO_PENDING) {
        const HANDLE on[]  = {ov.hEvent, stop.Native(), process_};
        const DWORD  which = WaitForMultipleObjects(3, on, FALSE, unread_ms);
        if (which != WAIT_OBJECT_0) CancelIoEx(pipe_, &ov);
        ok    = GetOverlappedResult(pipe_, &ov, &written, TRUE) && written == line.size();
        error = ok ? ERROR_SUCCESS : GetLastError();
        if (!ok && which == WAIT_TIMEOUT) Log::Warn("panels: the drawing process doesn't answer");
        if (!ok && which == WAIT_OBJECT_0 + 2) LogEnded(process_);
    }
    CloseHandle(ov.hEvent);
    if (!ok && error != ERROR_OPERATION_ABORTED) Log::Warn("panels: the drawing process can't be told (%lu)", error);
    return ok;
}

}  // namespace

std::unique_ptr<PanelChild> StartPanelChild(const PanelChild::Launch& launch) {
    HANDLE read = nullptr, write = nullptr;
    if (!MakeFeedPipe(read, write)) {
        Log::Warn("panels: no pipe (%lu)", GetLastError());
        return nullptr;
    }
    const HANDLE process = launch(read);
    CloseHandle(read);  // the process has its own; with this one open its end would never show
    if (!process) {
        CloseHandle(write);
        return nullptr;
    }
    Log::Info("panels: drawing (pid %lu)", GetProcessId(process));
    return std::make_unique<WindowsPanelChild>(process, write);
}

bool WaitForPanelChild(const StopEvent& stop, WakeEvent& wake, const PanelChild* child, uint32_t ms) {
    const HANDLE on[] = {stop.Native(), wake.Native(), child ? child->Process() : nullptr};
    if (WaitForMultipleObjects(child ? 3 : 2, on, FALSE, ms) != WAIT_OBJECT_0 + 2) return false;
    LogEnded(on[2]);
    return true;
}

}  // namespace ombra
