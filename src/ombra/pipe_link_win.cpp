#include "ombra/pipe_link.h"

#include "ombra/brand.h"
#include "ombra/log.h"
#include "ombra/paths.h"
#include "ombra/util.h"

#include <windows.h>
#include <sddl.h>

#include <cstring>
#include <optional>
#include <utility>

namespace ombra {

namespace {

constexpr DWORD kBufferSize = 8192;
// Image paths can reach 32767 characters; MAX_PATH-sized buffers would fail a long install path.
constexpr DWORD kMaxImagePath = 32768;

// Only the creating user and Local System get access: PIPE_REJECT_REMOTE_CLIENTS already blocks other
// machines, and this keeps out another *local* account.
PSECURITY_DESCRIPTOR MakeOwnerOnlySecurityDescriptor() {
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
            L"D:(A;;GA;;;OW)(A;;GA;;;SY)", SDDL_REVISION_1, &sd, nullptr)) {
        Log::Error("pipe: ConvertStringSecurityDescriptorToSecurityDescriptorW failed (%lu)",
                   GetLastError());
        return nullptr;
    }
    return sd;
}

// Pipe instances are overlapped so Stop() can wake a blocked connect/read/write with an event.
// The synchronous alternative, CancelSynchronousIo from Stop(), itself blocked forever when it hit
// a thread just entering ConnectNamedPipe (ombra-tests hung ~1 run in 3).
struct PipeIo {
    OVERLAPPED ov{};
    PipeIo() { ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr); }
    ~PipeIo() { if (ov.hEvent) CloseHandle(ov.hEvent); }
    PipeIo(const PipeIo&) = delete;
    PipeIo& operator=(const PipeIo&) = delete;
    OVERLAPPED* Next() {
        const HANDLE e = ov.hEvent;
        ov = {};
        ov.hEvent = e;
        return &ov;
    }
};

// Completes the overlapped call that returned `started`, or abandons it once `stop` is set or
// `timeout_ms` passes. While it waits, `wake` (optional) runs `on_wake` without disturbing the call;
// `on_wake` returning false abandons it too. Returns false on failure, stop, timeout or that.
bool FinishIo(HANDLE pipe, PipeIo& io, BOOL started, HANDLE stop, DWORD& n, DWORD timeout_ms = INFINITE,
              HANDLE wake = nullptr, const std::function<bool()>* on_wake = nullptr) {
    n = 0;
    if (!started && GetLastError() != ERROR_IO_PENDING) return false;
    const ULONGLONG deadline = timeout_ms == INFINITE ? 0 : GetTickCount64() + timeout_ms;
    const HANDLE waits[3] = {io.ov.hEvent, stop, wake};
    for (;;) {
        DWORD wait_ms = INFINITE;
        if (deadline) {
            const ULONGLONG now = GetTickCount64();
            wait_ms = now >= deadline ? 0 : static_cast<DWORD>(deadline - now);
        }
        const DWORD r = WaitForMultipleObjects(wake ? 3 : 2, waits, FALSE, wait_ms);
        if (r == WAIT_OBJECT_0) return GetOverlappedResult(pipe, &io.ov, &n, FALSE) != FALSE;
        if (r == WAIT_OBJECT_0 + 2 && (*on_wake)()) continue;
        CancelIoEx(pipe, &io.ov);
        GetOverlappedResult(pipe, &io.ov, &n, TRUE);  // the kernel owns `ov` until the cancel lands
        return false;
    }
}

// FILE_ID_INFO of the file at `path`: the same file under any spelling (short names, subst
// drives, \\?\ prefixes) compares equal.
std::optional<FILE_ID_INFO> FileIdentity(const std::wstring& path) {
    HANDLE f = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return std::nullopt;
    FILE_ID_INFO id{};
    const bool ok = GetFileInformationByHandleEx(f, FileIdInfo, &id, sizeof(id)) != FALSE;
    CloseHandle(f);
    if (!ok) return std::nullopt;
    return id;
}

// `first` adds FILE_FLAG_FIRST_PIPE_INSTANCE: without it, a process that created the name before
// the engine would keep receiving the overlay's requests (same user only: owner-only DACL, remote
// clients rejected). Null when it can't; `quiet` keeps that out of the log.
HANDLE CreatePipeInstance(bool first, bool quiet = false) {
    PSECURITY_DESCRIPTOR sd = MakeOwnerOnlySecurityDescriptor();
    SECURITY_ATTRIBUTES  sa{sizeof(SECURITY_ATTRIBUTES), sd, FALSE};
    HANDLE pipe = CreateNamedPipeW(
        Instance().pipe_name.c_str(),
        PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | (first ? FILE_FLAG_FIRST_PIPE_INSTANCE : 0),
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
        PIPE_UNLIMITED_INSTANCES, kBufferSize, kBufferSize, 0, sd ? &sa : nullptr);
    if (pipe == INVALID_HANDLE_VALUE) {
        const DWORD err = GetLastError();
        if (first && err == ERROR_ACCESS_DENIED) {
            Log::Warn("pipe: another process already owns %ls", Instance().pipe_name.c_str());
        } else if (!quiet) {
            Log::Error("pipe: CreateNamedPipeW failed (%lu)", err);
        }
        pipe = nullptr;
    }
    if (sd) LocalFree(sd);
    return pipe;
}

}  // namespace

