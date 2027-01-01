#include "ombra/panel_process.h"

#include "ombra/log.h"

#include <algorithm>
#include <atomic>
#include <utility>

namespace ombra {
namespace {

constexpr DWORD kRelaunchMaxMs = 60000;
constexpr DWORD kPipeBytes     = 64 * 1024;

void CloseAndClear(HANDLE& h) {
    if (h) CloseHandle(h);
    h = nullptr;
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

}  // namespace

PanelProcess::PanelProcess(Launch launch, Prepare prepare, Times times)
    : launch_(std::move(launch)), prepare_(std::move(prepare)), times_(times) {}

void PanelProcess::Show(std::optional<PanelFeed> feed) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopped_ || (!feed && !feed_)) return;
    feed_  = std::move(feed);
    fresh_ = true;
    if (!thread_.joinable()) {
        wake_.emplace();
        stop_.emplace();
        if (!wake_->Valid() || !stop_->Valid()) {
            Log::Warn("panels: no events (%lu): none are drawn", GetLastError());
            wake_.reset();
            stop_.reset();
            return;
        }
        thread_ = std::thread([this] { Run(); });
    }
    wake_->Set();
}

void PanelProcess::Refresh() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopped_ || !feed_ || !wake_) return;
    fresh_ = true;
    wake_->Set();
}

void PanelProcess::Stop() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stopped_ = true;
        if (stop_) stop_->Set();
    }
    if (thread_.joinable()) thread_.join();
    wake_.reset();
    stop_.reset();
}

void PanelProcess::Run() {
    Log::SetThreadName("panels");
    std::optional<PanelFeed> feed;
    uint32_t                 game    = 0;
    bool                     unsent  = false;
    ULONGLONG                send_at = 0;
    for (;;) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (stopped_) break;
            if (std::exchange(fresh_, false)) {
                feed   = feed_;
                unsent = true;
                if (feed) game = feed->game_pid;
            }
        }
        const ULONGLONG now  = GetTickCount64();
        DWORD           wait = INFINITE;
        if (!feed) {
            if (process_ && unsent) {
                unsent  = false;
                end_at_ = now + times_.linger_ms;
                if (!Send(WritePanelFeed({game, {}}))) {
                    End(/*wait=*/false);
                    Failed();
                }
                continue;
            }
            if (process_ && now >= end_at_) End(/*wait=*/true);
            if (process_) wait = static_cast<DWORD>(end_at_ - now);
        } else if (!process_) {
            if (now < relaunch_at_) {
                wait = static_cast<DWORD>(relaunch_at_ - now);
            } else {
                if (!Start()) Failed();
                unsent  = true;
                send_at = 0;
                continue;
            }
        } else if (unsent) {
            if (now < send_at) {
                wait = static_cast<DWORD>(send_at - now);
            } else {
                PanelFeed line = *feed;
                if (prepare_) prepare_(line);
                unsent = false;
                if (!Send(WritePanelFeed(line))) {
                    if (stop_->IsSet()) break;
                    End(/*wait=*/false);
                    Failed();
                }
                send_at = GetTickCount64() + times_.between_lines_ms;
                continue;
            }
        }
        const HANDLE on[]  = {stop_->Native(), wake_->Native(), process_};
        const DWORD  which = WaitForMultipleObjects(process_ ? 3 : 2, on, FALSE, wait);
        if (which == WAIT_OBJECT_0 + 2) {
            DWORD code = 0;
            GetExitCodeProcess(process_, &code);
            Log::Warn("panels: the drawing process ended by itself (0x%lx)", code);
            End(/*wait=*/false);
            Failed();
        }
    }
    End(/*wait=*/true);
}

bool PanelProcess::Start() {
    HANDLE read = nullptr;
    if (!MakeFeedPipe(read, pipe_)) {
        Log::Warn("panels: no pipe (%lu)", GetLastError());
        return false;
    }
    process_ = launch_(read);
    CloseHandle(read);  // the process has its own; with this one open its end would never show
    if (!process_) {
        CloseAndClear(pipe_);
        return false;
    }
    started_at_ = GetTickCount64();
    Log::Info("panels: drawing (pid %lu)", GetProcessId(process_));
    return true;
}

bool PanelProcess::Send(const std::string& line) {
    OVERLAPPED ov{};
    ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!ov.hEvent) return false;
    DWORD written = 0;
    bool  ok      = WriteFile(pipe_, line.data(), static_cast<DWORD>(line.size()), nullptr, &ov) != FALSE;
    DWORD error   = ok ? ERROR_SUCCESS : GetLastError();
    if (ok || error == ERROR_IO_PENDING) {
        const HANDLE on[]  = {ov.hEvent, stop_->Native(), process_};
        const DWORD  which = WaitForMultipleObjects(3, on, FALSE, times_.unread_ms);
        if (which != WAIT_OBJECT_0) CancelIoEx(pipe_, &ov);
        ok    = GetOverlappedResult(pipe_, &ov, &written, TRUE) && written == line.size();
        error = ok ? ERROR_SUCCESS : GetLastError();
        if (!ok && which == WAIT_TIMEOUT) Log::Warn("panels: the drawing process doesn't answer");
        if (!ok && which == WAIT_OBJECT_0 + 2) {
            DWORD code = 0;
            GetExitCodeProcess(process_, &code);
            Log::Warn("panels: the drawing process ended by itself (0x%lx)", code);
        }
    }
    CloseHandle(ov.hEvent);
    if (!ok && error != ERROR_OPERATION_ABORTED) Log::Warn("panels: the drawing process can't be told (%lu)", error);
    return ok;
}

void PanelProcess::End(bool wait) {
    CloseAndClear(pipe_);
    if (!process_) return;
    if (WaitForSingleObject(process_, wait ? times_.ending_ms : 0) != WAIT_OBJECT_0) {
        if (wait) Log::Warn("panels: the drawing process didn't end: terminated");
        TerminateProcess(process_, 1);
    }
    CloseAndClear(process_);
    if (GetTickCount64() - started_at_ >= times_.lasted_ms) failures_ = 0;
}

void PanelProcess::Failed() {
    const ULONGLONG now = GetTickCount64();
    const DWORD     delay = static_cast<DWORD>(
        std::min<ULONGLONG>(static_cast<ULONGLONG>(times_.relaunch_ms) << std::min<DWORD>(failures_, 16), kRelaunchMaxMs));
    ++failures_;
    relaunch_at_ = now + delay;
}

}  // namespace ombra
