// A process is held by a pidfd, which poll finds readable once it has ended, collected or not.
#include "ombra/process_watch.h"

#include "ombra/files.h"
#include "ombra/log.h"
#include "ombra/proc_linux.h"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <optional>
#include <ratio>
#include <system_error>
#include <thread>
#include <utility>

#include <poll.h>
#include <sys/wait.h>
#include <unistd.h>
extern "C" {  // some glibc versions leave it out of the header, and the link fails
#include <sys/pidfd.h>
}

namespace ombra {

namespace {

bool HasEnded(int process) {
    pollfd ended{process, POLLIN, 0};
    return poll(&ended, 1, 0) != 0;
}

enum class Look { kRuns, kAnother, kGone };
// Whether `process`, held open for `pid`, runs `exe`. Asked in this order: while it hasn't ended the id is still its own.
Look LookAt(int process, uint32_t pid, const std::wstring& exe) {
    const std::wstring image = ProcessImagePath(static_cast<pid_t>(pid));
    if (image.empty() || HasEnded(process)) return Look::kGone;
    return SamePath(image, exe) ? Look::kRuns : Look::kAnother;
}

}  // namespace

// A thread of its own, asleep until the process ends: there is no system pool to borrow one from.
struct ProcessWatch::Impl {
    struct State {
        std::function<void()> on_exit;
        WakeEvent             changed;  // `process` or `stopped` was set
        std::atomic<int>      process{WakeEvent::kNoHandle};
        std::atomic<bool>     stopped{false};
    };
    std::shared_ptr<State> state = std::make_shared<State>();
    std::thread            thread;

    // Shares the state: the callback may destroy the watch.
    static void Run(const std::shared_ptr<State>& state) {
        for (;;) {
            pollfd on[] = {{state->changed.Native(), POLLIN, 0}, {state->process, POLLIN, 0}};  // poll skips a -1
            const int got = poll(on, 2, -1);
            // Poll doesn't clear it. Before the look at `stopped`: a Set after that look must wake the next poll.
            if (got > 0 && on[0].revents) state->changed.Wait(0);
            if (state->stopped) return;
            if (got > 0 && on[1].revents) break;
        }
        state->on_exit();
    }
};

std::unique_ptr<ProcessWatch> ProcessWatch::Create(std::function<void()> on_exit) {
    auto impl            = std::make_unique<Impl>();
    impl->state->on_exit = std::move(on_exit);
    if (!impl->state->changed.Valid()) return nullptr;
    try {
        impl->thread = std::thread([state = impl->state] { Impl::Run(state); });
    } catch (const std::system_error&) {
        return nullptr;
    }
    return std::unique_ptr<ProcessWatch>(new ProcessWatch(std::move(impl)));
}

ProcessWatch::ProcessWatch(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

ProcessWatch::~ProcessWatch() {
    if (impl_->thread.get_id() == std::this_thread::get_id()) {  // from its own callback, the last thing that thread does
        impl_->thread.detach();
        return;
    }
    impl_->state->stopped = true;
    impl_->state->changed.Set();
    impl_->thread.join();
}

void ProcessWatch::Start(NativeHandle process) {
    impl_->state->process = process;
    impl_->state->changed.Set();
}

WatchedProcess::Opened WatchedProcess::Open(uint32_t pid, const std::wstring& exe, std::function<void()> on_exit,
                                            std::unique_ptr<WatchedProcess>& out) {
    const int process = pidfd_open(static_cast<pid_t>(pid), 0);
    if (process < 0) {
        Log::Info("process %u can't be waited on (%d)", pid, errno);
        return Opened::kRefused;
    }
    if (const Look look = LookAt(process, pid, exe); look != Look::kRuns) {
        close(process);
        return look == Look::kAnother ? Opened::kAnother : Opened::kRefused;
    }
    std::unique_ptr<ProcessWatch> watch = ProcessWatch::Create(std::move(on_exit));
    if (!watch) {
        Log::Warn("process %u can't be waited on: no thread for it", pid);
        close(process);
        return Opened::kRefused;
    }
    watch->Start(process);
    out.reset(new WatchedProcess(process, std::move(watch)));
    return Opened::kYes;
}

WatchedProcess::WatchedProcess(WakeEvent::NativeHandle process, std::unique_ptr<ProcessWatch> watch)
    : process_(process), watch_(std::move(watch)) {}

WatchedProcess::~WatchedProcess() {
    watch_.reset();  // before the descriptor it waits on
    close(process_);
}

bool WatchedProcess::Running() const { return !HasEnded(process_); }

bool ProcessRuns(uint32_t pid, const std::wstring& exe) {
    const int process = pidfd_open(static_cast<pid_t>(pid), 0);
    if (process < 0) return false;
    const bool runs = LookAt(process, pid, exe) == Look::kRuns;
    close(process);
    return runs;
}

uint64_t ProcessStartTime(uint32_t pid, const std::wstring& exe) {
    const int process = pidfd_open(static_cast<pid_t>(pid), 0);
    if (process < 0) return 0;
    const std::optional<double> age  = ProcessAgeSeconds(static_cast<pid_t>(pid));
    const bool                  runs = LookAt(process, pid, exe) == Look::kRuns;  // last: then the age is its own too
    close(process);
    if (!age || !runs) return 0;
    using Ticks = std::chrono::duration<int64_t, std::ratio<1, 10'000'000>>;
    constexpr int64_t kTicksTo1970 = 116444736000000000;  // from 1601
    const auto        now = std::chrono::duration_cast<Ticks>(std::chrono::system_clock::now().time_since_epoch());
    return static_cast<uint64_t>(kTicksTo1970 + now.count() - static_cast<int64_t>(*age * 1e7));
}

uint32_t ProcessExitCode(WakeEvent::NativeHandle process) {
    siginfo_t ended{};
    // Left uncollected, so that it can be asked again: whoever started it collects it.
    if (waitid(P_PIDFD, static_cast<id_t>(process), &ended, WEXITED | WNOHANG | WNOWAIT) != 0 || ended.si_pid == 0) return 1;
    return static_cast<uint32_t>(ended.si_code == CLD_EXITED ? ended.si_status : 128 + ended.si_status);
}

}  // namespace ombra