EngineInstanceLock EngineInstanceLock::Acquire() {
    // A named mutex, not a "try to connect as a client" probe. A connect probe is racy against
    // the accept thread's own startup, and multi-instance named pipes let CreateNamedPipeW itself
    // always succeed regardless of whether anyone is actually serving, so it can't reliably answer
    // "is another engine already running" on its own. A mutex answers it independent of thread timing.
    EngineInstanceLock lock;
    HANDLE h = CreateMutexW(nullptr, TRUE, Instance().instance_mutex.c_str());
    if (!h || GetLastError() == ERROR_ALREADY_EXISTS) {
        Log::Info("pipe: another " OMBRA_PRODUCT_NAME " engine instance already owns %ls", Instance().pipe_name.c_str());
        if (h) CloseHandle(h);
        return lock;
    }
    lock.handle_ = h;
    return lock;
}

void EngineInstanceLock::Release() {
    const HANDLE h = std::exchange(handle_, nullptr);
    if (!h) return;
    ReleaseMutex(h);
    CloseHandle(h);
}

struct PipeLink::Io {
    PipeIo read, write;  // apart, because events are written while a read is pending
};

PipeLink::PipeLink(WakeEvent::NativeHandle connection, const StopEvent& stop)
    : connection_(connection), stop_(stop), io_(std::make_unique<Io>()) {}

// DisconnectNamedPipe would discard what the client hasn't read, and the FlushFileBuffers it needs
// blocks with no way out on a client that never reads, hanging PipeServer::Stop().
PipeLink::~PipeLink() { Close(connection_); }

void PipeLink::Close(WakeEvent::NativeHandle connection) {
    if (connection && connection != INVALID_HANDLE_VALUE) CloseHandle(connection);
}

size_t PipeLink::Read(char* to, size_t size, unsigned long timeout_ms, WakeEvent* wake, const std::function<bool()>& on_wake) {
    DWORD      n  = 0;
    const BOOL ok = ReadFile(connection_, to, static_cast<DWORD>(size), nullptr, io_->read.Next());
    return FinishIo(connection_, io_->read, ok, stop_.Native(), n, timeout_ms, wake ? wake->Native() : nullptr, &on_wake) ? n : 0;
}

bool PipeLink::Write(const std::string& data, unsigned long timeout_ms) {
    size_t written = 0;
    while (written < data.size()) {
        DWORD n = 0;
        const BOOL ok = WriteFile(connection_, data.data() + written,
                                  static_cast<DWORD>(data.size() - written), nullptr, io_->write.Next());
        if (!FinishIo(connection_, io_->write, ok, stop_.Native(), n, timeout_ms) || n == 0) return false;
        written += n;
    }
    return true;
}

std::wstring PipeLink::ClientImage(uint32_t& pid) const {
    DWORD client = 0;
    pid          = 0;
    if (!GetNamedPipeClientProcessId(connection_, &client)) return {};
    pid = client;
    return ProcessImagePath(client);
}

// The first instance is created here rather than in Accept so a squatted name fails the start
// instead of leaving an engine that nobody can reach.
bool PipeListener::Open() {
    handle_ = CreatePipeInstance(true);
    return handle_ != nullptr;
}

void PipeListener::Close() { PipeLink::Close(std::exchange(handle_, nullptr)); }

WakeEvent::NativeHandle PipeListener::Accept(const StopEvent& stop) {
    bool told = false;
    while (!stop.IsSet()) {
        HANDLE pipe = handle_ ? std::exchange(handle_, nullptr) : CreatePipeInstance(false, told);
        if (!pipe) {
            // Out of something, perhaps briefly. Giving up would leave an engine nobody can reach and
            // that refuses the next one. The pause is a guess, not measured.
            told = true;
            WaitForSingleObject(stop.Native(), 100);
            continue;
        }
        // ERROR_PIPE_CONNECTED: a client connected between CreateNamedPipeW and this call.
        PipeIo     io;
        const BOOL started   = ConnectNamedPipe(pipe, io.Next());
        DWORD      unused    = 0;
        const bool connected = started || GetLastError() == ERROR_PIPE_CONNECTED ||
                               FinishIo(pipe, io, FALSE, stop.Native(), unused);
        if (connected && !stop.IsSet()) return pipe;
        if (!stop.IsSet()) Log::Warn("pipe: ConnectNamedPipe failed (%lu) — dropping this instance", GetLastError());
        CloseHandle(pipe);
    }
    return nullptr;
}

bool IsSiblingImage(const std::wstring& exe, const wchar_t* name) {
    if (exe.empty()) return false;
    std::wstring self(kMaxImagePath, L'\0');
    const DWORD n = GetModuleFileNameW(nullptr, self.data(), kMaxImagePath);
    if (n == 0 || n >= kMaxImagePath) return false;
    self.resize(n);
    self.erase(self.find_last_of(L'\\') + 1);
    const auto want = FileIdentity(self + name);
    const auto got  = FileIdentity(exe);
    return want && got && want->VolumeSerialNumber == got->VolumeSerialNumber &&
           std::memcmp(&want->FileId, &got->FileId, sizeof(FILE_ID_128)) == 0;
}

}  // namespace ombra
