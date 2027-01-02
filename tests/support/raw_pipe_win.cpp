#include "support/raw_pipe.h"

#include "ombra/paths.h"

#include <windows.h>

namespace ombra::test {

uint32_t ThisProcessId() { return GetCurrentProcessId(); }

RawPipeClient::RawPipeClient() {
    const std::wstring& name     = Instance().pipe_name;
    const ULONGLONG     deadline = GetTickCount64() + 2000;
    for (;;) {
        const HANDLE h = CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            end_ = h;
            return;
        }
        const DWORD err = GetLastError();
        if ((err != ERROR_PIPE_BUSY && err != ERROR_FILE_NOT_FOUND) || GetTickCount64() >= deadline) return;
        if (err == ERROR_PIPE_BUSY) WaitNamedPipeW(name.c_str(), 100);
        else Sleep(10);
    }
}

void RawPipeClient::CloseEnd(End end) { CloseHandle(end); }

void RawPipeClient::Close() {
    if (Connected()) CloseEnd(end_);
    end_ = WakeEvent::kNoHandle;
}

bool RawPipeClient::WriteRaw(const std::string& data) {
    DWORD written = 0;
    return WriteFile(end_, data.data(), static_cast<DWORD>(data.size()), &written, nullptr) && written == data.size();
}

JsonValue RawPipeClient::Receive(unsigned long timeout_ms) {
    const ULONGLONG deadline = GetTickCount64() + timeout_ms;
    for (;;) {
        const size_t nl = pending_.find('\n');
        if (nl != std::string::npos) {
            const std::string line = pending_.substr(0, nl);
            pending_.erase(0, nl + 1);
            try {
                return ParseJson(line);
            } catch (const std::string&) {
                return {};
            }
        }
        DWORD avail = 0;
        if (!PeekNamedPipe(end_, nullptr, 0, nullptr, &avail, nullptr)) return {};
        if (avail == 0) {
            if (GetTickCount64() >= deadline) return {};
            Sleep(5);
            continue;
        }
        char  buf[256];
        DWORD n = 0;
        if (!ReadFile(end_, buf, sizeof(buf), &n, nullptr) || n == 0) return {};
        pending_.append(buf, n);
    }
}

bool RawPipeClient::ServerClosed(unsigned long timeout_ms) {
    const ULONGLONG deadline = GetTickCount64() + timeout_ms;
    do {
        DWORD avail = 0;
        if (!PeekNamedPipe(end_, nullptr, 0, nullptr, &avail, nullptr)) return true;
        Sleep(5);
    } while (GetTickCount64() < deadline);
    return false;
}

// The server's end is overlapped, as addon_launch_win.cpp makes it.
HandedOver::HandedOver() {
    static int         seq  = 0;
    const std::wstring name = L"\\\\.\\pipe\\OmbraHandedOverTest-" + std::to_wstring(GetCurrentProcessId()) +
                              L"-" + std::to_wstring(++seq);
    const HANDLE made = CreateNamedPipeW(name.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
                                         PIPE_TYPE_BYTE | PIPE_REJECT_REMOTE_CLIENTS, 1, 4096, 4096, 0, nullptr);
    if (made == INVALID_HANDLE_VALUE) return;
    server = made;
    const HANDLE opened = CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    if (opened != INVALID_HANDLE_VALUE) client = opened;
}

}  // namespace ombra::test
