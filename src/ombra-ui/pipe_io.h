// One read or write on an overlapped pipe handle, waited for with a timeout and an optional stop
// event. Shared by the overlay's two pipe clients (pipe_client.cpp, engine_events.cpp).
#pragma once

#include <windows.h>

namespace ombra_ui {

// For opening the engine's pipe. Whoever created the name can see who connects, but not act as them.
inline constexpr DWORD kPipeClientFlags = FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION;

// `io` is a manual-reset event this call may use for its duration. False on a failure, a dropped
// pipe, the timeout or `stop` (may be null); the transfer is cancelled before it returns.
inline bool PipeTransfer(HANDLE pipe, HANDLE io, HANDLE stop, bool write, char* data, DWORD size, DWORD* done,
                         DWORD timeout_ms) {
    *done = 0;
    OVERLAPPED ov{};
    ov.hEvent = io;
    ResetEvent(io);
    const BOOL started = write ? WriteFile(pipe, data, size, nullptr, &ov) : ReadFile(pipe, data, size, nullptr, &ov);
    if (!started && GetLastError() != ERROR_IO_PENDING) return false;
    const HANDLE waits[] = {io, stop};
    if (WaitForMultipleObjects(stop ? 2 : 1, waits, FALSE, timeout_ms) != WAIT_OBJECT_0) {
        CancelIoEx(pipe, &ov);
        GetOverlappedResult(pipe, &ov, done, TRUE);  // the buffer stays ours until the cancel lands
        return false;
    }
    return GetOverlappedResult(pipe, &ov, done, FALSE) != FALSE;
}

}  // namespace ombra_ui
