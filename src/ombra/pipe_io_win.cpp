#include "ombra/pipe_io.h"

#include "ombra/paths.h"

#include <windows.h>

namespace ombra {

static_assert(kNoTimeLimit == INFINITE);

bool EngineInstanceRunning() {
    const HANDLE m = OpenMutexW(SYNCHRONIZE, FALSE, Instance().instance_mutex.c_str());
    if (m) {
        CloseHandle(m);
        return true;
    }
    return GetLastError() == ERROR_ACCESS_DENIED;  // exists, not ours to open
}

struct StopSignal::Impl {
    HANDLE event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
};
StopSignal::StopSignal() : impl_(std::make_unique<Impl>()) {}
StopSignal::~StopSignal() {
    if (impl_->event) CloseHandle(impl_->event);
}
bool StopSignal::Ok() const { return impl_->event != nullptr; }
void StopSignal::Set() { SetEvent(impl_->event); }
bool StopSignal::Wait(unsigned long timeout_ms) const {
    return WaitForSingleObject(impl_->event, timeout_ms) == WAIT_OBJECT_0;
}

struct EnginePipe::Impl {
    const HANDLE io   = CreateEventW(nullptr, TRUE, FALSE, nullptr);  // Transfer's wait
    HANDLE       pipe = INVALID_HANDLE_VALUE;

    // False on a failure, a dropped pipe, the timeout or `stop` (may be null); the transfer is
    // cancelled before it returns.
    bool Transfer(HANDLE stop, bool write, char* data, DWORD size, DWORD* done, DWORD timeout_ms) {
        *done = 0;
        if (!io) return false;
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
};
EnginePipe::EnginePipe() : impl_(std::make_unique<Impl>()) {}
EnginePipe::~EnginePipe() {
    Close();
    if (impl_->io) CloseHandle(impl_->io);
}

void EnginePipe::Close() {
    if (impl_->pipe != INVALID_HANDLE_VALUE) CloseHandle(impl_->pipe);
    impl_->pipe = INVALID_HANDLE_VALUE;
}

bool EnginePipe::IsOpen() const { return impl_->pipe != INVALID_HANDLE_VALUE; }

EnginePipe::Opened EnginePipe::Open(OsError* error) {
    Close();
    // Whoever created the name can see who connects, but not act as them.
    constexpr DWORD kFlags = FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION;
    impl_->pipe = CreateFileW(Instance().pipe_name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                              OPEN_EXISTING, kFlags, nullptr);
    if (IsOpen()) return Opened::Yes;
    const DWORD why = GetLastError();
    if (error) *error = why;
    // Not found: the engine's accept thread hasn't created its first pipe instance yet (the race
    // ombra-ui hits when it starts the engine). Busy: every instance is serving another client.
    if (why == ERROR_FILE_NOT_FOUND) return Opened::Absent;
    return why == ERROR_PIPE_BUSY ? Opened::Busy : Opened::Failed;
}

unsigned long EnginePipe::EnginePid() const {
    ULONG pid = 0;
    return IsOpen() && GetNamedPipeServerProcessId(impl_->pipe, &pid) ? pid : 0;
}

void EnginePipe::WaitToRetry(Opened why) {
    if (why == Opened::Busy) WaitNamedPipeW(Instance().pipe_name.c_str(), 200);
    else Sleep(20);
}

bool EnginePipe::Write(const std::string& data, unsigned long timeout_ms, const StopSignal* stop) {
    DWORD done = 0;
    return impl_->Transfer(stop ? stop->impl_->event : nullptr, true, const_cast<char*>(data.data()),
                           static_cast<DWORD>(data.size()), &done, timeout_ms) &&
           done == data.size();
}

size_t EnginePipe::Read(char* to, size_t size, unsigned long timeout_ms, const StopSignal* stop) {
    DWORD done = 0;
    return impl_->Transfer(stop ? stop->impl_->event : nullptr, false, to, static_cast<DWORD>(size), &done, timeout_ms)
               ? done
               : 0;
}

}  // namespace ombra
