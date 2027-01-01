#include "ombra/process_watch.h"

#include "ombra/files.h"
#include "ombra/log.h"
#include "ombra/util.h"

#include <windows.h>

#include <atomic>
#include <utility>

namespace ombra {

// The system's thread pool: no thread and no handle of its own.
struct ProcessWatch::Impl {
    std::function<void()> on_exit;
    PTP_WAIT              wait = nullptr;
    std::atomic<DWORD>    calling{0};  // the thread the callback runs on

    static void CALLBACK OnExit(PTP_CALLBACK_INSTANCE, void* context, PTP_WAIT, TP_WAIT_RESULT) {
        Impl* impl    = static_cast<Impl*>(context);
        impl->calling = GetCurrentThreadId();
        // Ours from here: the callback may destroy the watch, and `impl` with it.
        const std::function<void()> on_exit = std::move(impl->on_exit);
        on_exit();
    }
};

std::unique_ptr<ProcessWatch> ProcessWatch::Create(std::function<void()> on_exit) {
    auto impl     = std::make_unique<Impl>();
    impl->on_exit = std::move(on_exit);
    impl->wait    = CreateThreadpoolWait(&Impl::OnExit, impl.get(), nullptr);
    if (!impl->wait) return nullptr;
    return std::unique_ptr<ProcessWatch>(new ProcessWatch(std::move(impl)));
}

ProcessWatch::ProcessWatch(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

ProcessWatch::~ProcessWatch() {
    // From its own callback the wait is freed once that returns.
    if (impl_->calling != GetCurrentThreadId()) {
        SetThreadpoolWait(impl_->wait, nullptr, nullptr);
        WaitForThreadpoolWaitCallbacks(impl_->wait, TRUE);
    }
    CloseThreadpoolWait(impl_->wait);
}

void ProcessWatch::Start(NativeHandle process) { SetThreadpoolWait(impl_->wait, process, nullptr); }

WatchedProcess::Opened WatchedProcess::Open(uint32_t pid, const std::wstring& exe, std::function<void()> on_exit,
                                            std::unique_ptr<WatchedProcess>& out) {
    const HANDLE h = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) {
        Log::Info("process %u can't be waited on (%lu)", pid, GetLastError());
        return Opened::kRefused;
    }
    if (!SamePath(ProcessImagePath(h), exe)) {
        CloseHandle(h);
        return Opened::kAnother;
    }
    std::unique_ptr<ProcessWatch> watch = ProcessWatch::Create(std::move(on_exit));
    if (!watch) {
        Log::Warn("process %u can't be waited on: no thread pool (%lu)", pid, GetLastError());
        CloseHandle(h);
        return Opened::kRefused;
    }
    watch->Start(h);
    out.reset(new WatchedProcess(h, std::move(watch)));
    return Opened::kYes;
}

WatchedProcess::WatchedProcess(WakeEvent::NativeHandle process, std::unique_ptr<ProcessWatch> watch)
    : process_(process), watch_(std::move(watch)) {}

WatchedProcess::~WatchedProcess() {
    watch_.reset();  // before the handle it waits on
    CloseHandle(process_);
}

bool WatchedProcess::Running() const { return WaitForSingleObject(process_, 0) == WAIT_TIMEOUT; }

bool ProcessRuns(uint32_t pid, const std::wstring& exe) {
    const HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return false;
    // An ended process can be opened while anything holds a handle to it.
    DWORD      code = 0;
    const bool runs = GetExitCodeProcess(h, &code) && code == STILL_ACTIVE && SamePath(ProcessImagePath(h), exe);
    CloseHandle(h);
    return runs;
}

uint64_t ProcessStartTime(uint32_t pid, const std::wstring& exe) {
    const HANDLE h = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return 0;
    FILETIME   created{}, exited{}, kernel{}, user{};
    const bool known = SamePath(ProcessImagePath(h), exe) && WaitForSingleObject(h, 0) == WAIT_TIMEOUT &&
                       GetProcessTimes(h, &created, &exited, &kernel, &user);
    CloseHandle(h);
    return known ? (static_cast<uint64_t>(created.dwHighDateTime) << 32) | created.dwLowDateTime : 0;
}

uint32_t ProcessExitCode(WakeEvent::NativeHandle process) {
    DWORD code = 1;
    GetExitCodeProcess(process, &code);
    return code;
}

}  // namespace ombra
